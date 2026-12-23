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
    if (status_.phase == Phase::Error) {
        return status_.error_message;
    }
    if (status_.phase == Phase::Idle && status_.last_result == "failed") {
        return status_.last_message.isEmpty() ? QStringLiteral("上一次录像失败") : status_.last_message;
    }
    return idle_preview_error_;
}

QUrl RecorderController::previewUrl() const
{
    if (pending_) {
        return QUrl();
    }
    if (status_.phase == Phase::Recording) {
        QUrl url(status_.preview_url);
        if (url.host() == "0.0.0.0") {  // 后端监听所有网卡，本机连接要用回环地址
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
    idle_preview_error_.clear();
    runner_.enqueue(previewCommand("stop"));
    runRecordScript("start",
                    profiles_.selected().environment()
                        << "RECORD_APP_RECORD_MODE=manual" << "RECORD_APP_LIVE_MUX_OUTPUT=" + output
                        << "RECORD_APP_PREVIEW_ENABLE=1" << setting("RECORD_APP_PREVIEW_BIND", "0.0.0.0")
                        << setting("RECORD_APP_PREVIEW_PORT", "8080"),
                    kStartTimeoutMs);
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

bool RecorderController::selectProfile(int index)
{
    if (!canStart()) {
        return false;
    }
    if (index == profiles_.selectedIndex()) {
        return true;
    }
    if (!profiles_.select(index)) {
        control_error_ = QStringLiteral("保存录像配置失败");
        emit changed();
        return false;
    }
    if (!config_.mock) {  // 预览尺寸可能变了：停掉旧的，下一次轮询会用新配置启动
        idle_preview_running_ = false;
        runner_.enqueue(previewCommand("stop"));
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
    ScriptCommand script;
    script.script = resolvePath("scripts/record_app_control.sh");
    script.argument = command;
    script.environment = environment + QStringList{"RECORD_APP_ROOT=" + config_.root, "RECORD_APP_STATUS_PATH=" + config_.status_path};
    script.timeout_ms = timeout_ms;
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

// ---------- 状态 ----------

void RecorderController::poll()
{
    readStatus();
    if (!config_.mock) {
        checkStale();
        maintainIdlePreview();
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
    if (opened && AppStatus::parse(file.readAll(), &status_, &read_error_)) {
        read_failures_ = 0;
        return;
    }
    // 偶尔读不到时保留上一次的状态，避免界面闪烁和误操作
    if (++read_failures_ >= kMaxReadFailures) {
        status_.phase = Phase::Unreadable;
    }
}

// 录像程序每秒更新一次状态。长时间没有更新说明它可能已经异常退出，由脚本检查并改正状态文件。
void RecorderController::checkStale()
{
    if (!isBusy(status_.phase) || runner_.busy() ||
        QFileInfo(config_.status_path).lastModified().msecsTo(QDateTime::currentDateTime()) < config_.stale_ms ||
        (stale_checked_.isValid() && stale_checked_.elapsed() < config_.stale_ms)) {
        return;
    }
    stale_checked_.start();
    refresh();
}

// ---------- 空闲预览 ----------

QString RecorderController::idlePreviewPort() const
{
    return envOr("RECORD_APP_IDLE_PREVIEW_PORT", "8081");
}

ScriptCommand RecorderController::previewCommand(const QString &command) const
{
    ScriptCommand script;
    script.script = resolvePath("scripts/preview_only_control.sh");
    script.argument = command;
    script.environment = QStringList{"RECORD_APP_ROOT=" + config_.root, "RECORD_APP_IDLE_PREVIEW_PORT=" + idlePreviewPort()};
    script.timeout_ms = kPreviewTimeoutMs;
    return script;
}

void RecorderController::maintainIdlePreview()
{
    if (!canStart() || runner_.busy() || idle_preview_running_ ||
        (idle_preview_failed_.isValid() && idle_preview_failed_.elapsed() < config_.preview_retry_ms)) {
        return;
    }
    ScriptCommand script = previewCommand("start");  // 已经在运行时脚本直接返回成功
    script.done = [this](bool ok, const QString &output) {
        idle_preview_starting_ = false;
        idle_preview_running_ = ok && canStart();
        idle_preview_error_ = ok ? QString() : QStringLiteral("空闲预览启动失败：%1").arg(output.right(200));
        if (ok) {
            idle_preview_failed_.invalidate();
        } else {
            idle_preview_failed_.start();
        }
        emit changed();
    };
    idle_preview_starting_ = true;
    runner_.enqueue(script);
}

void RecorderController::idlePreviewLost()
{
    if (idle_preview_running_) {
        idle_preview_running_ = false;
        idle_preview_failed_.start();  // 稍后重试
        emit changed();
    }
}

void RecorderController::shutdown()
{
    poll_timer_.stop();
    if (config_.mock) {
        return;
    }
    const bool stop_preview = idle_preview_running_ || idle_preview_starting_;
    // 预览脚本正在启动时要等它写好进程号，否则停不掉；用户已经点了开始或停止时也让脚本做完
    runner_.drain(pending_ ? kStopTimeoutMs : 2000);
    if (stop_preview) {
        const ScriptCommand command = previewCommand("stop");
        QProcess process;
        process.setProgram(command.script);
        process.setArguments({command.argument});
        process.setProcessEnvironment(command.fullEnvironment());
        process.setStandardOutputFile(QProcess::nullDevice());
        process.setStandardErrorFile(QProcess::nullDevice());
        process.startDetached();  // 不等它结束，窗口立即关闭
    }
}

}  // namespace frontend
