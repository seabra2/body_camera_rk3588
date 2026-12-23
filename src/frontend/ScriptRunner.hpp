#ifndef RECORD_DEVICE_APP_FRONTEND_SCRIPT_RUNNER_HPP
#define RECORD_DEVICE_APP_FRONTEND_SCRIPT_RUNNER_HPP

#include <QObject>
#include <QProcess>
#include <QQueue>
#include <QStringList>
#include <QTimer>

#include <functional>

namespace frontend {

struct ScriptCommand {
    QString script;
    QStringList arguments;
    QStringList environment;  // 追加的环境变量，每项为 KEY=VALUE
    int timeout_ms = 20000;
    // 执行结束后在界面线程中调用；ok 为 false 时 message 说明原因
    std::function<void(bool ok, const QString &message)> done;

    QProcessEnvironment fullEnvironment() const;
};

// 在后台依次执行控制脚本。界面线程从不等待脚本，所以按钮和画面不会卡住；
// 按顺序执行可以保证空闲预览先放开摄像头，录像再打开它。
class ScriptRunner : public QObject {
public:
    explicit ScriptRunner(QObject *parent = nullptr);
    ~ScriptRunner() override;

    void enqueue(const ScriptCommand &command);
    bool busy() const { return running_ || !queue_.isEmpty(); }
    // 退出时使用：等正在执行和排队的脚本依次做完，总共最多等 timeout_ms；不再调用 done
    void drain(int timeout_ms);

private:
    void startNext();
    void finish(bool ok, const QString &message);

    QProcess process_;
    QTimer timeout_;
    QQueue<ScriptCommand> queue_;
    ScriptCommand current_;
    bool running_ = false;
};

}  // namespace frontend

#endif
