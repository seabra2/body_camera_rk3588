#include "RecorderController.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>

namespace frontend {

namespace {

constexpr int kMaxReadFailures = 5;
constexpr int kStartTimeoutMs = 20000;
constexpr int kStopTimeoutMs = 30000;  // 脚本要等录像文件封装完成
constexpr int kPreviewTimeoutMs = 10000;
constexpr int kStandbyTimeoutMs = 20000;
constexpr int kMaxPrerollSeconds = 30;  // 与 record_app_control.sh 相同
constexpr int kMarkedNoticeMs = 2000;

QString envOr(const char *name, const QString &fallback)
{
    const QString value = qEnvironmentVariable(name).trimmed();
    return value.isEmpty() ? fallback : value;
}

QString setting(const char *name, const QString &fallback)
{
    return QStringLiteral("%1=%2").arg(QLatin1String(name), envOr(name, fallback));
}

bool isBusy(Phase phase)
{
    return phase == Phase::Starting || phase == Phase::Recording || phase == Phase::Stopping;
}

}  // namespace

RecorderController::RecorderController(const ControllerConfig &config, QObject *parent) : QObject(parent), config_(config)
{
    profiles_.load(envOr("RECORD_APP_RECORD_PROFILES", resolvePath("configs/record_profiles/record_profiles.json")),
                   resolvePath("runtime/selected_record_profile.json"));
    settings_path_ = resolvePath("runtime/frontend_settings.json");
    preroll_seconds_ = qBound(0, readJsonFile(settings_path_).value("preroll_seconds").toInt(), kMaxPrerollSeconds);
    connect(&poll_timer_, &QTimer::timeout, this, [this]() { poll(); });
}

void RecorderController::begin()
{
    poll_timer_.start(config_.poll_ms);
    poll();
}

QString RecorderController::resolvePath(const QString &path) const
{
    return path.isEmpty() ? QString() : QDir(config_.root).absoluteFilePath(path);
}

bool RecorderController::canStop() const
{
    // 状态未知时也允许停止：录像可能还在进行，脚本发现没有录像时不会做什么
    return !pending_ && (status_.phase == Phase::Starting || status_.phase == Phase::Recording || status_.phase == Phase::Unreadable);
}

QString RecorderController::message() const
{
    if (!control_error_.isEmpty()) {
        return control_error_;
    }
    if (status_.phase == Phase::Unreadable) {
        return QStringLiteral("读不到录像状态，请点“刷新状态”：%1").arg(read_error_);
    }
    if (preroll_seconds_ > 0 && !idle_error_.isEmpty()) {
        return idle_error_;  // 比状态文件里的说明更具体
    }
    if (status_.phase == Phase::Error) {
        return status_.error_message;
    }
    if (status_.phase == Phase::Idle && status_.last_result == "failed") {
        return status_.last_message.isEmpty() ? QStringLiteral("上一次录像失败") : status_.last_message;
    }
    return idle_error_;
}

QUrl RecorderController::previewUrl() const
{
    if (pending_ && pending_phase_ == Phase::Stopping) {
        return QUrl();
    }
    if (status_.phase == Phase::Recording || status_.standby) {  // 从待机开始录像时，预览不中断
        QUrl url(status_.preview_url);
        if (url.host() == "0.0.0.0") {  // 调试时可以让后端监听所有网卡，界面在本机，连接要用回环地址
            url.setHost("127.0.0.1");
        }
        return url;
    }
    return idle_preview_running_ ? QUrl(QStringLiteral("http://127.0.0.1:%1/stream.mjpg").arg(idlePreviewPort())) : QUrl();
}

// ---------- 用户操作 ----------

void RecorderController::start()
{
    if (!canStart()) {
        return;
    }
    if (config_.mock) {
        config_.status_path = resolvePath("tests/fixtures/record_app_status_recording.json");
        poll();
        return;
    }

    const QString output = resolvePath(QStringLiteral("media/test_output/record_app_gui_manual_%1.mp4")
                                           .arg(QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss")));
    // 即使不是自己启动的也要停：上次异常退出时可能留下一个占着摄像头的预览进程
    idle_preview_running_ = false;
    idle_error_.clear();
    runner_.enqueue(previewCommand("stop"));
    runRecordScript("start",
                    recordEnvironment() << "RECORD_APP_LIVE_MUX_OUTPUT=" + output,
                    kStartTimeoutMs);
}

// 待机和从待机开始录像要使用相同的参数
QStringList RecorderController::recordEnvironment() const
{
    return profiles_.selected().environment()
           << "RECORD_APP_RECORD_MODE=manual" << "RECORD_APP_PREVIEW_ENABLE=1"
           << setting("RECORD_APP_PREVIEW_BIND", "127.0.0.1") << setting("RECORD_APP_PREVIEW_PORT", "8080");
}

void RecorderController::stop()
{
    if (!canStop()) {
        return;
    }
    if (config_.mock) {
        config_.status_path = resolvePath("tests/fixtures/record_app_status_idle.json");
        poll();
        return;
    }
    runRecordScript("stop", {}, kStopTimeoutMs);
}

void RecorderController::mark()
{
    if (!canMark()) {
        return;
    }
    if (config_.mock) {
        marked_.start();
        emit changed();
        return;
    }
    runRecordScript("mark", {}, kStartTimeoutMs);
}

bool RecorderController::justMarked() const
{
    return marked_.isValid() && marked_.elapsed() < kMarkedNoticeMs;
}

void RecorderController::refresh()
{
    if (!config_.mock && !pending_ && !runner_.busy()) {
        runRecordScript("status", {}, kStartTimeoutMs);
    }
}

void RecorderController::findCameras()
{
    profiles_.setUsbCameras(findUsbCameras(config_.usb_links_dir, config_.video_names_dir));
}

bool RecorderController::applySettings(int profile, int preroll_seconds)
{
    if (!canStart()) {
        return false;
    }
    const bool same_preroll = preroll_seconds == preroll_seconds_;
    if (profile == profiles_.selectedIndex() && same_preroll) {
        return true;
    }
    if ((profile != profiles_.selectedIndex() && !profiles_.select(profile)) ||
        (!same_preroll && !writeJsonFile(settings_path_, {{"preroll_seconds", preroll_seconds}}))) {
        control_error_ = QStringLiteral("保存录像配置失败");
        emit changed();
        return false;
    }
    preroll_seconds_ = preroll_seconds;
    if (!config_.mock) {
        stopIdle();  // 停掉旧的，下一次轮询会用新配置启动
    }
    emit changed();
    return true;
}

void RecorderController::runRecordScript(const QString &command, const QStringList &environment, int timeout_ms)
{
    const bool changes_phase = command == "start" || command == "stop";
    const QString action = command == "start"  ? QStringLiteral("开始录像")
                           : command == "stop" ? QStringLiteral("停止录像")
                           : command == "mark" ? QStringLiteral("标记重点")
                                               : QStringLiteral("刷新状态");
    ScriptCommand script = recordCommand(command, environment, timeout_ms);
    script.done = [this, command, changes_phase, action](bool ok, const QString &output) {
        if (changes_phase) {  // 刷新状态期间用户可能又点了开始，不能把它的等待标记清掉
            pending_ = false;
        }
        if (!ok) {
            // 脚本会附上后端日志，最后几行最有用
            control_error_ = QStringLiteral("%1失败：%2").arg(action, output.right(300));
        } else if (command == "mark") {
            marked_.start();
        }
        poll();
    };
    if (changes_phase) {
        pending_ = true;
        pending_phase_ = command == "start" ? Phase::Starting : Phase::Stopping;
    }
    control_error_.clear();
    runner_.enqueue(script);
    emit changed();
}

ScriptCommand RecorderController::recordCommand(const QString &command, const QStringList &environment, int timeout_ms) const
{
    ScriptCommand script;
    script.script = resolvePath("scripts/record_app_control.sh");
    script.arguments = QStringList{command};
    const RecordProfile &profile = profiles_.selected();
    if (command == "start" || command == "standby") {
        script.arguments << profile.mode();
    } else if (!profile.device().isEmpty()) {
        script.environment << "RECORD_APP_CAPTURE_DEVICE=" + profile.device();  // 脚本据此更新摄像头是否正常
    }
    script.environment += environment + QStringList{"RECORD_APP_ROOT=" + config_.root, "RECORD_APP_STATUS_PATH=" + config_.status_path};
    script.timeout_ms = timeout_ms;
    return script;
}

// ---------- 状态 ----------

void RecorderController::poll()
{
    readStatus();
    if (!config_.mock) {
        checkStale();
        maintainIdle();
    }
    emit changed();
}

void RecorderController::readStatus()
{
    QFile file(config_.status_path);
    if (!file.exists() && status_.phase == Phase::Idle) {
        read_failures_ = 0;  // 还没有录过像
        status_ = AppStatus();
        return;
    }
    const bool opened = file.open(QIODevice::ReadOnly);
    read_error_ = opened ? QString() : file.errorString();
    const AppStatus previous = status_;
    if (opened && AppStatus::parse(file.readAll(), &status_, &read_error_)) {
        read_failures_ = 0;
        if (status_.last_result.isEmpty() || status_.last_result == "none") {  // 待机时文件里没有上一次录像的结果，要继续显示
            status_.last_result = previous.last_result;
            status_.last_path = previous.last_path;
            status_.last_message = previous.last_message;
            status_.last_size_bytes = previous.last_size_bytes;
            status_.segment_count = previous.segment_count;
        }
        return;
    }
    // 偶尔读不到时保留上一次的状态，避免界面闪烁和误操作
    if (++read_failures_ >= kMaxReadFailures) {
        status_.phase = Phase::Unreadable;
    }
}

// 录像和待机时，录像程序每秒更新一次状态。长时间没有更新说明它可能已经异常退出，由脚本检查并改正状态文件。
void RecorderController::checkStale()
{
    if ((!isBusy(status_.phase) && !status_.standby) || runner_.busy() ||
        QFileInfo(config_.status_path).lastModified().msecsTo(QDateTime::currentDateTime()) < config_.stale_ms ||
        (stale_checked_.isValid() && stale_checked_.elapsed() < config_.stale_ms)) {
        return;
    }
    stale_checked_.start();
    refresh();
}

// ---------- 空闲预览和待机 ----------

QString RecorderController::idlePreviewPort() const
{
    return envOr("RECORD_APP_IDLE_PREVIEW_PORT", "8081");
}

ScriptCommand RecorderController::previewCommand(const QString &command) const
{
    ScriptCommand script;
    script.script = resolvePath("scripts/preview_only_control.sh");
    script.arguments = QStringList{command};
    script.environment = QStringList{"RECORD_APP_ROOT=" + config_.root, "RECORD_APP_IDLE_PREVIEW_PORT=" + idlePreviewPort()};
    script.timeout_ms = kPreviewTimeoutMs;
    return script;
}

void RecorderController::maintainIdle()
{
    // 已经在待机时什么都不做：它可能是按键程序启动的，也在使用摄像头
    if (!canStart() || runner_.busy() || idle_preview_running_ || status_.standby ||
        (idle_failed_.isValid() && idle_failed_.elapsed() < config_.preview_retry_ms)) {
        return;
    }
    const bool standby = preroll_seconds_ > 0;
    if (standby) {
        // 待机可能启动成功后又很快出错，不能连续重启
        if (status_.phase == Phase::Error && standby_attempt_.isValid() && standby_attempt_.elapsed() < config_.preview_retry_ms) {
            return;
        }
        standby_attempt_.start();
        standby_started_ = true;
        runner_.enqueue(previewCommand("stop"));  // 上次异常退出时留下的预览进程会占着摄像头
    }
    // 已经在运行时脚本直接返回成功
    ScriptCommand script =
        standby ? recordCommand("standby", recordEnvironment() << QStringLiteral("RECORD_APP_PREROLL_SEC=%1").arg(preroll_seconds_),
                                kStandbyTimeoutMs)
                : previewCommand("start");
    script.done = [this, standby](bool ok, const QString &output) {
        idle_starting_ = false;
        idle_preview_running_ = ok && !standby && canStart();
        idle_error_ = ok        ? QString()
                      : standby ? QStringLiteral("待机预录启动失败：%1").arg(output.right(200))
                                : QStringLiteral("空闲预览启动失败：%1").arg(output.right(200));
        if (standby) {
            readStatus();
        }
        if (ok) {
            idle_failed_.invalidate();
        } else {
            idle_failed_.start();
        }
        emit changed();
    };
    idle_starting_ = true;
    runner_.enqueue(script);
}

void RecorderController::stopIdle()
{
    idle_preview_running_ = false;
    idle_error_.clear();
    idle_failed_.invalidate();
    ScriptCommand stop_preview = previewCommand("stop");
    // 预览可能正在启动，它的回调排在前面，会把标记又改成“运行中”，所以停掉之后再清一次
    stop_preview.done = [this](bool, const QString &) { idle_preview_running_ = false; };
    runner_.enqueue(stop_preview);
    if (status_.standby || idle_starting_) {  // 没有待机时脚本什么也不做
        runner_.enqueue(recordCommand("stop", {}, kStopTimeoutMs));
    }
}

void RecorderController::idlePreviewLost()
{
    if (idle_preview_running_) {
        idle_preview_running_ = false;
        idle_failed_.start();  // 稍后重试
        emit changed();
    }
}

void RecorderController::shutdown()
{
    poll_timer_.stop();
    if (config_.mock) {
        return;
    }
    const bool stop_preview = idle_preview_running_ || (idle_starting_ && preroll_seconds_ == 0);
    // 预览或待机正在启动时要等脚本写好进程号，否则停不掉；用户已经点了开始或停止时也让脚本做完
    runner_.drain(pending_ ? kStopTimeoutMs : standby_started_ && runner_.busy() ? kStandbyTimeoutMs : 2000);
    readStatus();  // 等待期间可能已经从待机开始录像，这时不能停
    QList<ScriptCommand> commands;
    if (stop_preview) {
        commands << previewCommand("stop");
    }
    if (standby_started_ && status_.standby) {
        commands << recordCommand("stop", {}, kStopTimeoutMs);
    }
    for (const ScriptCommand &command : commands) {
        QProcess process;
        process.setProgram(command.script);
        process.setArguments(command.arguments);
        process.setProcessEnvironment(command.fullEnvironment());
        process.setStandardOutputFile(QProcess::nullDevice());
        process.setStandardErrorFile(QProcess::nullDevice());
        process.startDetached();  // 不等它结束，窗口立即关闭
    }
}

}  // namespace frontend
