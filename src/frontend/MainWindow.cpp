#include "MainWindow.hpp"

#include <QButtonGroup>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDateTime>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QPainter>
#include <QPushButton>
#include <QShortcut>
#include <QStackedWidget>
#include <QStyle>
#include <QVBoxLayout>

namespace frontend {

namespace {

constexpr int kIdlePreviewFailures = 3;  // 空闲预览连续连不上这么多次，就重新启动它

const char kStyle[] = R"(
QMainWindow, QWidget#page { background: #07111f; }
QWidget { color: #e5eefb; font-size: 14px; }
QFrame[role="bar"] { background: #0f172a; border: 1px solid #273449; border-radius: 8px; }
QFrame[role="card"] { background: #111827; border: 1px solid #334155; border-radius: 9px; }
QLabel[role="title"] { font-size: 22px; font-weight: bold; }
QLabel[role="hint"] { color: #93a4bb; font-size: 13px; }
QLabel[role="value"] { font-size: 13px; font-weight: bold; }
QLabel[role="pill"], QLabel[role="state"] { background: #1e293b; border: 1px solid #475569; border-radius: 7px;
    padding: 3px 10px; font-size: 14px; font-weight: bold; }
QLabel[role="state"] { padding: 8px; font-size: 22px; }
QLabel[role="note"] { background: #0b1626; border: 1px solid #334155; border-radius: 7px; padding: 6px 8px; font-size: 13px; }
QLabel[role="alert"] { background: #2a1620; color: #fecaca; border: 1px solid #b91c1c; border-radius: 7px;
    padding: 6px 8px; font-size: 12px; }
QLabel[role="hit"] { background: #dc2626; color: #ffffff; border: 1px solid #fca5a5; border-radius: 7px;
    padding: 6px 10px; font-size: 20px; font-weight: bold; }
QLabel[tone="good"] { background: #14532d; border-color: #22c55e; }
QLabel[tone="busy"] { background: #713f12; border-color: #facc15; }
QLabel[tone="record"] { background: #7f1d1d; border-color: #f87171; }
QLabel[tone="bad"] { background: #7f1d1d; border-color: #f87171; }
QListWidget { outline: 0; selection-background-color: #1d4ed8; background: #020617; border: 1px solid #334155; border-radius: 7px; padding: 4px; }
QListWidget::item { padding: 8px; border-bottom: 1px solid #1f2937; }
QListWidget::item:selected { background: #1d4ed8; color: #ffffff; }
QPushButton { background: #2563eb; color: #ffffff; border: 1px solid #60a5fa; border-radius: 7px;
    min-height: 42px; padding: 0 12px; font-size: 16px; font-weight: bold; }
QPushButton:pressed { background: #1d4ed8; }
QPushButton[role="stop"] { background: #b91c1c; border-color: #f87171; }
QPushButton[role="mark"] { background: #b45309; border-color: #fbbf24; }
QPushButton[role="plain"] { background: #1f2937; border-color: #64748b; }
QPushButton[role="choice"] { background: #020617; border-color: #334155; }
QPushButton[role="choice"]:checked { background: #1d4ed8; border-color: #60a5fa; }
QPushButton:disabled { background: #334155; color: #94a3b8; border-color: #475569; }
)";

template <typename Widget>
Widget *withRole(Widget *widget, const char *role, const char *name = "")
{
    widget->setProperty("role", role);
    widget->setObjectName(name);
    return widget;
}

// 颜色只在变化时更新，重新套用样式比较耗时
void setTone(QLabel *label, const char *tone)
{
    if (label->property("tone").toString() != QLatin1String(tone)) {
        label->setProperty("tone", tone);
        label->style()->unpolish(label);
        label->style()->polish(label);
    }
}

const char *phaseTone(Phase phase)
{
    switch (phase) {
    case Phase::Idle: return "good";
    case Phase::Starting:
    case Phase::Stopping: return "busy";
    case Phase::Recording: return "record";
    case Phase::Error:
    case Phase::Unreadable: return "bad";
    }
    return "";
}

QString deviceText(const QString &status)
{
    if (status == "ok") {
        return QStringLiteral("正常");
    }
    if (status == "disabled") {
        return QStringLiteral("关闭");
    }
    if (status == "unavailable") {
        return QStringLiteral("不可用");
    }
    return status == "idle" ? QStringLiteral("空闲") : QStringLiteral("未知");
}

// 取值见后端的 RtspOutput::stateName
QString streamText(const QString &status)
{
    if (status == "streaming") {
        return QStringLiteral("推流中");
    }
    if (status == "reconnecting") {
        return QStringLiteral("推流中断");
    }
    return status == "connecting" ? QStringLiteral("推流连接中") : QStringLiteral("未推流");
}

QString sizeText(int width, int height, const QString &fps)
{
    return width > 0 ? QStringLiteral("%1x%2@%3").arg(width).arg(height).arg(fps) : QStringLiteral("未知");
}

QString durationText(qint64 ms)
{
    const qint64 seconds = qMax<qint64>(0, ms / 1000);
    const QLatin1Char zero('0');
    return QStringLiteral("%1:%2:%3")
        .arg(seconds / 3600, 2, 10, zero)
        .arg(seconds / 60 % 60, 2, 10, zero)
        .arg(seconds % 60, 2, 10, zero);
}

}  // namespace

// ---------- PreviewView ----------

PreviewView::PreviewView(QWidget *parent) : QWidget(parent)
{
    setAttribute(Qt::WA_OpaquePaintEvent);
    setMinimumSize(320, 180);
}

void PreviewView::showFrame(const QImage &image)
{
    image_ = image;
    update();
}

void PreviewView::showMessage(const QString &message)
{
    if (!image_.isNull() || message != message_) {
        image_ = QImage();
        message_ = message;
        update();
    }
}

void PreviewView::paintEvent(QPaintEvent *)
{
    QPainter painter(this);
    painter.fillRect(rect(), QColor(2, 6, 23));
    if (image_.isNull()) {
        painter.setPen(QColor(186, 230, 253));
        painter.drawText(rect(), Qt::AlignCenter | Qt::TextWordWrap, message_);
        return;
    }
    QRect target(QPoint(0, 0), image_.size().scaled(size(), Qt::KeepAspectRatio));
    target.moveCenter(rect().center());
    painter.drawImage(target, image_);
}

// ---------- 搭建界面 ----------

MainWindow::MainWindow(const ControllerConfig &config, QWidget *parent)
    : QMainWindow(parent), mock_(config.mock), controller_(config)
{
    setWindowTitle(QStringLiteral("智能执法记录仪"));
    setStyleSheet(kStyle);
    pages_ = new QStackedWidget(this);
    pages_->addWidget(buildMainPage());
    pages_->addWidget(buildConfigPage());
    setCentralWidget(pages_);

    for (const QKeySequence &key : {QKeySequence(Qt::Key_Escape), QKeySequence(Qt::Key_Q), QKeySequence(Qt::CTRL | Qt::Key_Q)}) {
        connect(new QShortcut(key, this), &QShortcut::activated, this, [this]() { close(); });
    }
    connect(&preview_client_, &MjpegClient::frameReady, this, [this](const QImage &image) { preview_->showFrame(image); });
    connect(&preview_client_, &MjpegClient::stopped, this, [this]() { refreshPreview(); });
    connect(&preview_client_, &MjpegClient::connectFailed, this, [this](int failures) {
        if (failures >= kIdlePreviewFailures && controller_.phase() != Phase::Recording) {
            controller_.idlePreviewLost();
        }
    });
    connect(&controller_, &RecorderController::changed, this, [this]() { refreshView(); });
    controller_.begin();
}

QWidget *MainWindow::buildMainPage()
{
    auto *page = new QWidget;
    page->setObjectName("page");
    auto *content = new QHBoxLayout;
    content->setSpacing(8);
    content->addWidget(buildPreviewPanel(), 1);
    content->addWidget(buildSidePanel());
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(8, 8, 8, 8);
    layout->setSpacing(8);
    layout->addWidget(buildTopBar());
    layout->addLayout(content, 1);
    return page;
}

QWidget *MainWindow::buildTopBar()
{
    auto *bar = withRole(new QFrame, "bar");
    top_info_ = withRole(new QLabel, "hint", "topInfo");
    auto *layout = new QHBoxLayout(bar);
    layout->addWidget(withRole(new QLabel(QStringLiteral("智能执法记录仪")), "title"));
    layout->addStretch(1);
    layout->addWidget(top_info_);
    return bar;
}

QWidget *MainWindow::buildPreviewPanel()
{
    auto *panel = withRole(new QFrame, "card");
    live_badge_ = withRole(new QLabel, "pill", "live");
    duration_ = withRole(new QLabel, "pill", "duration");
    stream_badge_ = withRole(new QLabel, "pill", "stream");
    hit_ = withRole(new QLabel, "hit", "hit");
    hit_->setTextFormat(Qt::PlainText);  // 原因来自用户的名单，不当作网页解析
    hit_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);  // 文字再长也不撑大窗口
    hit_->hide();
    preview_ = new PreviewView;

    auto *header = new QHBoxLayout;
    header->addWidget(live_badge_);
    header->addWidget(duration_);
    header->addStretch(1);
    header->addWidget(stream_badge_);
    auto *layout = new QVBoxLayout(panel);
    layout->addLayout(header);
    layout->addWidget(hit_);
    layout->addWidget(preview_, 1);
    return panel;
}

QLabel *MainWindow::addInfoRow(QGridLayout *grid, const QString &title, const char *name)
{
    const int row = grid->rowCount();
    auto *value = withRole(new QLabel, "value", name);
    grid->addWidget(withRole(new QLabel(title), "hint"), row, 0);
    grid->addWidget(value, row, 1);
    return value;
}

QWidget *MainWindow::buildSidePanel()
{
    auto *panel = withRole(new QFrame, "card");
    panel->setFixedWidth(300);

    state_ = withRole(new QLabel, "state", "state");
    state_->setAlignment(Qt::AlignCenter);
    last_record_ = withRole(new QLabel, "note", "lastRecord");
    message_ = withRole(new QLabel, "alert", "message");
    message_->setWordWrap(true);
    message_->setMaximumHeight(72);
    message_->setTextFormat(Qt::PlainText);  // 内容来自日志，不当作网页解析

    auto *grid = new QGridLayout;
    grid->setColumnStretch(1, 1);
    grid->setVerticalSpacing(3);
    profile_ = addInfoRow(grid, QStringLiteral("配置"), "profile");
    video_ = addInfoRow(grid, QStringLiteral("录像"), "video");
    capture_ = addInfoRow(grid, QStringLiteral("实际采集"), "capture");
    camera_ = addInfoRow(grid, QStringLiteral("摄像头"), "camera");
    audio_ = addInfoRow(grid, QStringLiteral("音频"), "audio");
    preview_state_ = addInfoRow(grid, QStringLiteral("预览"), "previewState");
    ai_ = addInfoRow(grid, QStringLiteral("AI"), "ai");
    storage_ = addInfoRow(grid, QStringLiteral("剩余空间"), "storage");
    temperature_ = addInfoRow(grid, QStringLiteral("温度"), "temperature");

    start_button_ = withRole(new QPushButton(QStringLiteral("开始录像")), "", "start");
    stop_button_ = withRole(new QPushButton(QStringLiteral("停止录像")), "stop", "stop");
    mark_button_ = withRole(new QPushButton(QStringLiteral("标记重点")), "mark", "mark");
    mark_button_->setToolTip(QStringLiteral("保留正在录的分段和前一段，空间不足时不会被删除"));
    profile_button_ = withRole(new QPushButton(QStringLiteral("录像配置")), "plain", "openProfiles");
    refresh_button_ = withRole(new QPushButton(QStringLiteral("刷新状态")), "plain", "refresh");
    auto *quit_button = withRole(new QPushButton(QStringLiteral("退出界面")), "plain", "quit");
    quit_button->setToolTip(QStringLiteral("只关闭界面，不停止正在进行的录像"));
    connect(start_button_, &QPushButton::clicked, this, [this]() { controller_.start(); });
    connect(stop_button_, &QPushButton::clicked, this, [this]() { controller_.stop(); });
    connect(mark_button_, &QPushButton::clicked, this, [this]() { controller_.mark(); });
    connect(profile_button_, &QPushButton::clicked, this, [this]() { openConfigPage(); });
    connect(refresh_button_, &QPushButton::clicked, this, [this]() { controller_.refresh(); });
    connect(quit_button, &QPushButton::clicked, this, [this]() { close(); });

    auto *buttons = new QGridLayout;
    buttons->addWidget(start_button_, 0, 0);
    buttons->addWidget(stop_button_, 0, 1);
    buttons->addWidget(mark_button_, 1, 0);
    buttons->addWidget(profile_button_, 1, 1);
    buttons->addWidget(refresh_button_, 2, 0);
    buttons->addWidget(quit_button, 2, 1);

    auto *layout = new QVBoxLayout(panel);
    layout->setContentsMargins(10, 10, 10, 10);
    layout->addWidget(state_);
    layout->addWidget(last_record_);
    layout->addLayout(grid);
    layout->addWidget(message_);
    layout->addStretch(1);
    layout->addLayout(buttons);
    return panel;
}

QWidget *MainWindow::buildConfigPage()
{
    auto *page = new QWidget;
    page->setObjectName("page");
    profile_list_ = new QListWidget;
    auto *apply = withRole(new QPushButton(QStringLiteral("应用并返回")), "", "applyProfile");
    auto *cancel = withRole(new QPushButton(QStringLiteral("取消")), "plain", "cancelProfile");
    connect(apply, &QPushButton::clicked, this, [this]() { applySettings(); });
    connect(cancel, &QPushButton::clicked, this, [this]() {
        pages_->setCurrentIndex(0);
        refreshView();
    });

    preroll_buttons_ = new QButtonGroup(page);
    auto *preroll = new QHBoxLayout;
    for (const int seconds : {0, 5, 10, 30}) {
        const QByteArray name = "preroll" + QByteArray::number(seconds);
        auto *button = withRole(new QPushButton(seconds == 0 ? QStringLiteral("关闭") : QStringLiteral("%1 秒").arg(seconds)),
                                "choice", name.constData());
        button->setCheckable(true);
        preroll_buttons_->addButton(button, seconds);
        preroll->addWidget(button);
    }

    auto *buttons = new QHBoxLayout;
    buttons->addWidget(apply);
    buttons->addWidget(cancel);
    auto *layout = new QVBoxLayout(page);
    layout->addWidget(withRole(new QLabel(QStringLiteral("录像配置")), "title"));
    layout->addWidget(withRole(new QLabel(QStringLiteral("选择后用于下一次录像。没有看到 USB 摄像头时，插好后重新打开本页")), "hint"));
    layout->addWidget(profile_list_, 1);
    layout->addWidget(withRole(new QLabel(QStringLiteral("预录")), "title"));
    layout->addWidget(withRole(new QLabel(QStringLiteral("录像开头带上按下“开始”之前的几秒。空闲时摄像头和编码器一直工作，耗电更多")), "hint"));
    layout->addLayout(preroll);
    layout->addLayout(buttons);
    return page;
}

// ---------- 操作 ----------

void MainWindow::openConfigPage()
{
    controller_.findCameras();
    profile_list_->clear();
    for (const RecordProfile &profile : controller_.profiles().all()) {
        const bool missing = profile.isUsb() && !QFileInfo::exists(profile.device());
        profile_list_->addItem(QStringLiteral("%1%2\n录像 %3，预览 %4")
                                   .arg(profile.name, missing ? QStringLiteral("（未连接）") : QString(), profile.videoText(),
                                        profile.previewText()));
    }
    profile_list_->setCurrentRow(controller_.profiles().selectedIndex());
    if (QAbstractButton *button = preroll_buttons_->button(controller_.prerollSeconds())) {
        button->setChecked(true);
    }
    pages_->setCurrentIndex(1);
    refreshPreview();
}

void MainWindow::applySettings()
{
    // 设置文件里可能是别的秒数，这时没有按钮被选中，保持原值
    const int preroll = preroll_buttons_->checkedId();
    controller_.applySettings(profile_list_->currentRow(), preroll < 0 ? controller_.prerollSeconds() : preroll);  // 失败原因会显示在主页面上
    pages_->setCurrentIndex(0);
    refreshView();
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    // 先让窗口消失，再等脚本收尾
    hide();
    preview_client_.setUrl(QUrl());
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    controller_.shutdown();
    event->accept();
}

// ---------- 刷新显示 ----------

QString MainWindow::stateText() const
{
    if (controller_.phase() == Phase::Starting) {
        const QString &step = controller_.status().startup_state;
        if (step == "camera_opened") {
            return QStringLiteral("摄像头已打开");
        }
        if (step == "encoder_ready") {
            return QStringLiteral("编码器已就绪");
        }
    }
    if (controller_.phase() == Phase::Idle && controller_.status().standby) {
        return controller_.status().startup_state == "capturing" ? QStringLiteral("待机预录中") : QStringLiteral("正在启动待机");
    }
    return phaseText(controller_.phase());
}

QString MainWindow::lastRecordText() const
{
    const AppStatus &status = controller_.status();
    const bool saved = status.last_result == "completed" || status.last_result == "stopped";
    if (status.last_result == "failed") {
        return QStringLiteral("最近录像：失败");
    }
    if (!saved || status.last_path.isEmpty()) {
        return QStringLiteral("最近录像：无");
    }
    const QString name = QFileInfo(status.last_path).fileName();
    return QStringLiteral("最近录像：已保存，%1 MB%2\n%3")
        .arg(static_cast<double>(status.last_size_bytes) / (1024.0 * 1024.0), 0, 'f', 1)
        .arg(status.segment_count > 1 ? QStringLiteral("，%1 段").arg(status.segment_count) : QString())
        .arg(last_record_->fontMetrics().elidedText(name, Qt::ElideMiddle, 250));
}

void MainWindow::refreshView()
{
    const AppStatus &status = controller_.status();
    const Phase phase = controller_.phase();
    const bool recording = phase == Phase::Recording;

    top_info_->setText((mock_ ? QStringLiteral("模拟模式  ") : QString()) + QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss"));
    state_->setText(stateText());
    setTone(state_, phaseTone(phase));
    last_record_->setText(lastRecordText());

    duration_->setText(recording ? durationText(status.elapsed_ms) : QStringLiteral("--:--:--"));
    // 推流、音频和 AI 的状态只在录像时有意义，停止后状态文件里留下的是上一次的值
    const QString stream = recording ? status.rtsp_status : QString();
    stream_badge_->setText(streamText(stream));
    setTone(stream_badge_, stream == "streaming" ? "good" : stream == "reconnecting" ? "bad" : "");
    audio_->setText(recording ? deviceText(status.audio_status) : QStringLiteral("未录音"));
    if (recording && status.ai_status == "ok") {
        ai_summary_.update(controller_.resolvePath(status.ai_result_path));
        ai_->setText(ai_summary_.text());
    } else {
        ai_->setText(recording ? deviceText(status.ai_status) : QStringLiteral("未运行"));
    }

    const RecordProfile &profile = controller_.profiles().selected();
    profile_->setText(recording && !status.record_profile.isEmpty() ? status.record_profile : profile.id);
    video_->setText(recording && status.video_width > 0
                        ? sizeText(status.video_width, status.video_height, QString::number(status.video_fps))
                        : profile.videoText());
    capture_->setText(recording ? sizeText(status.capture_width, status.capture_height, status.capture_fps > 0.0 ? QString::number(status.capture_fps, 'f', 2) : QStringLiteral("--"))
                                : QStringLiteral("未采集"));
    camera_->setText(deviceText(status.camera_status));
    storage_->setText(status.disk_free_bytes > 0
                          ? QStringLiteral("%1 GB").arg(static_cast<double>(status.disk_free_bytes) / (1024.0 * 1024.0 * 1024.0), 0, 'f', 1)
                          : QStringLiteral("未知"));
    temperature_->setText(status.temperature_c > 0.0 ? QStringLiteral("%1 ℃").arg(status.temperature_c, 0, 'f', 1)
                                                     : QStringLiteral("未知"));

    QStringList warnings;
    if (recording && !status.time_warning.isEmpty()) {
        warnings << QStringLiteral("系统时间不对，水印和车牌的时间会出错");  // 位置小，详细说明在日志里
    }
    if (recording && !status.fps_warning.isEmpty()) {
        warnings << QStringLiteral("帧率异常：%1").arg(status.fps_warning);
    }
    const QString message = controller_.message().isEmpty() ? warnings.join(QStringLiteral("；")) : controller_.message();
    message_->setText(message);
    message_->setToolTip(message);
    message_->setVisible(!message.isEmpty());

    start_button_->setEnabled(controller_.canStart());
    stop_button_->setEnabled(controller_.canStop());
    mark_button_->setEnabled(controller_.canMark());
    mark_button_->setText(controller_.justMarked() ? QStringLiteral("已标记 ✓") : QStringLiteral("标记重点"));
    profile_button_->setEnabled(controller_.canStart());
    refreshHit();
    refreshPreview();
}

// 命中名单的车牌一直显示到录像结束，现场的人不用一直盯着屏幕
void MainWindow::refreshHit()
{
    const AppStatus &status = controller_.status();
    // 停止后状态文件里还留着上一次的命中，所以只在录像中显示
    const bool visible = controller_.phase() == Phase::Recording && !status.last_hit_id.isEmpty();
    hit_->setVisible(visible);
    if (!visible) {
        return;
    }
    const QString gap = QStringLiteral("  ");
    const QString head = QStringLiteral("命中名单") + gap + status.last_hit_plate;
    const QString tail = gap + status.last_hit_time.section('T', 1).left(8);  // 2026-12-23T10:23:45+0800
    // 放不下时只省略原因，车牌和时间总能看到。预览画面和提示一样宽，而提示刚显示时还没有布局
    const QFontMetrics metrics = hit_->fontMetrics();
    const int margin = hit_->width() - hit_->contentsRect().width();
    const int space = preview_->width() - margin - metrics.horizontalAdvance(head + gap + tail);
    const QString reason = metrics.elidedText(status.last_hit_reason.simplified(), Qt::ElideRight, space);
    hit_->setText(head + (reason.isEmpty() ? QString() : gap + reason) + tail);
}

void MainWindow::refreshPreview()
{
    const QUrl url = pages_->currentIndex() == 0 ? controller_.previewUrl() : QUrl();
    preview_client_.setUrl(url);

    const bool recording = controller_.phase() == Phase::Recording;
    const bool playing = preview_client_.playing();
    live_badge_->setText(recording ? QStringLiteral("● 录像") : playing ? QStringLiteral("● 实时") : QStringLiteral("○ 无画面"));
    setTone(live_badge_, recording ? "record" : playing ? "good" : "");
    preview_state_->setText(playing ? QStringLiteral("正常") : url.isEmpty() ? QStringLiteral("未开启") : QStringLiteral("连接中"));
    if (!playing) {
        const Phase phase = controller_.phase();
        preview_->showMessage(!url.isEmpty()                 ? QStringLiteral("正在连接预览…")
                              : recording                    ? QStringLiteral("预览不可用，录像不受影响")
                              : phase == Phase::Starting     ? QStringLiteral("正在启动录像…")
                              : phase == Phase::Stopping     ? QStringLiteral("正在保存录像…")
                                                             : QStringLiteral("预览未就绪"));
    }
}

}  // namespace frontend
