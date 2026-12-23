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
    bool mock = false;    // 只展示 tests/fixtures 里的状态，不执行脚本
    int poll_ms = 500;
    int preview_retry_ms = 5000;
    int stale_ms = 10000;  // 录像时状态文件超过这个时间没有更新，就让脚本检查进程是否还在
};

// 录像流程控制，和界面无关：读状态文件、执行控制脚本、空闲时维持预览。
//
// 摄像头只能被一个进程打开：空闲时由“仅预览”进程使用，开始录像前先停掉它，录像结束后再启动。
class RecorderController : public QObject {
    Q_OBJECT

public:
    explicit RecorderController(const ControllerConfig &config, QObject *parent = nullptr);

    void begin();
    void start();
    void stop();
    void mark();  // 把正在录的分段和前一段标记为重点，循环覆盖时不删除
    void refresh();
    bool selectProfile(int index);
    void idlePreviewLost();  // 空闲预览连不上，可能进程已经退出
    void shutdown();         // 退出界面：停止空闲预览，不影响录像

    Phase phase() const { return pending_ ? pending_phase_ : status_.phase; }
    bool canStart() const { return !pending_ && (status_.phase == Phase::Idle || status_.phase == Phase::Error); }
    bool canStop() const;
    bool canMark() const { return !pending_ && status_.phase == Phase::Recording; }
    bool justMarked() const;  // 刚标记成功，界面据此短暂提示
    const AppStatus &status() const { return status_; }
    const RecordProfiles &profiles() const { return profiles_; }
    QString message() const;  // 需要提醒用户的错误，没有时为空
    QUrl previewUrl() const;
    QString resolvePath(const QString &path) const;

signals:
    void changed();

private:
    void poll();
    void readStatus();
    void maintainIdlePreview();
    void checkStale();
    void runRecordScript(const QString &command, const QStringList &environment, int timeout_ms);
    ScriptCommand previewCommand(const QString &command) const;
    QString idlePreviewPort() const;

    ControllerConfig config_;
    RecordProfiles profiles_;
    AppStatus status_;
    QString control_error_;  // 脚本执行失败的原因，保留到下一次操作
    QString read_error_;
    int read_failures_ = 0;
    bool pending_ = false;  // 开始或停止脚本还没执行完，此时显示 pending_phase_
    Phase pending_phase_ = Phase::Idle;
    bool idle_preview_running_ = false;
    bool idle_preview_starting_ = false;
    QString idle_preview_error_;
    QElapsedTimer idle_preview_failed_;
    QElapsedTimer stale_checked_;
    QElapsedTimer marked_;
    QTimer poll_timer_;
    ScriptRunner runner_;  // 放在最后，最先析构：它的回调会用到上面的成员
};

}  // namespace frontend

#endif
