#ifndef RECORD_DEVICE_APP_FRONTEND_RECORDER_CONTROLLER_HPP
#define RECORD_DEVICE_APP_FRONTEND_RECORDER_CONTROLLER_HPP

#include "AppStatus.hpp"
#include "RecordProfiles.hpp"
#include "ScriptRunner.hpp"

#include <QElapsedTimer>
#include <QObject>
#include <QTimer>
#include <QUrl>

namespace frontend {

struct ControllerConfig {
    QString root;         // 项目根目录，脚本、配置和录像都在下面
    QString status_path;  // 录像程序写的状态文件
    QString usb_links_dir = "/dev/v4l/by-id";
    QString video_names_dir = "/sys/class/video4linux";
    bool mock = false;    // 只展示 tests/fixtures 里的状态，不执行脚本
    int poll_ms = 500;
    int preview_retry_ms = 5000;
    int stale_ms = 10000;  // 录像时状态文件超过这个时间没有更新，就让脚本检查进程是否还在
};

// 录像流程控制，和界面无关：读状态文件、执行控制脚本、空闲时维持预览或待机预录。
//
// 摄像头只能被一个进程打开。没有启用预录时，空闲时由“仅预览”进程使用，开始录像前先停掉它，录像结束后再启动。
// 启用预录时，空闲时由待机的录像程序使用，它同时提供预览，开始录像时不需要重新打开摄像头。
class RecorderController : public QObject {
    Q_OBJECT

public:
    explicit RecorderController(const ControllerConfig &config, QObject *parent = nullptr);

    void begin();
    void start();
    void stop();
    void mark();  // 把正在录的分段和前一段标记为重点，循环覆盖时不删除
    void refresh();
    void findCameras();  // 重新查找 USB 摄像头，更新配置列表
    // 保存选择的录像配置和预录秒数（0 表示不预录），并重新启动空闲预览或待机
    bool applySettings(int profile, int preroll_seconds);
    void idlePreviewLost();  // 空闲预览连不上，可能进程已经退出
    void shutdown();         // 退出界面：停止空闲预览和待机，不影响录像

    Phase phase() const { return pending_ ? pending_phase_ : status_.phase; }
    bool canStart() const { return !pending_ && (status_.phase == Phase::Idle || status_.phase == Phase::Error); }
    bool canStop() const;
    bool canMark() const { return !pending_ && status_.phase == Phase::Recording; }
    bool justMarked() const;  // 刚标记成功，界面据此短暂提示
    const AppStatus &status() const { return status_; }
    int prerollSeconds() const { return preroll_seconds_; }
    const RecordProfiles &profiles() const { return profiles_; }
    QString message() const;  // 需要提醒用户的错误，没有时为空
    QUrl previewUrl() const;
    QString resolvePath(const QString &path) const;

signals:
    void changed();

private:
    void poll();
    void readStatus();
    void maintainIdle();
    void stopIdle();
    void checkStale();
    void runRecordScript(const QString &command, const QStringList &environment, int timeout_ms);
    ScriptCommand recordCommand(const QString &command, const QStringList &environment, int timeout_ms) const;
    QStringList recordEnvironment() const;
    ScriptCommand previewCommand(const QString &command) const;
    QString idlePreviewPort() const;

    ControllerConfig config_;
    RecordProfiles profiles_;
    AppStatus status_;
    QString settings_path_;
    int preroll_seconds_ = 0;
    QString control_error_;  // 脚本执行失败的原因，保留到下一次操作
    QString read_error_;
    int read_failures_ = 0;
    bool pending_ = false;  // 开始或停止脚本还没执行完，此时显示 pending_phase_
    Phase pending_phase_ = Phase::Idle;
    bool idle_preview_running_ = false;
    bool idle_starting_ = false;  // 正在启动空闲预览或待机
    QString idle_error_;
    QElapsedTimer idle_failed_;
    bool standby_started_ = false;  // 待机是由界面启动的，退出时要停掉
    QElapsedTimer standby_attempt_;
    QElapsedTimer stale_checked_;
    QElapsedTimer marked_;
    QTimer poll_timer_;
    ScriptRunner runner_;  // 放在最后，最先析构：它的回调会用到上面的成员
};

}  // namespace frontend

#endif
