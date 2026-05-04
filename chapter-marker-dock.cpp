#include "chapter-marker-dock.hpp"
#include "annotation-dock.hpp"
#include "constants.hpp"
#include "streamup-record-chapter-manager.hpp"
#include "streamup-ui.hpp"
#include "version.h"
#include <obs-data.h>
#include <obs-frontend-api.h>
#include <obs-module.h>
#include <QApplication>
#include <QComboBox>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDir>
#include <QDockWidget>
#include <QFile>
#include <QFrame>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QListWidget>
#include <QMainWindow>
#include <QMutex>
#include <QMessageBox>
#include <QStyle>
#include <QTextStream>
#include <QUrl>
#include <QUuid>
#include <QVBoxLayout>

// WARNING: QT_TO_UTF8 returns a pointer to a temporary QByteArray.
// Only safe when used immediately (e.g., passed directly to a function).
// Never store the returned pointer for later use.
#define QT_TO_UTF8(str) str.toUtf8().constData()

extern void AddChapterMarkerHotkey(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed);
extern QString currentChapterName;
extern QMutex currentChapterNameMutex;

static void DockFrontendEventCallback(obs_frontend_event event, void *ptr);

// Helper to detect NTSC drop-frame rates (29.97, 59.94)
static bool isNTSCDropFrame()
{
	obs_video_info ovi;
	if (obs_get_video_info(&ovi) && ovi.fps_den > 0) {
		double actualFps = static_cast<double>(ovi.fps_num) / ovi.fps_den;
		return (fabs(actualFps - 29.97) < 0.01) || (fabs(actualFps - 59.94) < 0.01);
	}
	return false;
}

// Helper to append chapter source info to a chapter name if enabled
static QString appendChapterSource(const QString &chapterName, const QString &chapterSource, bool enabled)
{
	if (enabled && !chapterName.endsWith(" (" + chapterSource + ")")) {
		return chapterName + " (" + chapterSource + ")";
	}
	return chapterName;
}

static int fcpxmlGcd(int a, int b)
{
	while (b) {
		int t = b;
		b = a % b;
		a = t;
	}
	return a;
}

static QString fcpxmlFrameDuration(int fps_num, int fps_den)
{
	int g = fcpxmlGcd(fps_den, fps_num);
	return QString("%1/%2s").arg(fps_den / g).arg(fps_num / g);
}

static QString fcpxmlPosterOffset(int fps_num, int fps_den)
{
	int g = fcpxmlGcd(fps_den, 2 * fps_num);
	return QString("%1/%2s").arg(fps_den / g).arg(2 * fps_num / g);
}

static QString fcpxmlFormatName(int fps_num, int fps_den, int height)
{
	double fps = static_cast<double>(fps_num) / fps_den;
	QString fpsStr;
	if (fabs(fps - 23.976) < 0.01)     fpsStr = "2398";
	else if (fabs(fps - 24.0) < 0.01)  fpsStr = "24";
	else if (fabs(fps - 25.0) < 0.01)  fpsStr = "25";
	else if (fabs(fps - 29.97) < 0.01) fpsStr = "2997";
	else if (fabs(fps - 30.0) < 0.01)  fpsStr = "30";
	else if (fabs(fps - 50.0) < 0.01)  fpsStr = "50";
	else if (fabs(fps - 59.94) < 0.01) fpsStr = "5994";
	else if (fabs(fps - 60.0) < 0.01)  fpsStr = "60";
	else                                fpsStr = QString::number(static_cast<int>(round(fps)));
	return QString("FFVideoFormat%1p%2").arg(height).arg(fpsStr);
}

static QString fcpxmlChapterStart(const QString &timestamp)
{
	QTime t = QTime::fromString(timestamp, "HH:mm:ss");
	if (!t.isValid())
		return "0s";
	int total = t.hour() * 3600 + t.minute() * 60 + t.second();
	return QString("%1s").arg(total);
}

// Helper to escape XML special characters in strings written to FCPXML/Premiere XML
static QString escapeXml(const QString &str)
{
	QString escaped = str;
	escaped.replace("&", "&amp;");
	escaped.replace("<", "&lt;");
	escaped.replace(">", "&gt;");
	escaped.replace("\"", "&quot;");
	escaped.replace("'", "&apos;");
	return escaped;
}

//--------------------CONSTRUCTOR & DESTRUCTOR--------------------
ChapterMarkerDock::ChapterMarkerDock(QWidget *parent)
	: QFrame(parent),
	  annotationDock(nullptr),
	  exportChaptersToTextEnabled(false),
	  exportChaptersToFCPXMLEnabled(false),
	  exportChaptersToPremiereXMLEnabled(false),
	  exportChaptersToEDLEnabled(false),
	  exportChaptersToFileEnabled(false),
	  insertChapterMarkersInVideoEnabled(false),
	  exportTextFilePath(""),
	  exportFCPXMLFilePath(""),
	  exportPremiereXMLFilePath(""),
	  exportEDLFilePath(""),
	  defaultChapterName(obs_module_text("DefaultChapterName")),
	  edlEventNumber(1),
	  fcpMarkerID(1),
	  ignoredScenes(),
	  chapterOnSceneChangeEnabled(false),
	  showPreviousChaptersEnabled(false),
	  fullChapterHistoryEnabled(false),
	  addChapterSourceEnabled(false),
	  chapterCount(Constants::DEFAULT_CHAPTER_COUNT),
	  useIncrementalChapterNames(false),
	  settingsDialog(nullptr),
	  isFirstRunInRecording(true),
	  recordingStartFrameCount(0),
	  presetChapters(),
	  chapterHotkeys(),
	  presetChaptersDialog(nullptr),
	  presetChapterNameInput(nullptr),
	  addChapterButton(nullptr),
	  removeChapterButton(nullptr),
	  chaptersListWidget(nullptr),
	  exportChaptersToFileCheckbox(nullptr),
	  exportChaptersToTextCheckbox(nullptr),
	  exportChaptersToFCPXMLCheckbox(nullptr),
	  exportChaptersToPremiereXMLCheckbox(nullptr),
	  exportChaptersToEDLCheckbox(nullptr),
	  exportSettingsGroup(nullptr),
	  insertChapterMarkersCheckbox(nullptr),
	  ignoredScenesDialog(nullptr),
	  sceneChangeSettingsGroup(nullptr),
	  chapterNameInput(new QLineEdit(this)),
	  settingsButton(new QPushButton(this)),
	  setIgnoredScenesButton(nullptr),
	  annotationButton(new QPushButton(this)),
	  setPresetChaptersButton(nullptr),
	  currentChapterTextLabel(new QLabel(obs_module_text("CurrentChapterLabel"), this)),
	  currentChapterNameLabel(new QLabel(obs_module_text("RecordingNotActive"), this)),
	  feedbackLabel(new QLabel("", this)),
	  previousChaptersList(new QListWidget(this)),
	  previousChaptersGroup(nullptr),
	  saveChapterMarkerButton(new QPushButton(obs_module_text("SaveChapterMarkerButton"), this)),
	  defaultChapterNameEdit(nullptr),
	  showPreviousChaptersCheckbox(nullptr),
	  fullChapterHistoryCheckbox(nullptr),
	  addChapterSourceCheckbox(nullptr),
	  chapterOnSceneChangeCheckbox(nullptr),
	  ignoredScenesListWidget(nullptr),
	  ignoredScenesGroup(nullptr),
	  chapters(),
	  timestamps(),
	  textCheckboxLayout(nullptr),
	  fcpXmlCheckboxLayout(nullptr),
	  premiereXmlCheckboxLayout(nullptr),
	  edlCheckboxLayout(nullptr),
	  exportSettingsLayout(nullptr)
{
	// UI Setup
	setupMainDockUI();
	// Signal Connections
	setupConnections();
	// OBS Event Callback
	setupOBSCallbacks();
	// initialise UI States
	refreshMainDockUI();
}

ChapterMarkerDock::~ChapterMarkerDock()
{
	// Remove the OBS frontend event callback registered in setupOBSCallbacks
	obs_frontend_remove_event_callback(DockFrontendEventCallback, this);

	for (const auto &chapterName : chapterHotkeys.keys()) {
		unregisterChapterHotkey(chapterName);
	}

	// Qt parent-child relationship handles deletion of settingsDialog and
	// ignoredScenesDialog since they are parented to this widget.
	settingsDialog = nullptr;
	ignoredScenesDialog = nullptr;
}

//--------------------SIGNAL CONNECTIONS--------------------
void ChapterMarkerDock::setupConnections()
{
	// Websocket add annotation
	connect(this, &ChapterMarkerDock::addAnnotationSignal, this, &ChapterMarkerDock::onAddAnnotation);

	// Websocket add chapter
	connect(this, &ChapterMarkerDock::addChapterMarkerSignal, this, &ChapterMarkerDock::onAddChapterMarker);

	// Enter Chapter Name text field and button
	connect(chapterNameInput, &QLineEdit::returnPressed, saveChapterMarkerButton, &QPushButton::click);
	connect(saveChapterMarkerButton, &QPushButton::clicked, this, &ChapterMarkerDock::onAddChapterMarkerButton);

	// Settings button
	connect(settingsButton, &QPushButton::clicked, this, &ChapterMarkerDock::onSettingsClicked);

	// Annotation button
	connect(annotationButton, &QPushButton::clicked, this, &ChapterMarkerDock::onAnnotationClicked);

	// Previous Chapter list
	connect(previousChaptersList, &QListWidget::itemClicked, this, &ChapterMarkerDock::onPreviousChapterSelected);
	connect(previousChaptersList, &QListWidget::itemDoubleClicked, this, &ChapterMarkerDock::onPreviousChapterDoubleClicked);

	// Feedback label timer
	feedbackTimer.setInterval(Constants::FEEDBACK_TIMER_INTERVAL);
	feedbackTimer.setSingleShot(true);
	connect(&feedbackTimer, &QTimer::timeout, [this]() { feedbackLabel->setText(""); });
}

// TODO: OBS does not currently emit a frontend event when a recording file is split.
// When split recording support is added upstream, handle it here to reset export file
// paths and timestamps so chapters align with the new file.
static void DockFrontendEventCallback(obs_frontend_event event, void *ptr)
{
	auto dock = static_cast<ChapterMarkerDock *>(ptr);
	if (event == OBS_FRONTEND_EVENT_SCENE_CHANGED || event == OBS_FRONTEND_EVENT_SCENE_LIST_CHANGED) {
		dock->onSceneChanged();
	} else if (event == OBS_FRONTEND_EVENT_RECORDING_STOPPED) {
		dock->onRecordingStopped();
	}
}

void ChapterMarkerDock::setupOBSCallbacks()
{
	obs_frontend_add_event_callback(DockFrontendEventCallback, this);
}

//--------------------MAIN DOCK UI--------------------
void ChapterMarkerDock::setupMainDockUI()
{
	// Set the frame style
	this->setFrameStyle(QFrame::StyledPanel | QFrame::Raised);

	// Set object name for theme targeting
	this->setObjectName("chapterMarkerDock");

	// Add padding to the QFrame itself
	this->setContentsMargins(8, 8, 8, 8);

	QVBoxLayout *mainDockLayout = new QVBoxLayout(this);
	mainDockLayout->setObjectName("chapterMarkerDockLayout");
	mainDockLayout->setAlignment(Qt::AlignTop | Qt::AlignLeft);
	mainDockLayout->setSizeConstraint(QLayout::SetMinimumSize);
	mainDockLayout->setContentsMargins(0, 0, 0, 0);
	mainDockLayout->setSpacing(0);

	setupMainDockCurrentChapterLayout(mainDockLayout);
	mainDockLayout->addSpacing(6);
	setupMainDockChapterInput(mainDockLayout);
	mainDockLayout->addSpacing(6);
	setupMainDockSaveButtonLayout(mainDockLayout);
	mainDockLayout->addSpacing(6);
	setupMainDockFeedbackLabel(mainDockLayout);
	mainDockLayout->addSpacing(6);
	setupMainDockPreviousChaptersGroup(mainDockLayout);

	setLayout(mainDockLayout);
}

void ChapterMarkerDock::setupMainDockCurrentChapterLayout(QVBoxLayout *mainLayout)
{
	QHBoxLayout *chapterLabelLayout = new QHBoxLayout();
	chapterLabelLayout->setObjectName("chapterLabelLayout");
	chapterLabelLayout->setAlignment(Qt::AlignTop | Qt::AlignLeft);

	currentChapterTextLabel->setObjectName("currentChapterTextLabel");
	currentChapterTextLabel->setAlignment(Qt::AlignTop | Qt::AlignLeft);
	currentChapterNameLabel->setObjectName("currentChapterNameLabel");
	currentChapterNameLabel->setAlignment(Qt::AlignTop | Qt::AlignLeft);
	currentChapterNameLabel->setWordWrap(true);
	currentChapterNameLabel->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
	currentChapterNameLabel->setProperty("themeID", "error");

	chapterLabelLayout->addWidget(currentChapterTextLabel);
	chapterLabelLayout->addWidget(currentChapterNameLabel);

	mainLayout->addLayout(chapterLabelLayout);
}

void ChapterMarkerDock::setupMainDockChapterInput(QVBoxLayout *mainLayout)
{
	chapterNameInput->setObjectName("chapterNameInput");
	chapterNameInput->setPlaceholderText(obs_module_text("EnterChapterName"));
	chapterNameInput->setToolTip(obs_module_text("EnterChapterNameTooltip"));
	mainLayout->addWidget(chapterNameInput);
}

void ChapterMarkerDock::setupMainDockSaveButtonLayout(QVBoxLayout *mainLayout)
{
	QHBoxLayout *saveButtonLayout = new QHBoxLayout();
	saveButtonLayout->setObjectName("saveButtonLayout");

	// Make Save Chapter Marker button fill the horizontal space
	saveChapterMarkerButton->setObjectName("saveChapterMarkerButton");
	saveChapterMarkerButton->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	saveChapterMarkerButton->setToolTip(obs_module_text("SaveChapterMarkerButtonTooltip"));

	// Configure the settings button
	settingsButton->setObjectName("settingsButton");
	settingsButton->setToolTip(obs_module_text("SettingsTooltip"));
	settingsButton->setProperty("themeID", "configIconSmall");
	settingsButton->setProperty("class", "icon-gear");
	settingsButton->setMinimumSize(Constants::BUTTON_MIN_WIDTH, Constants::BUTTON_MIN_HEIGHT);
	settingsButton->setMaximumSize(Constants::BUTTON_MAX_WIDTH, Constants::BUTTON_MAX_HEIGHT);
	settingsButton->setIconSize(QSize(Constants::BUTTON_ICON_SIZE, Constants::BUTTON_ICON_SIZE));
	settingsButton->style()->unpolish(settingsButton);
	settingsButton->style()->polish(settingsButton);

	// Configure the annotation button
	annotationButton->setObjectName("annotationButton");
	annotationButton->setIcon(QIcon(":images/annotation-icon.svg"));
	annotationButton->setMinimumSize(Constants::BUTTON_MIN_WIDTH, Constants::BUTTON_MIN_HEIGHT);
	annotationButton->setMaximumSize(Constants::BUTTON_MAX_WIDTH, Constants::BUTTON_MAX_HEIGHT);
	annotationButton->setIconSize(QSize(Constants::BUTTON_ICON_SIZE, Constants::BUTTON_ICON_SIZE));
	annotationButton->setToolTip(obs_module_text("AnnotationButtonTooltip"));

	// Add the Save Chapter Marker button and a stretch to push the settings button to the right
	saveButtonLayout->addWidget(saveChapterMarkerButton);
	saveButtonLayout->addStretch();
	saveButtonLayout->addWidget(annotationButton);
	saveButtonLayout->addSpacing(4);
	saveButtonLayout->addWidget(settingsButton);

	saveButtonLayout->setAlignment(saveChapterMarkerButton, Qt::AlignLeft);
	saveButtonLayout->setAlignment(annotationButton, Qt::AlignRight);
	saveButtonLayout->setAlignment(settingsButton, Qt::AlignRight);

	mainLayout->addLayout(saveButtonLayout);
}

void ChapterMarkerDock::setupMainDockFeedbackLabel(QVBoxLayout *mainLayout)
{
	feedbackLabel->setObjectName("feedbackLabel");
	feedbackLabel->setProperty("themeID", "good");
	style()->polish(feedbackLabel);
	feedbackLabel->setWordWrap(true);
	mainLayout->addWidget(feedbackLabel);
}

void ChapterMarkerDock::setupMainDockPreviousChaptersGroup(QVBoxLayout *mainLayout)
{
	previousChaptersGroup = new QGroupBox(obs_module_text("PreviousChapters"), this);
	previousChaptersGroup->setObjectName("previousChaptersGroup");
	previousChaptersGroup->setToolTip(obs_module_text("PreviousChaptersTooltip"));
	QVBoxLayout *previousChaptersLayout = new QVBoxLayout(previousChaptersGroup);
	previousChaptersLayout->setObjectName("previousChaptersLayout");
	previousChaptersLayout->setAlignment(Qt::AlignTop | Qt::AlignLeft);
	previousChaptersList->setObjectName("previousChaptersList");
	previousChaptersList->setStyleSheet(
		"QListWidget { background: palette(base); border: 1px solid palette(mid); border-radius: 4px; }"
		"QListWidget::item { padding: 4px 8px; }"
		"QListWidget::item:hover { background: palette(midlight); }");
	previousChaptersLayout->addWidget(previousChaptersList);
	previousChaptersGroup->setLayout(previousChaptersLayout);

	mainLayout->addWidget(previousChaptersGroup);
}

void ChapterMarkerDock::refreshMainDockUI()
{
	previousChaptersGroup->setVisible(showPreviousChaptersEnabled);
}

//--------------------MAIN DOCK UI EVENT HANDLERS--------------------
void ChapterMarkerDock::onAddChapterMarkerButton()
{
	if (!obs_frontend_recording_active()) {
		blog(LOG_WARNING, "[StreamUP Record Chapter Manager] Recording is not active. Chapter marker not added.");
		showFeedbackMessage(obs_module_text("ChapterMarkerNotActive"), true);
		return;
	}

	if (!exportChaptersToFileEnabled && !insertChapterMarkersInVideoEnabled) {
		showFeedbackMessage(obs_module_text("NoExportMethod"), true);
		return;
	}

	QString chapterName = getChapterName();
	if (chapterName.isEmpty()) {
		// Use the default chapter name if the user did not provide one
		if (useIncrementalChapterNames) {
			chapterName = defaultChapterName + " " + QString::number(chapterCount);
			chapterCount++;
		} else {
			chapterName = defaultChapterName;
		}
	}

	addChapterMarker(chapterName, obs_module_text("SourceManual"));
	chapterNameInput->clear();
}

void ChapterMarkerDock::onSettingsClicked()
{
	if (!settingsDialog) {
		settingsDialog = createSettingsUI();
	}
	settingsDialog->show();
	settingsDialog->raise();
	settingsDialog->activateWindow();
}

void ChapterMarkerDock::onRecordingStopped()
{
	if (!exportChaptersToFileEnabled && !insertChapterMarkersInVideoEnabled) {
		showFeedbackMessage(obs_module_text("NoExportMethod"), true);
		return;
	}

	currentChapterNameLabel->setText(obs_module_text("RecordingNotActive"));
	currentChapterNameLabel->setProperty("themeID", "error");
	currentChapterNameLabel->style()->unpolish(currentChapterNameLabel);
	currentChapterNameLabel->style()->polish(currentChapterNameLabel);

	showFeedbackMessage(obs_module_text("RecordingFinished"), false);

	QString timestamp = getCurrentRecordingTime();
	QString endText = obs_module_text("End");
	QString recordingText = obs_module_text("Recording");

	// Write "End" marker to all enabled export formats
	writeChapterToTextFile(endText, timestamp, recordingText);
	writeChapterToFCPXMLFile(endText, timestamp, recordingText);
	writeChapterToPremiereXMLFile(endText, timestamp, recordingText);
	writeChapterToEDLFile(endText, timestamp, recordingText);

	// Close XML files with proper closing tags
	closeFCPXMLFile();
	closePremiereXMLFile();

	clearPreviousChaptersGroup();
	blog(LOG_INFO, "[StreamUP Record Chapter Manager] chapterCount: %d", chapterCount);

	incompatibleFileTypeMessageShown = false;
	chapterCount = Constants::DEFAULT_CHAPTER_COUNT; // Reset chapter count
	edlEventNumber = 1; // Reset EDL event number for next recording
	fcpMarkerID = 1; // Reset FCP marker ID for next recording
}

void ChapterMarkerDock::onPreviousChapterSelected()
{
	QListWidgetItem *currentItem = previousChaptersList->currentItem();
	if (currentItem) {
		chapterNameInput->setText(currentItem->text());
	}
}

void ChapterMarkerDock::onPreviousChapterDoubleClicked(QListWidgetItem *item)
{
	if (item) {
		chapterNameInput->setText(item->text());
		saveChapterMarkerButton->click();
	}
}

void ChapterMarkerDock::clearPreviousChaptersGroup()
{
	previousChaptersList->clear();
	chapters.clear();
	timestamps.clear();
}

void ChapterMarkerDock::loadAnnotationDock()
{
	const auto main_window = static_cast<QMainWindow *>(obs_frontend_get_main_window());
	obs_frontend_push_ui_translation(obs_module_get_string);

	if (!annotationDock) {
		annotationDock = new AnnotationDock(this, main_window);

		const QString title = QString::fromUtf8(obs_module_text("StreamUPChapterAnnotations"));
		const auto name = "AnnotationDock";

		obs_frontend_add_dock_by_id(name, QT_TO_UTF8(title), annotationDock);

		obs_frontend_pop_ui_translation();
	}
}

void ChapterMarkerDock::onAnnotationClicked(bool refresh)
{
	if (!exportChaptersToFileEnabled && !refresh) {
		showFeedbackMessage(obs_module_text("AnnotationErrorExportNotActive"), true);
		return;
	}

	if (!refresh) {
		annotationDock->parentWidget()->show();
		annotationDock->parentWidget()->raise();
	}
}

void ChapterMarkerDock::setAnnotationDock(AnnotationDock *dock)
{
	annotationDock = dock;
}

//--------------------MAIN DOCK LABELS--------------------
void ChapterMarkerDock::updateCurrentChapterLabel(const QString &chapterName)
{
	if (!exportChaptersToFileEnabled && !insertChapterMarkersInVideoEnabled) {
		showFeedbackMessage(obs_module_text("NoExportMethod"), true);
		return;
	}

	QFontMetrics metrics(currentChapterNameLabel->font());
	int labelWidth = currentChapterNameLabel->width();

	QString elidedText = metrics.elidedText(chapterName, Qt::ElideRight, labelWidth);

	currentChapterNameLabel->setText(elidedText);

	currentChapterNameLabel->setProperty("themeID", "good");
	currentChapterNameLabel->style()->unpolish(currentChapterNameLabel);
	currentChapterNameLabel->style()->polish(currentChapterNameLabel);
}

void ChapterMarkerDock::showFeedbackMessage(const QString &message, bool isError)
{
	QFontMetrics metrics(feedbackLabel->font());
	int labelWidth = feedbackLabel->width();

	QString elidedText = metrics.elidedText(message, Qt::ElideRight, labelWidth);

	feedbackLabel->setWordWrap(true);
	feedbackLabel->setText(elidedText);

	if (isError) {
		setChapterMarkerFeedbackLabel(elidedText, "error");
	} else {
		setChapterMarkerFeedbackLabel(elidedText, "good");
	}

	feedbackTimer.start();
}

//--------------------SETTINGS UI--------------------
QDialog *ChapterMarkerDock::createSettingsUI()
{
	settingsDialog = new QDialog(this);
	DialogChrome chrome = ApplyDialogChrome(settingsDialog, obs_module_text("ChapterMarkerManagerSettings"));
	QVBoxLayout *mainLayout = chrome.contentLayout;
	QVBoxLayout *footerLayout = chrome.footerLayout;

	// Two-column layout
	QHBoxLayout *columnsLayout = new QHBoxLayout();
	columnsLayout->setSpacing(20);

	QVBoxLayout *leftCol = new QVBoxLayout();
	leftCol->setSpacing(14);
	QVBoxLayout *rightCol = new QVBoxLayout();
	rightCol->setSpacing(14);

	setupSettingsGeneralGroup(leftCol);
	setupSettingsExportGroup(rightCol);
	setupSettingsAutoChapterGroup(rightCol);

	rightCol->addStretch();
	leftCol->addStretch();

	columnsLayout->addLayout(leftCol, 1);
	columnsLayout->addLayout(rightCol, 1);
	mainLayout->addLayout(columnsLayout);

	// Create the label with HTML formatted text
	QString infoText =
		QString("<br>"
			"<a href='https://streamup.tips/product/obs-chapter-marker-manager'>StreamUP Chapter Marker Manager</a> • version %1"
			"<br>"
			"by <a href='https://doras.to/Andi'>Andi Stone (Andilippi)</a>")
			.arg(PROJECT_VERSION);

	QLabel *infoLabel = new QLabel(infoText, settingsDialog);
	infoLabel->setTextFormat(Qt::RichText);
	infoLabel->setTextInteractionFlags(Qt::TextBrowserInteraction);
	infoLabel->setOpenExternalLinks(true);
	infoLabel->setAlignment(Qt::AlignCenter);
	infoLabel->setStyleSheet(GetDimLabelStyle() + " a { color: " C_TAG "; }");
	mainLayout->addWidget(infoLabel);

	// Create the 'Support my plugins' button
	QPushButton *supportButton = CreateStyledButton(QString::fromUtf8("❤️ Support My Plugins ❤️"), "primary");
	connect(supportButton, &QPushButton::clicked, this, []() { QDesktopServices::openUrl(QUrl("https://doras.to/Andi")); });

	// Create a layout for the label and button
	QVBoxLayout *infoLayout = new QVBoxLayout();
	infoLayout->addWidget(infoLabel);
	infoLayout->addWidget(supportButton);
	infoLayout->setAlignment(Qt::AlignCenter);

	// Add the info layout to the main layout
	mainLayout->addLayout(infoLayout);

	// Footer buttons
	QHBoxLayout *buttonRow = new QHBoxLayout();
	buttonRow->addStretch();
	QPushButton *okBtn = CreateStyledButton("OK", "primary");
	QPushButton *cancelBtn = CreateStyledButton("Cancel", "secondary");
	buttonRow->addWidget(cancelBtn);
	buttonRow->addWidget(okBtn);
	footerLayout->addLayout(buttonRow);

	connect(okBtn, &QPushButton::clicked, this, &ChapterMarkerDock::saveSettingsAndCloseDialog);
	connect(cancelBtn, &QPushButton::clicked, settingsDialog, &QDialog::reject);

	settingsDialog->setMinimumWidth(600);
	settingsDialog->adjustSize();

	return settingsDialog;
}

void ChapterMarkerDock::setupSettingsGeneralGroup(QVBoxLayout *mainLayout)
{
	QGroupBox *generalSettingsGroup = new QGroupBox(obs_module_text("GeneralSettings"), settingsDialog);
	generalSettingsGroup->setStyleSheet(GetGroupBoxStyle());
	QVBoxLayout *generalSettingsLayout = new QVBoxLayout(generalSettingsGroup);

	QLabel *defaultChapterNameLabel = new QLabel(obs_module_text("GeneralSettingsDefaultChapterName"), generalSettingsGroup);
	defaultChapterNameLabel->setToolTip(obs_module_text("DefaultChapterNameTooltip"));
	defaultChapterNameLabel->setStyleSheet(GetLabelStyle());

	defaultChapterNameEdit = new QLineEdit(generalSettingsGroup);
	defaultChapterNameEdit->setPlaceholderText(obs_module_text("GeneralSettingsDefaultChapterPlaceholder"));
	defaultChapterNameEdit->setToolTip(obs_module_text("DefaultChapterNameTooltip"));
	defaultChapterNameEdit->setText(defaultChapterName);
	defaultChapterNameEdit->setMinimumWidth(200);
	defaultChapterNameEdit->setStyleSheet(GetInputStyle());

	// Create a horizontal layout to place the label and text box side by side
	QHBoxLayout *chapterNameLayout = new QHBoxLayout;
	chapterNameLayout->addWidget(defaultChapterNameLabel);
	chapterNameLayout->addWidget(defaultChapterNameEdit);

	// Add the horizontal layout to the general settings layout
	generalSettingsLayout->addLayout(chapterNameLayout);

	SwitchWidget *useIncrementalChapterNamesSwitch =
		new SwitchWidget(obs_module_text("UseIncrementalChapterNames"), generalSettingsGroup);
	useIncrementalChapterNamesSwitch->setToolTip(obs_module_text("UseIncrementalChapterNamesTooltip"));
	generalSettingsLayout->addWidget(useIncrementalChapterNamesSwitch);
	useIncrementalChapterNamesSwitch->setChecked(useIncrementalChapterNames);
	connect(useIncrementalChapterNamesSwitch->switchBtn, &SwitchButton::toggled, this,
		[this](bool checked) { useIncrementalChapterNames = checked; });

	showPreviousChaptersCheckbox = new SwitchWidget(obs_module_text("GeneralSettingsShowChapterHistory"), generalSettingsGroup);
	showPreviousChaptersCheckbox->setToolTip(obs_module_text("PreviousChaptersTooltip"));
	generalSettingsLayout->addWidget(showPreviousChaptersCheckbox);
	showPreviousChaptersCheckbox->setChecked(showPreviousChaptersEnabled);

	fullChapterHistoryCheckbox = new SwitchWidget(obs_module_text("GeneralSettingsFullChapterHistory"), generalSettingsGroup);
	fullChapterHistoryCheckbox->setToolTip(obs_module_text("FullChapterHistoryTooltip"));
	generalSettingsLayout->addWidget(fullChapterHistoryCheckbox);
	fullChapterHistoryCheckbox->setChecked(fullChapterHistoryEnabled);

	addChapterSourceCheckbox = new SwitchWidget(obs_module_text("GeneralSettingsAddChapterSource"), generalSettingsGroup);
	addChapterSourceCheckbox->setToolTip(obs_module_text("GeneralSettingsAddChapterSourceTooltip"));
	generalSettingsLayout->addWidget(addChapterSourceCheckbox);
	addChapterSourceCheckbox->setChecked(addChapterSourceEnabled);

	setPresetChaptersButton = CreateStyledButton(obs_module_text("GeneralSettingsSetPresetHotkeys"), "primary-outline");
	setPresetChaptersButton->setToolTip(obs_module_text("GeneralSettingsSetPresetHotkeysTooltip"));
	connect(setPresetChaptersButton, &QPushButton::clicked, this, &ChapterMarkerDock::onSetPresetChaptersButtonClicked);
	generalSettingsLayout->addWidget(setPresetChaptersButton);

	generalSettingsGroup->setLayout(generalSettingsLayout);
	generalSettingsGroup->adjustSize();

	// Set the size policy to Preferred for width and Fixed for height
	generalSettingsGroup->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);

	mainLayout->addWidget(generalSettingsGroup);
}

void ChapterMarkerDock::setupSettingsExportGroup(QVBoxLayout *mainLayout)
{
	exportSettingsGroup = new QGroupBox(obs_module_text("Export"));
	exportSettingsGroup->setStyleSheet(GetGroupBoxStyle());
	exportSettingsLayout = new QVBoxLayout(exportSettingsGroup);

	// Insert chapter markers into video file checkbox
	insertChapterMarkersCheckbox = new SwitchWidget(obs_module_text("ExportSettingsInsertIntoFile"), exportSettingsGroup);
	insertChapterMarkersCheckbox->setToolTip(obs_module_text("ExportSettingsInsertIntoFileTooltip"));
	exportSettingsLayout->addWidget(insertChapterMarkersCheckbox);
	insertChapterMarkersCheckbox->setChecked(insertChapterMarkersInVideoEnabled);

	// Create check boxes
	exportChaptersToFileCheckbox = new SwitchWidget(obs_module_text("ExportSettingsExportToFile"), exportSettingsGroup);
	exportChaptersToFileCheckbox->setToolTip(obs_module_text("ExportSettingsExportToFileTooltip"));
	exportChaptersToTextCheckbox = new SwitchWidget(obs_module_text("ExportSettingsExportToText"), exportSettingsGroup);
	exportChaptersToTextCheckbox->setToolTip(obs_module_text("ExportSettingsExportToTextTooltip"));
	exportChaptersToFCPXMLCheckbox = new SwitchWidget(obs_module_text("ExportSettingsExportToFCPXml"), exportSettingsGroup);
	exportChaptersToFCPXMLCheckbox->setToolTip(obs_module_text("ExportSettingsExportToFCPXmlTooltip"));
	exportChaptersToPremiereXMLCheckbox = new SwitchWidget(obs_module_text("ExportSettingsExportToPremiereXml"), exportSettingsGroup);
	exportChaptersToPremiereXMLCheckbox->setToolTip(obs_module_text("ExportSettingsExportToPremiereXmlTooltip"));
	exportChaptersToEDLCheckbox = new SwitchWidget(obs_module_text("ExportSettingsExportToEDL"), exportSettingsGroup);
	exportChaptersToEDLCheckbox->setToolTip(obs_module_text("ExportSettingsExportToEDLTooltip"));

	// Set check boxes visually
	exportChaptersToFileCheckbox->setChecked(exportChaptersToFileEnabled);
	exportChaptersToTextCheckbox->setChecked(exportChaptersToTextEnabled);
	exportChaptersToFCPXMLCheckbox->setChecked(exportChaptersToFCPXMLEnabled);
	exportChaptersToPremiereXMLCheckbox->setChecked(exportChaptersToPremiereXMLEnabled);
	exportChaptersToEDLCheckbox->setChecked(exportChaptersToEDLEnabled);
	exportChaptersToTextCheckbox->setVisible(exportChaptersToFileEnabled);
	exportChaptersToFCPXMLCheckbox->setVisible(exportChaptersToFileEnabled);
	exportChaptersToPremiereXMLCheckbox->setVisible(exportChaptersToFileEnabled);
	exportChaptersToEDLCheckbox->setVisible(exportChaptersToFileEnabled);

	connect(exportChaptersToFileCheckbox->switchBtn, &SwitchButton::toggled, this, &ChapterMarkerDock::onExportChaptersToFileToggled);

	exportSettingsLayout->addWidget(exportChaptersToFileCheckbox);

	textCheckboxLayout = new QHBoxLayout;
	fcpXmlCheckboxLayout = new QHBoxLayout;
	premiereXmlCheckboxLayout = new QHBoxLayout;
	edlCheckboxLayout = new QHBoxLayout;
	// Add a spacer to the layouts to create the indent
	textCheckboxLayout->addSpacing(Constants::INDENT_SPACING);
	fcpXmlCheckboxLayout->addSpacing(Constants::INDENT_SPACING);
	premiereXmlCheckboxLayout->addSpacing(Constants::INDENT_SPACING);
	edlCheckboxLayout->addSpacing(Constants::INDENT_SPACING);
	// Add the checkboxes to the layouts
	textCheckboxLayout->addWidget(exportChaptersToTextCheckbox);
	fcpXmlCheckboxLayout->addWidget(exportChaptersToFCPXMLCheckbox);
	premiereXmlCheckboxLayout->addWidget(exportChaptersToPremiereXMLCheckbox);
	edlCheckboxLayout->addWidget(exportChaptersToEDLCheckbox);

	// Add the QHBoxLayouts to the main layout
	if (!exportChaptersToFileEnabled) {
		exportSettingsLayout->removeItem(textCheckboxLayout);
		exportSettingsLayout->removeItem(fcpXmlCheckboxLayout);
		exportSettingsLayout->removeItem(premiereXmlCheckboxLayout);
		exportSettingsLayout->removeItem(edlCheckboxLayout);
	} else {
		exportSettingsLayout->addLayout(textCheckboxLayout);
		exportSettingsLayout->addLayout(fcpXmlCheckboxLayout);
		exportSettingsLayout->addLayout(premiereXmlCheckboxLayout);
		exportSettingsLayout->addLayout(edlCheckboxLayout);
	}

	exportSettingsGroup->setLayout(exportSettingsLayout);

	// Set the size policy to Preferred for width and Fixed for height
	exportSettingsGroup->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);

	mainLayout->addWidget(exportSettingsGroup);
}

void ChapterMarkerDock::setupSettingsAutoChapterGroup(QVBoxLayout *mainLayout)
{
	sceneChangeSettingsGroup = new QGroupBox(obs_module_text("AutoChapterSettings"), settingsDialog);
	sceneChangeSettingsGroup->setStyleSheet(GetGroupBoxStyle());
	QVBoxLayout *sceneChangeSettingsLayout = new QVBoxLayout(sceneChangeSettingsGroup);

	// Add chapter on scene change checkbox
	chapterOnSceneChangeCheckbox = new SwitchWidget(obs_module_text("AutoChapterOnSceneChange"), sceneChangeSettingsGroup);
	chapterOnSceneChangeCheckbox->setToolTip(obs_module_text("AutoChapterOnSceneChangeTooltip"));
	sceneChangeSettingsLayout->addWidget(chapterOnSceneChangeCheckbox);
	chapterOnSceneChangeCheckbox->setChecked(chapterOnSceneChangeEnabled);
	connect(chapterOnSceneChangeCheckbox->switchBtn, &SwitchButton::toggled, this, &ChapterMarkerDock::onChapterOnSceneChangeToggled);

	// Set ignore scene button
	setIgnoredScenesButton = CreateStyledButton(obs_module_text("AutoChapterSetIgnoredScenes"), "primary-outline");
	setIgnoredScenesButton->setToolTip(obs_module_text("AutoChapterSetIgnoredScenesTooltip"));
	setIgnoredScenesButton->setVisible(chapterOnSceneChangeEnabled);
	connect(setIgnoredScenesButton, &QPushButton::clicked, this, &ChapterMarkerDock::onSetIgnoredScenesClicked);
	sceneChangeSettingsLayout->addWidget(setIgnoredScenesButton);

	sceneChangeSettingsGroup->setLayout(sceneChangeSettingsLayout);
	sceneChangeSettingsGroup->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);

	mainLayout->addWidget(sceneChangeSettingsGroup);
}

void ChapterMarkerDock::saveSettingsAndCloseDialog()
{
	exportChaptersToFileEnabled = exportChaptersToFileCheckbox->isChecked();
	if (annotationDock) {
		annotationDock->updateInputState(exportChaptersToFileEnabled); // Update input state
	}
	SaveSettings();

	obs_data_t *settings = SaveLoadSettingsCallback(nullptr, false);

	if (settings) {
		LoadSettings(settings);
		obs_data_release(settings);
	}

	refreshMainDockUI();
	settingsDialog->accept();
}

//--------------------SETTINGS UI EVENT HANDLERS--------------------
void ChapterMarkerDock::onExportChaptersToFileToggled(bool checked)
{
	exportChaptersToFileEnabled = checked;
	exportChaptersToTextCheckbox->setVisible(checked);
	exportChaptersToFCPXMLCheckbox->setVisible(checked);
	exportChaptersToPremiereXMLCheckbox->setVisible(checked);
	exportChaptersToEDLCheckbox->setVisible(checked);

	if (!checked) {
		exportSettingsLayout->removeItem(textCheckboxLayout);
		exportSettingsLayout->removeItem(fcpXmlCheckboxLayout);
		exportSettingsLayout->removeItem(premiereXmlCheckboxLayout);
		exportSettingsLayout->removeItem(edlCheckboxLayout);
	} else {
		exportSettingsLayout->addLayout(textCheckboxLayout);
		exportSettingsLayout->addLayout(fcpXmlCheckboxLayout);
		exportSettingsLayout->addLayout(premiereXmlCheckboxLayout);
		exportSettingsLayout->addLayout(edlCheckboxLayout);
	}

	QSize size = exportSettingsGroup->sizeHint();
	int newHeight = size.height();
	exportSettingsGroup->setFixedHeight(newHeight);

	settingsDialog->adjustSize();
}

void ChapterMarkerDock::onChapterOnSceneChangeToggled(bool checked)
{
	setIgnoredScenesButton->setVisible(checked);

	QSize size = sceneChangeSettingsGroup->sizeHint();
	int newHeight = size.height();
	sceneChangeSettingsGroup->setFixedHeight(newHeight);

	settingsDialog->adjustSize();
}

void ChapterMarkerDock::onSetIgnoredScenesClicked()
{
	if (!ignoredScenesDialog) {
		ignoredScenesDialog = createIgnoredScenesUI();
	}
	ignoredScenesDialog->show();
	ignoredScenesDialog->raise();
	ignoredScenesDialog->activateWindow();
}

void ChapterMarkerDock::onSetPresetChaptersButtonClicked()
{
	if (!presetChaptersDialog) {
		setupPresetChaptersDialog();
	}

	// Populate the chaptersListWidget with presetChapters
	chaptersListWidget->clear();
	for (const auto &chapter : presetChapters) {
		chaptersListWidget->addItem(chapter);
	}

	presetChaptersDialog->show();
	presetChaptersDialog->raise();
	presetChaptersDialog->activateWindow();
}

//--------------------PRESET CHAPTERS--------------------
void ChapterMarkerDock::setupPresetChaptersDialog()
{
	presetChaptersDialog = new QDialog(this);
	DialogChrome chrome = ApplyDialogChrome(presetChaptersDialog, obs_module_text("GeneralSettingsSetPresetHotkeys"));
	QVBoxLayout *dialogLayout = chrome.contentLayout;
	QVBoxLayout *footerLayout = chrome.footerLayout;

	// Explanation label
	QLabel *explanationLabel = new QLabel(obs_module_text("GeneralSettingsSetPresetChaptersExplanation"), presetChaptersDialog);
	explanationLabel->setWordWrap(true);
	explanationLabel->setStyleSheet(GetLabelStyle());
	dialogLayout->addWidget(explanationLabel);

	// Input field for new chapter names
	presetChapterNameInput = new QLineEdit(presetChaptersDialog);
	presetChapterNameInput->setPlaceholderText(obs_module_text("SetPresetHotkeysChapterNameInput"));
	presetChapterNameInput->setToolTip(obs_module_text("SetPresetHotkeysChapterNameInputTooltip"));
	presetChapterNameInput->setStyleSheet(GetInputStyle());
	dialogLayout->addWidget(presetChapterNameInput);

	// Add and Remove buttons
	QHBoxLayout *buttonsLayout = new QHBoxLayout();
	addChapterButton = CreateStyledButton(obs_module_text("SetPresetHotkeysAddChapter"), "primary");
	addChapterButton->setToolTip(obs_module_text("SetPresetHotkeysAddChapterTooltip"));
	removeChapterButton = CreateStyledButton(obs_module_text("SetPresetHotkeyRemoveChapter"), "danger");
	removeChapterButton->setToolTip(obs_module_text("SetPresetHotkeyRemoveChapterTooltip"));
	buttonsLayout->addWidget(addChapterButton);
	buttonsLayout->addWidget(removeChapterButton);
	dialogLayout->addLayout(buttonsLayout);

	// List widget to display chapters
	chaptersListWidget = new QListWidget(presetChaptersDialog);
	chaptersListWidget->setStyleSheet(GetListWidgetStyle());
	dialogLayout->addWidget(chaptersListWidget);

	// Connections for buttons
	connect(addChapterButton, &QPushButton::clicked, this, [this]() {
		QString chapterName = presetChapterNameInput->text().trimmed();
		if (!chapterName.isEmpty() && !presetChapters.contains(chapterName)) {
			presetChapters.append(chapterName);
			chaptersListWidget->addItem(chapterName);
			presetChapterNameInput->clear();
			registerChapterHotkey(chapterName);
		}
	});

	connect(removeChapterButton, &QPushButton::clicked, this, [this]() {
		QList<QListWidgetItem *> selectedItems = chaptersListWidget->selectedItems();
		for (QListWidgetItem *item : selectedItems) {
			QString chapterName = item->text();
			presetChapters.removeOne(chapterName);
			delete item;
			unregisterChapterHotkey(chapterName);
		}
	});

	// Footer buttons
	QHBoxLayout *buttonRow = new QHBoxLayout();
	buttonRow->addStretch();
	QPushButton *okBtn = CreateStyledButton("OK", "primary");
	QPushButton *cancelBtn = CreateStyledButton("Cancel", "secondary");
	buttonRow->addWidget(cancelBtn);
	buttonRow->addWidget(okBtn);
	footerLayout->addLayout(buttonRow);

	connect(okBtn, &QPushButton::clicked, presetChaptersDialog, &QDialog::accept);
	connect(cancelBtn, &QPushButton::clicked, presetChaptersDialog, &QDialog::reject);
}

void ChapterMarkerDock::registerChapterHotkey(const QString &chapterName)
{
	if (!chapterHotkeys.contains(chapterName)) {
		obs_hotkey_id hotkeyId = obs_hotkey_register_frontend(QT_TO_UTF8(chapterName), QT_TO_UTF8(chapterName),
								      AddChapterMarkerHotkey, this);

		if (hotkeyId != OBS_INVALID_HOTKEY_ID) {
			chapterHotkeys.insert(chapterName, hotkeyId);
		}
	}
}

void ChapterMarkerDock::unregisterChapterHotkey(const QString &chapterName)
{
	if (chapterHotkeys.contains(chapterName)) {
		obs_hotkey_id hotkeyId = chapterHotkeys.value(chapterName);
		obs_hotkey_unregister(hotkeyId);
		chapterHotkeys.remove(chapterName);
	}
}

void ChapterMarkerDock::SaveChapterHotkeys(obs_data_t *settings)
{
	obs_data_array_t *hotkeysArray = obs_data_array_create();
	for (const auto &chapterName : chapterHotkeys.keys()) {
		obs_data_t *hotkeyData = obs_data_create();
		obs_data_set_string(hotkeyData, "chapterName", QT_TO_UTF8(chapterName));

		obs_data_array_t *hotkeySaveArray = obs_hotkey_save(chapterHotkeys[chapterName]);
		obs_data_set_array(hotkeyData, "hotkeyData", hotkeySaveArray);
		obs_data_array_release(hotkeySaveArray);

		obs_data_array_push_back(hotkeysArray, hotkeyData);
		obs_data_release(hotkeyData);
	}
	obs_data_set_array(settings, "chapterHotkeys", hotkeysArray);
	obs_data_array_release(hotkeysArray);
}

void ChapterMarkerDock::LoadChapterHotkeys(obs_data_t *settings)
{
	obs_data_array_t *hotkeysArray = obs_data_get_array(settings, "chapterHotkeys");
	if (!hotkeysArray)
		return;

	for (size_t i = 0; i < obs_data_array_count(hotkeysArray); ++i) {
		obs_data_t *hotkeyData = obs_data_array_item(hotkeysArray, i);
		const char *chapterName = obs_data_get_string(hotkeyData, "chapterName");
		obs_data_array_t *hotkeyLoadArray = obs_data_get_array(hotkeyData, "hotkeyData");

		if (chapterName && hotkeyLoadArray) {
			obs_hotkey_id hotkeyId =
				obs_hotkey_register_frontend(chapterName, chapterName, AddChapterMarkerHotkey, this);

			if (hotkeyId != OBS_INVALID_HOTKEY_ID) {
				obs_hotkey_load(hotkeyId, hotkeyLoadArray);
				chapterHotkeys.insert(QString::fromUtf8(chapterName), hotkeyId);
			}
			obs_data_array_release(hotkeyLoadArray);
		}
		obs_data_release(hotkeyData);
	}
	obs_data_array_release(hotkeysArray);
}

void ChapterMarkerDock::LoadPresetChapters(obs_data_t *settings)
{
	obs_data_array_t *chaptersArray = obs_data_get_array(settings, "presetChapters");
	if (chaptersArray) {
		for (size_t i = 0; i < obs_data_array_count(chaptersArray); ++i) {
			obs_data_t *chapterData = obs_data_array_item(chaptersArray, i);
			const char *chapterName = obs_data_get_string(chapterData, "chapterName");

			if (chapterName) {
				presetChapters.append(QString::fromUtf8(chapterName));
			}
			obs_data_release(chapterData);
		}
		obs_data_array_release(chaptersArray);
	}
}

//--------------------IGNORED SCENES UI--------------------
QDialog *ChapterMarkerDock::createIgnoredScenesUI()
{
	QDialog *dialog = new QDialog(this);
	DialogChrome chrome = ApplyDialogChrome(dialog, obs_module_text("IgnoredScenes"));
	QVBoxLayout *mainLayout = chrome.contentLayout;
	QVBoxLayout *footerLayout = chrome.footerLayout;

	ignoredScenesListWidget = new QListWidget(dialog);
	ignoredScenesListWidget->setSelectionMode(QAbstractItemView::MultiSelection);
	ignoredScenesListWidget->setToolTip(obs_module_text("IgnoredScenesTooltip"));
	ignoredScenesListWidget->setStyleSheet(GetListWidgetStyle());

	// Disable horizontal scrolling
	ignoredScenesListWidget->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

	// Populate the list widget with OBS scene names
	populateIgnoredScenesListWidget();

	// Adjust the width of the list widget to fit the contents
	int longestNameWidth = ignoredScenesListWidget->sizeHintForColumn(0);
	ignoredScenesListWidget->setFixedWidth(longestNameWidth + 30); // Add some padding

	// Calculate the height for 10 entries
	int rowHeight = ignoredScenesListWidget->sizeHintForRow(0);
	int listHeight = rowHeight * 10;
	ignoredScenesListWidget->setFixedHeight(listHeight);

	mainLayout->addWidget(ignoredScenesListWidget);

	// Footer buttons
	QHBoxLayout *buttonRow = new QHBoxLayout();
	buttonRow->addStretch();
	QPushButton *okBtn = CreateStyledButton("OK", "primary");
	QPushButton *cancelBtn = CreateStyledButton("Cancel", "secondary");
	buttonRow->addWidget(cancelBtn);
	buttonRow->addWidget(okBtn);
	footerLayout->addLayout(buttonRow);

	connect(okBtn, &QPushButton::clicked, this, &ChapterMarkerDock::saveIgnoredScenes);
	connect(cancelBtn, &QPushButton::clicked, dialog, &QDialog::reject);

	// Set the size policy to Preferred for width and Fixed for height
	dialog->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);

	// Adjust the dialog size initially to fit the contents
	dialog->adjustSize();

	return dialog;
}

void ChapterMarkerDock::populateIgnoredScenesListWidget()
{
	ignoredScenesListWidget->clear();

	char **scene_names = obs_frontend_get_scene_names();
	if (scene_names) {
		for (char **name = scene_names; *name; name++) {
			QListWidgetItem *item = new QListWidgetItem(QString::fromUtf8(*name), ignoredScenesListWidget);
			// Check if this scene is in the ignoredScenes list and select it if it is
			if (ignoredScenes.contains(QString::fromUtf8(*name))) {
				item->setSelected(true);
			}
		}
		bfree(scene_names);
	}
}

void ChapterMarkerDock::saveIgnoredScenes()
{
	ignoredScenes.clear();
	QList<QListWidgetItem *> selectedItems = ignoredScenesListWidget->selectedItems();
	for (QListWidgetItem *item : selectedItems) {
		ignoredScenes << item->text();
	}

	// Save the settings
	SaveSettings();

	if (ignoredScenesDialog) {
		ignoredScenesDialog->accept();
	}
}

//--------------------FILE MANAGEMENT--------------------
void ChapterMarkerDock::createExportFiles()
{
	if (!exportChaptersToFileEnabled) {
		return;
	}

	obs_output_t *output = obs_frontend_get_recording_output();
	if (!output) {
		blog(LOG_ERROR, "[StreamUP Record Chapter Manager] Could not get the recording output.");
		return;
	}

	obs_data_t *settings = obs_output_get_settings(output);
	if (!settings) {
		blog(LOG_ERROR, "[StreamUP Record Chapter Manager] Could not get the recording output settings.");
		obs_output_release(output);
		return;
	}

	const char *recording_path = obs_data_get_string(settings, "path");
	if (!recording_path || strlen(recording_path) == 0) {
		blog(LOG_ERROR, "[StreamUP Record Chapter Manager] Could not get the recording output path.");
		obs_data_release(settings);
		obs_output_release(output);
		return;
	}

	QString outputPath = QString::fromUtf8(recording_path);
	obs_data_release(settings);
	obs_output_release(output);

	blog(LOG_INFO, "[StreamUP Record Chapter Manager] Recording path: %s", QT_TO_UTF8(outputPath));

	QFileInfo fileInfo(outputPath);
	QString baseName = fileInfo.completeBaseName();
	QString directoryPath = fileInfo.absolutePath();

	if (exportChaptersToTextEnabled) {
		const QString chapterFilePath = directoryPath + "/" + baseName + Constants::TEXT_FILE_SUFFIX;
		QFile file(chapterFilePath);
		if (file.open(QIODevice::WriteOnly | QIODevice::Text)) {
			QTextStream out(&file);
			out << "Chapter Markers for " << baseName << "\n";
			file.close();
			blog(LOG_INFO, "[StreamUP Record Chapter Manager] Created chapter file: %s", QT_TO_UTF8(chapterFilePath));
			setExportTextFilePath(chapterFilePath);
		} else {
			blog(LOG_ERROR, "[StreamUP Record Chapter Manager] Failed to create chapter file: %s",
			     QT_TO_UTF8(chapterFilePath));
		}
	}

	if (exportChaptersToFCPXMLEnabled) {
		const QString fcpXmlFilePath = directoryPath + "/" + baseName + Constants::FCPXML_FILE_SUFFIX;
		setExportFCPXMLFilePath(fcpXmlFilePath);
		videoOutputPath = outputPath;
		pendingFCPXMLMarkers.clear();
		blog(LOG_INFO, "[StreamUP Record Chapter Manager] FCPXML path staged: %s", QT_TO_UTF8(fcpXmlFilePath));
	}

	if (exportChaptersToPremiereXMLEnabled) {
		const QString premiereXmlFilePath = directoryPath + "/" + baseName + Constants::PREMIEREXML_FILE_SUFFIX;
		QFile premiereXmlFile(premiereXmlFilePath);
		if (premiereXmlFile.open(QIODevice::WriteOnly | QIODevice::Text)) {
			QTextStream out(&premiereXmlFile);
			int fps = getFrameRate();
			bool isNtsc = isNTSCDropFrame();

			out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
			out << "<!DOCTYPE xmeml>\n";
			out << "<xmeml version=\"4\">\n";
			out << "\t<sequence id=\"sequence-1\">\n";
			out << "\t\t<name>" << escapeXml(baseName) << "</name>\n";
			out << "\t\t<rate>\n";
			out << "\t\t\t<timebase>" << fps << "</timebase>\n";
			out << "\t\t\t<ntsc>" << (isNtsc ? "TRUE" : "FALSE") << "</ntsc>\n";
			out << "\t\t</rate>\n";
			out << "\t\t<media>\n";
			out << "\t\t\t<video>\n";
			out << "\t\t\t\t<track>\n";
			out << "\t\t\t\t\t<enabled>TRUE</enabled>\n";
			out << "\t\t\t\t\t<locked>FALSE</locked>\n";
			out << "\t\t\t\t</track>\n";
			out << "\t\t\t</video>\n";
			out << "\t\t</media>\n";
			out << "\t\t<timecode>\n";
			out << "\t\t\t<rate>\n";
			out << "\t\t\t\t<timebase>" << fps << "</timebase>\n";
			out << "\t\t\t\t<ntsc>" << (isNtsc ? "TRUE" : "FALSE") << "</ntsc>\n";
			out << "\t\t\t</rate>\n";
			out << "\t\t\t<string>00;00;00;00</string>\n";
			out << "\t\t\t<frame>0</frame>\n";
			out << "\t\t\t<displayformat>DF</displayformat>\n";
			out << "\t\t</timecode>\n";
			premiereXmlFile.close();
			blog(LOG_INFO, "[StreamUP Record Chapter Manager] Created Premiere XML chapter file: %s", QT_TO_UTF8(premiereXmlFilePath));
			setExportPremiereXMLFilePath(premiereXmlFilePath);
		} else {
			blog(LOG_ERROR, "[StreamUP Record Chapter Manager] Failed to create Premiere XML chapter file: %s",
			     QT_TO_UTF8(premiereXmlFilePath));
		}
	}

	if (exportChaptersToEDLEnabled) {
		const QString edlFilePath = directoryPath + "/" + baseName + Constants::EDL_FILE_SUFFIX;
		QFile edlFile(edlFilePath);
		if (edlFile.open(QIODevice::WriteOnly | QIODevice::Text)) {
			QTextStream out(&edlFile);
			bool isDropFrame = isNTSCDropFrame();
			out << "TITLE: " << baseName << "\n";
			out << "FCM: " << (isDropFrame ? "DROP FRAME" : "NON-DROP FRAME") << "\n\n";
			edlFile.close();
			blog(LOG_INFO, "[StreamUP Record Chapter Manager] Created EDL chapter file: %s", QT_TO_UTF8(edlFilePath));
			setExportEDLFilePath(edlFilePath);
		} else {
			blog(LOG_ERROR, "[StreamUP Record Chapter Manager] Failed to create EDL chapter file: %s",
			     QT_TO_UTF8(edlFilePath));
		}
	}
}

void ChapterMarkerDock::setExportTextFilePath(const QString &filePath)
{
	exportTextFilePath = filePath;
}

void ChapterMarkerDock::writeChapterToTextFile(const QString &chapterName, const QString &timestamp, const QString &chapterSource)
{
	if (!exportChaptersToFileEnabled || !exportChaptersToTextEnabled) {
		return;
	}

	if (exportTextFilePath.isEmpty()) {
		blog(LOG_ERROR, "[StreamUP Record Chapter Manager] Chapter file path is not set, creating a new file.");
		createExportFiles();
		return;
	}

	QString fullChapterName = appendChapterSource(chapterName, chapterSource, addChapterSourceEnabled);

	QString content = QString("%1 - %2\n").arg(timestamp, fullChapterName);
	if (!writeToFile(exportTextFilePath, content)) {
		blog(LOG_ERROR, "[StreamUP Record Chapter Manager] Failed to open text file: %s", QT_TO_UTF8(exportTextFilePath));
	}
}

void ChapterMarkerDock::setExportFCPXMLFilePath(const QString &filePath)
{
	exportFCPXMLFilePath = filePath;
}

void ChapterMarkerDock::setExportPremiereXMLFilePath(const QString &filePath)
{
	exportPremiereXMLFilePath = filePath;
}

void ChapterMarkerDock::setExportEDLFilePath(const QString &filePath)
{
	exportEDLFilePath = filePath;
}

QString ChapterMarkerDock::convertTimestampToTimecode(const QString &timestamp, int frameNumber) const
{
	// Convert HH:MM:SS timestamp to HH:MM:SS:FF timecode format
	// Parse the timestamp
	QTime time = QTime::fromString(timestamp, "HH:mm:ss");
	if (!time.isValid()) {
		return "00:00:00:00"; // Default fallback
	}

	// Format: HH:MM:SS:FF where FF is frame number (00-29 for 30fps)
	// For markers, we use frame 00 for start and 01 for end (1 frame duration)
	return QString("%1:%2:%3:%4")
		.arg(time.hour(), 2, 10, QChar('0'))
		.arg(time.minute(), 2, 10, QChar('0'))
		.arg(time.second(), 2, 10, QChar('0'))
		.arg(frameNumber, 2, 10, QChar('0'));
}

void ChapterMarkerDock::writeChapterToFCPXMLFile(const QString &chapterName, const QString &timestamp, const QString &chapterSource)
{
	if (!exportChaptersToFileEnabled || !exportChaptersToFCPXMLEnabled) {
		return;
	}

	if (exportFCPXMLFilePath.isEmpty()) {
		blog(LOG_ERROR, "[StreamUP Record Chapter Manager] FCP XML file path is not set, creating a new file.");
		createExportFiles();
		return;
	}

	pendingFCPXMLMarkers.append({chapterName, timestamp, chapterSource});
	fcpMarkerID++;
}

void ChapterMarkerDock::writeChapterToPremiereXMLFile(const QString &chapterName, const QString &timestamp, const QString &chapterSource)
{
	if (!exportChaptersToFileEnabled || !exportChaptersToPremiereXMLEnabled) {
		return;
	}

	if (exportPremiereXMLFilePath.isEmpty()) {
		blog(LOG_ERROR, "[StreamUP Record Chapter Manager] Premiere XML file path is not set, creating a new file.");
		createExportFiles();
		return;
	}

	// Convert timestamp HH:MM:SS to frame number
	QTime time = QTime::fromString(timestamp, "HH:mm:ss");
	int totalSeconds = time.hour() * 3600 + time.minute() * 60 + time.second();
	int fps = getFrameRate();
	int frameNumber = totalSeconds * fps;

	QFile file(exportPremiereXMLFilePath);
	if (!file.open(QIODevice::Append | QIODevice::Text)) {
		blog(LOG_ERROR, "[StreamUP Record Chapter Manager] Failed to open Premiere XML file: %s", QT_TO_UTF8(exportPremiereXMLFilePath));
		return;
	}

	QString fullChapterName = appendChapterSource(chapterName, chapterSource, addChapterSourceEnabled);

	QTextStream out(&file);
	out << "\t\t<marker>\n";
	out << "\t\t\t<comment></comment>\n";
	out << "\t\t\t<name>" << escapeXml(fullChapterName) << "</name>\n";
	out << "\t\t\t<in>" << frameNumber << "</in>\n";
	out << "\t\t\t<out>-1</out>\n";
	out << "\t\t</marker>\n";
	file.close();
}

void ChapterMarkerDock::closeFCPXMLFile()
{
	if (!exportChaptersToFCPXMLEnabled || exportFCPXMLFilePath.isEmpty()) {
		return;
	}

	obs_video_info ovi;
	int fps_num = 30000, fps_den = 1001;
	int width = 1920, height = 1080;
	if (obs_get_video_info(&ovi) && ovi.fps_den > 0) {
		fps_num = static_cast<int>(ovi.fps_num);
		fps_den = static_cast<int>(ovi.fps_den);
		width = static_cast<int>(ovi.output_width);
		height = static_cast<int>(ovi.output_height);
	}

	QString frameDur = fcpxmlFrameDuration(fps_num, fps_den);
	QString posterOff = fcpxmlPosterOffset(fps_num, fps_den);
	QString formatName = fcpxmlFormatName(fps_num, fps_den, height);

	// Use last marker timestamp as duration — the "End" marker is always last and
	// corresponds to recording stop time, so declared duration <= actual file duration.
	int durationSecs = 1;
	for (const auto &m : pendingFCPXMLMarkers) {
		QTime t = QTime::fromString(m.timestamp, "HH:mm:ss");
		if (t.isValid()) {
			int secs = t.hour() * 3600 + t.minute() * 60 + t.second();
			if (secs > durationSecs)
				durationSecs = secs;
		}
	}
	QString totalDur = QString("%1s").arg(durationSecs);

	QFileInfo fi(videoOutputPath.isEmpty() ? exportFCPXMLFilePath : videoOutputPath);
	QString baseName = fi.completeBaseName();

	// FCP X supports these containers natively; MKV causes a hard import error.
	// For MKV recordings we reference the expected .mp4 remux path so FCP X creates
	// an offline clip that can be relinked after OBS auto-remux or manual conversion.
	// Other unsupported formats (FLV, TS...) fall back to <gap>.
	static const QStringList fcpxSupportedExts = {"mp4", "mov", "m4v", "mxf", "mts", "m2ts"};
	QString videoExt = fi.suffix().toLower();
	bool isMkv = (videoExt == "mkv");
	bool useMediaRef = !videoOutputPath.isEmpty() &&
			   (fcpxSupportedExts.contains(videoExt) || isMkv);

	// For MKV: point to the same-name .mp4 file OBS remux produces
	QString videoRefPath = isMkv
				       ? (fi.absolutePath() + "/" + baseName + ".mp4")
				       : videoOutputPath;

	QString uid = QUuid::createUuid().toString(QUuid::WithoutBraces);
	QString fileUrl = useMediaRef ? QUrl::fromLocalFile(videoRefPath).toString() : QString();

	QFile file(exportFCPXMLFilePath);
	if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
		blog(LOG_ERROR, "[StreamUP Record Chapter Manager] Failed to write FCPXML file: %s", QT_TO_UTF8(exportFCPXMLFilePath));
		return;
	}

	QTextStream out(&file);
	out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
	out << "<!DOCTYPE fcpxml>\n";
	out << "<fcpxml version=\"1.9\">\n";
	out << "  <resources>\n";
	out << "    <format id=\"r1\" name=\"" << formatName << "\" frameDuration=\"" << frameDur << "\" width=\"" << width << "\" height=\"" << height << "\"/>\n";
	if (useMediaRef) {
		out << "    <asset id=\"r2\" name=\"" << escapeXml(baseName) << "\" uid=\"" << uid
		    << "\" start=\"0s\" duration=\"" << totalDur << "\" format=\"r1\""
		    << " hasVideo=\"1\" videoSources=\"1\" hasAudio=\"1\" audioSources=\"1\" audioChannels=\"2\">\n";
		out << "      <media-rep kind=\"original-media\" src=\"" << escapeXml(fileUrl) << "\"/>\n";
		out << "    </asset>\n";
	}
	out << "  </resources>\n";
	out << "  <library>\n";
	out << "    <event name=\"" << escapeXml(baseName) << "\">\n";
	out << "      <project name=\"" << escapeXml(baseName) << "\">\n";
	out << "        <sequence duration=\"" << totalDur << "\" format=\"r1\" tcStart=\"0s\" tcFormat=\"NDF\" audioLayout=\"stereo\" audioRate=\"48k\">\n";
	out << "          <spine>\n";
	if (useMediaRef) {
		out << "            <asset-clip ref=\"r2\" offset=\"0s\" name=\"" << escapeXml(baseName)
		    << "\" duration=\"" << totalDur << "\" format=\"r1\" tcFormat=\"NDF\">\n";
	} else {
		out << "            <gap name=\"" << escapeXml(baseName) << "\" offset=\"0s\" duration=\"" << totalDur << "\" start=\"0s\">\n";
	}

	for (const auto &m : pendingFCPXMLMarkers) {
		QString fullName = appendChapterSource(m.name, m.source, addChapterSourceEnabled);
		QString start = fcpxmlChapterStart(m.timestamp);
		out << "              <chapter-marker start=\"" << start << "\" duration=\"" << frameDur
		    << "\" value=\"" << escapeXml(fullName) << "\" posterOffset=\"" << posterOff << "\"/>\n";
	}

	if (useMediaRef) {
		out << "            </asset-clip>\n";
	} else {
		out << "            </gap>\n";
	}
	out << "          </spine>\n";
	out << "        </sequence>\n";
	out << "      </project>\n";
	out << "    </event>\n";
	out << "  </library>\n";
	out << "</fcpxml>\n";
	file.close();

	pendingFCPXMLMarkers.clear();
	blog(LOG_INFO, "[StreamUP Record Chapter Manager] Written FCPXML 1.9 file: %s", QT_TO_UTF8(exportFCPXMLFilePath));
}

void ChapterMarkerDock::closePremiereXMLFile()
{
	if (!exportChaptersToPremiereXMLEnabled || exportPremiereXMLFilePath.isEmpty()) {
		return;
	}

	QFile file(exportPremiereXMLFilePath);
	if (!file.open(QIODevice::Append | QIODevice::Text)) {
		blog(LOG_ERROR, "[StreamUP Record Chapter Manager] Failed to close Premiere XML file: %s", QT_TO_UTF8(exportPremiereXMLFilePath));
		return;
	}

	QTextStream out(&file);
	out << "\t</sequence>\n";
	out << "</xmeml>\n";
	file.close();

	blog(LOG_INFO, "[StreamUP Record Chapter Manager] Closed Premiere XML file: %s", QT_TO_UTF8(exportPremiereXMLFilePath));
}

void ChapterMarkerDock::writeChapterToEDLFile(const QString &chapterName, const QString &timestamp, const QString &chapterSource)
{
	if (!exportChaptersToFileEnabled || !exportChaptersToEDLEnabled) {
		return;
	}

	if (exportEDLFilePath.isEmpty()) {
		blog(LOG_ERROR, "[StreamUP Record Chapter Manager] EDL file path is not set, creating a new file.");
		createExportFiles();
		return;
	}

	QFile file(exportEDLFilePath);
	if (!file.open(QIODevice::Append | QIODevice::Text)) {
		blog(LOG_ERROR, "[StreamUP Record Chapter Manager] Failed to open EDL file: %s", QT_TO_UTF8(exportEDLFilePath));
		return;
	}

	// Convert timestamp to timecode format (HH:MM:SS:FF)
	QString timecodeStart = convertTimestampToTimecode(timestamp, 0);
	QString timecodeEnd = convertTimestampToTimecode(timestamp, 1);

	// EDL format:
	// Event#  Reel   Track  Type  Source In  Source Out  Record In  Record Out
	// Comment line with marker info
	QTextStream out(&file);

	// Write event line
	out << QString("%1  001      V     C        %2 %3 %4 %5  \n")
		.arg(edlEventNumber, 3, 10, QChar('0'))
		.arg(timecodeStart)
		.arg(timecodeEnd)
		.arg(timecodeStart)
		.arg(timecodeEnd);

	// Write comment line with marker metadata
	QString fullChapterName = appendChapterSource(chapterName, chapterSource, addChapterSourceEnabled);

	// Use different colors based on source for visual distinction in DaVinci Resolve
	QString markerColor = "ResolveColorBlue";
	if (chapterSource.contains("Manual")) {
		markerColor = "ResolveColorGreen";
	} else if (chapterSource.contains("Scene")) {
		markerColor = "ResolveColorYellow";
	} else if (chapterSource.contains("Hotkey")) {
		markerColor = "ResolveColorPurple";
	}

	out << fullChapterName << " |C:" << markerColor << " |M:" << chapterName << " |D:1\n\n";

	file.close();

	// Increment event number for next marker
	edlEventNumber++;
}

void ChapterMarkerDock::writeAnnotationToFiles(const QString &annotationText, const QString &timestamp,
					       const QString &annotationSource)
{
	if (!obs_frontend_recording_active()) {
		setAnnotationFeedbackLabel(obs_module_text("AnnotationErrorOutputNotActive"), "error");
		return;
	}

	if (!exportChaptersToFileEnabled) {
		setAnnotationFeedbackLabel(obs_module_text("NoExportMethod"), "error");
		return;
	}

	if (annotationText.isEmpty()) {
		setAnnotationFeedbackLabel(obs_module_text("AnnotationErrorTextIsEmpty"), "error");
		return;
	}

	// Check and create export files if paths are empty
	if (exportTextFilePath.isEmpty() ||
	    (exportChaptersToFCPXMLEnabled && exportFCPXMLFilePath.isEmpty()) ||
	    (exportChaptersToPremiereXMLEnabled && exportPremiereXMLFilePath.isEmpty())) {
		createExportFiles();
	}

	// Prepare the full annotation text including the source
	QString annotationName = QString::fromUtf8(obs_module_text("Annotation"));
	QString fullAnnotationText = "(" + annotationName + ") " + annotationText + " (" + annotationSource + ")";

	// Writing to text file if enabled
	if (exportChaptersToTextEnabled) {
		if (!writeToFile(exportTextFilePath, QString("%1 - %2\n").arg(timestamp, fullAnnotationText))) {
			blog(LOG_ERROR, "[StreamUP Record Chapter Manager] Failed to open text file: %s",
			     QT_TO_UTF8(exportTextFilePath));
			return;
		}
	}

	// Write annotations as markers to FCP XML
	if (exportChaptersToFCPXMLEnabled) {
		writeChapterToFCPXMLFile(fullAnnotationText, timestamp, annotationSource);
	}

	// Write annotations as markers to Premiere XML
	if (exportChaptersToPremiereXMLEnabled) {
		writeChapterToPremiereXMLFile(fullAnnotationText, timestamp, annotationSource);
	}

	setAnnotationFeedbackLabel(obs_module_text("AnnotationSaved"), "good");
	annotationDock->annotationEdit->clear();

	// Emit WebSocket event for the new annotation
	obs_data_t *event_data = obs_data_create();
	obs_data_set_string(event_data, "annotationText", QT_TO_UTF8(annotationText));
	obs_data_set_string(event_data, "timestamp", QT_TO_UTF8(timestamp));
	obs_data_set_string(event_data, "annotationSource", QT_TO_UTF8(annotationSource));
	EmitWebSocketEvent("AnnotationSet", event_data);
	obs_data_release(event_data);
}

void ChapterMarkerDock::setAnnotationFeedbackLabel(const QString &text, const QString &themeID)
{
	annotationDock->feedbackLabel->setText(text);
	annotationDock->feedbackLabel->setProperty("themeID", themeID);
	style()->polish(annotationDock->feedbackLabel);
	annotationDock->feedbackTimer.start();
}

void ChapterMarkerDock::setChapterMarkerFeedbackLabel(const QString &text, const QString &themeID)
{
	feedbackLabel->setText(text);
	feedbackLabel->setProperty("themeID", themeID);
	style()->polish(feedbackLabel);
	feedbackTimer.start();
}

bool ChapterMarkerDock::writeToFile(const QString &filePath, const QString &content)
{
	QFile file(filePath);
	if (!file.open(QIODevice::Append | QIODevice::Text)) {
		return false;
	}

	QTextStream out(&file);
	out << content;
	file.close();
	return true;
}

//--------------------MISC EVENT HANDLERS--------------------
void ChapterMarkerDock::onSceneChanged()
{
	if (chapterOnSceneChangeEnabled && obs_frontend_recording_active()) {
		obs_source_t *current_scene = obs_frontend_get_current_scene();
		if (current_scene) {
			const char *scene_name = obs_source_get_name(current_scene);
			if (scene_name) {
				QString sceneName = QString::fromUtf8(scene_name);
				if (!ignoredScenes.contains(sceneName)) {
					addChapterMarker(sceneName, obs_module_text("ChangeScene"));
				}
			}
			obs_source_release(current_scene); // Always release regardless of scene_name
		}
	}
}

extern bool (*obs_frontend_recording_add_chapter_wrapper)(const char *name);

void ChapterMarkerDock::addChapterMarker(const QString &chapterName, const QString &chapterSource)
{
	QString fullChapterName = chapterName;
	QString sourceText = " (" + chapterSource + ")";

	if (addChapterSourceEnabled) {
		if (!fullChapterName.contains(sourceText)) {
			fullChapterName += sourceText;
		}
	}

	if (insertChapterMarkersInVideoEnabled) {
		if (obs_frontend_recording_add_chapter_wrapper) {
			bool success = obs_frontend_recording_add_chapter_wrapper(QT_TO_UTF8(fullChapterName));
			if (!success) {
				blog(LOG_INFO,
				     "[StreamUP Record Chapter Manager] You have selected to insert chapters into video file. You are not using a compatible file type.");

				if (!incompatibleFileTypeMessageShown) {
					QMessageBox msgBox;
					msgBox.setWindowTitle(obs_module_text("StreamUPChapterMarkerManagerError"));
					msgBox.setIcon(QMessageBox::Warning);
					msgBox.setText(obs_module_text("IncompatibleFileTypeError"));
					msgBox.setInformativeText(obs_module_text("IncompatibleFileType"));
					msgBox.setStandardButtons(QMessageBox::Ok);
					msgBox.setDefaultButton(QMessageBox::Ok);
					msgBox.exec();

					incompatibleFileTypeMessageShown = true;
				}
			}
		}
		auto ph = obs_get_proc_handler();
		calldata cd;
		calldata_init(&cd);
		calldata_set_string(&cd, Constants::AITUM_VERTICAL_PARAM, QT_TO_UTF8(fullChapterName));
		proc_handler_call(ph, Constants::AITUM_VERTICAL_PROC, &cd);
		calldata_free(&cd);
	} // Log and handle the result of adding the chapter marker
	QString timestamp = getCurrentRecordingTime();

	// Always write to the chapter file if enabled
	if (exportChaptersToTextEnabled) {
		writeChapterToTextFile(chapterName, timestamp, chapterSource);
	}

	if (exportChaptersToFCPXMLEnabled) {
		writeChapterToFCPXMLFile(chapterName, timestamp, chapterSource);
	}

	if (exportChaptersToPremiereXMLEnabled) {
		writeChapterToPremiereXMLFile(chapterName, timestamp, chapterSource);
	}

	if (exportChaptersToEDLEnabled) {
		writeChapterToEDLFile(chapterName, timestamp, chapterSource);
	}

	blog(LOG_INFO, "[StreamUP Record Chapter Manager] Added chapter marker: %s", QT_TO_UTF8(fullChapterName));

	updateCurrentChapterLabel(fullChapterName);
	QString feedbackMessage = QString("%1 %2").arg(obs_module_text("NewChapter")).arg(fullChapterName);
	showFeedbackMessage(feedbackMessage, false);

	// Update the global current chapter name (mutex protects WebSocket thread reads)
	{
		QMutexLocker lock(&currentChapterNameMutex);
		currentChapterName = fullChapterName;
	}

	// Move the chapter to the top of the previous chapters list
	QString displayText = fullChapterName;
	if (fullChapterHistoryEnabled) {
		displayText = timestamp + " - " + fullChapterName;
	}

	QList<QListWidgetItem *> items = previousChaptersList->findItems(displayText, Qt::MatchExactly);
	if (!items.isEmpty()) {
		delete previousChaptersList->takeItem(previousChaptersList->row(items.first()));
	}
	previousChaptersList->insertItem(0, displayText);

	chapters.insert(0, chapterName);
	timestamps.insert(0, timestamp);

	// Emit WebSocket event for the new chapter marker
	obs_data_t *event_data = obs_data_create();
	obs_data_set_string(event_data, "chapterName", QT_TO_UTF8(chapterName));
	obs_data_set_string(event_data, "chapterSource", QT_TO_UTF8(chapterSource));
	EmitWebSocketEvent("ChapterMarkerSet", event_data);
	obs_data_release(event_data);

	// After the first run, set the flag to false
	isFirstRunInRecording = false;
}

void ChapterMarkerDock::onAddChapterMarker(const QString &chapterName, const QString &chapterSource)
{
	addChapterMarker(chapterName, chapterSource);
}

void ChapterMarkerDock::onAddAnnotation(const QString &annotationText, const QString &annotationSource)
{
	writeAnnotationToFiles(annotationText, getCurrentRecordingTime(), annotationSource);
}

int ChapterMarkerDock::getFrameRate() const
{
	obs_video_info ovi;
	if (obs_get_video_info(&ovi) && ovi.fps_den > 0) {
		return static_cast<int>(round(static_cast<double>(ovi.fps_num) / ovi.fps_den));
	}
	return Constants::DEFAULT_FPS;
}

//--------------------UTILITY FUNCTIONS--------------------
void ChapterMarkerDock::applyThemeIDToButton(QPushButton *button, const QString &themeID)
{
	if (!button) {
		return;
	}

	button->setProperty("themeID", themeID);
	button->setMinimumSize(Constants::BUTTON_MIN_WIDTH, Constants::BUTTON_MIN_HEIGHT);
	button->setMaximumSize(Constants::BUTTON_MAX_WIDTH, Constants::BUTTON_MAX_HEIGHT);
	button->setIconSize(QSize(Constants::BUTTON_ICON_SIZE, Constants::BUTTON_ICON_SIZE));
	button->style()->unpolish(button);
	button->style()->polish(button);
}

QString ChapterMarkerDock::getChapterName() const
{
	return chapterNameInput->text();
}

void ChapterMarkerDock::resetRecordingStartFrameCount()
{
	// Store the current frame count when recording starts
	// This allows us to calculate timestamps relative to the recording start
	recordingStartFrameCount = obs_get_total_frames();
	blog(LOG_INFO, "[StreamUP Record Chapter Manager] Recording started at frame: %llu", (unsigned long long)recordingStartFrameCount);
}

QString ChapterMarkerDock::getCurrentRecordingTime() const
{
	// Use obs_get_total_frames() to get the live capture frame count
	// instead of obs_output_get_total_frames() which returns the encoder's
	// output frame count (which lags 1-2 seconds behind due to buffering)
	const uint64_t currentFrames = obs_get_total_frames();

	// Calculate frames elapsed since recording started
	const uint64_t framesElapsed = currentFrames - recordingStartFrameCount;

	obs_video_info ovi;
	QString recordingTimeString = Constants::DEFAULT_TIMESTAMP;

	if (obs_get_video_info(&ovi)) {
		const double frameRate = static_cast<double>(ovi.fps_num) / ovi.fps_den;
		if (frameRate > 0.0) {
			const uint64_t totalSeconds = static_cast<uint64_t>(framesElapsed / frameRate);
			// Use manual calculation instead of QTime to support recordings longer than 24 hours
			const int hours = static_cast<int>(totalSeconds / 3600);
			const int minutes = static_cast<int>((totalSeconds % 3600) / 60);
			const int seconds = static_cast<int>(totalSeconds % 60);
			recordingTimeString = QString("%1:%2:%3")
						      .arg(hours, 2, 10, QChar('0'))
						      .arg(minutes, 2, 10, QChar('0'))
						      .arg(seconds, 2, 10, QChar('0'));
		}
	}

	return recordingTimeString;
}

//--------------------CONFIGS--------------------
void ChapterMarkerDock::LoadSettings(obs_data_t *settings)
{
	// Default chapter name (fall back to constant if empty/missing)
	const char *savedName = obs_data_get_string(settings, "defaultChapterName");
	defaultChapterName = (savedName && *savedName) ? QString::fromUtf8(savedName)
						       : QString::fromUtf8(Constants::DEFAULT_CHAPTER_NAME);
	useIncrementalChapterNames = obs_data_get_bool(settings, "useIncrementalChapterNames");

	// Set chapter on scene change
	chapterOnSceneChangeEnabled = obs_data_get_bool(settings, "chapterOnSceneChangeEnabled");

	// Previous chapters
	showPreviousChaptersEnabled = obs_data_get_bool(settings, "showPreviousChaptersEnabled");
	fullChapterHistoryEnabled = obs_data_get_bool(settings, "fullChapterHistoryEnabled");

	// Write to files
	exportChaptersToFileEnabled = obs_data_get_bool(settings, "exportChaptersToFileEnabled");
	exportChaptersToTextEnabled = obs_data_get_bool(settings, "exportChaptersToTextEnabled");
	exportChaptersToFCPXMLEnabled = obs_data_get_bool(settings, "exportChaptersToFCPXmlEnabled");
	exportChaptersToPremiereXMLEnabled = obs_data_get_bool(settings, "exportChaptersToPremiereXmlEnabled");
	exportChaptersToEDLEnabled = obs_data_get_bool(settings, "exportChaptersToEDLEnabled");

	// Write chapters to video
	insertChapterMarkersInVideoEnabled = obs_data_get_bool(settings, "insertChapterMarkersInVideoEnabled");

	// Add chapter source
	addChapterSourceEnabled = obs_data_get_bool(settings, "addChapterSourceEnabled");

	// Load ignored scenes
	ignoredScenes.clear();
	obs_data_array_t *ignoredScenesArray = obs_data_get_array(settings, "ignoredScenes");
	if (ignoredScenesArray) {
		size_t count = obs_data_array_count(ignoredScenesArray);
		for (size_t i = 0; i < count; ++i) {
			obs_data_t *sceneData = obs_data_array_item(ignoredScenesArray, i);
			const char *sceneName = obs_data_get_string(sceneData, "sceneName");
			if (sceneName) {
				ignoredScenes << QString::fromUtf8(sceneName);
			}
			obs_data_release(sceneData);
		}
		obs_data_array_release(ignoredScenesArray);
	}
}

void ChapterMarkerDock::SaveSettings()
{
	obs_data_t *settings = obs_data_create();

	// Default chapter name
	obs_data_set_string(settings, "defaultChapterName",
			    defaultChapterNameEdit->text().isEmpty()
				    ? obs_module_text("Chapter")
				    : QT_TO_UTF8(defaultChapterNameEdit->text()));
	obs_data_set_bool(settings, "useIncrementalChapterNames", useIncrementalChapterNames);

	// Set chapter on scene change
	obs_data_set_bool(settings, "chapterOnSceneChangeEnabled", chapterOnSceneChangeCheckbox->isChecked());

	// Previous chapters
	obs_data_set_bool(settings, "showPreviousChaptersEnabled", showPreviousChaptersCheckbox->isChecked());
	obs_data_set_bool(settings, "fullChapterHistoryEnabled", fullChapterHistoryCheckbox->isChecked());

	// Write to files
	obs_data_set_bool(settings, "exportChaptersToFileEnabled", exportChaptersToFileCheckbox->isChecked());
	obs_data_set_bool(settings, "exportChaptersToTextEnabled", exportChaptersToTextCheckbox->isChecked());
	obs_data_set_bool(settings, "exportChaptersToFCPXmlEnabled", exportChaptersToFCPXMLCheckbox->isChecked());
	obs_data_set_bool(settings, "exportChaptersToPremiereXmlEnabled", exportChaptersToPremiereXMLCheckbox->isChecked());
	obs_data_set_bool(settings, "exportChaptersToEDLEnabled", exportChaptersToEDLCheckbox->isChecked());

	// Write chapters to video
	obs_data_set_bool(settings, "insertChapterMarkersInVideoEnabled", insertChapterMarkersCheckbox->isChecked());

	// Add chapter source
	obs_data_set_bool(settings, "addChapterSourceEnabled", addChapterSourceCheckbox->isChecked());

	// Save ignored scenes
	obs_data_array_t *ignoredScenesArray = obs_data_array_create();
	for (const QString &sceneName : ignoredScenes) {
		obs_data_t *sceneData = obs_data_create();
		obs_data_set_string(sceneData, "sceneName", QT_TO_UTF8(sceneName));
		obs_data_array_push_back(ignoredScenesArray, sceneData);
		obs_data_release(sceneData);
	}
	obs_data_set_array(settings, "ignoredScenes", ignoredScenesArray);
	obs_data_array_release(ignoredScenesArray);

	SaveLoadSettingsCallback(settings, true);

	obs_data_release(settings);
}
