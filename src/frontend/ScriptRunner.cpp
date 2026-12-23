#include "ScriptRunner.hpp"

#include <QDeadlineTimer>
#include <QFileInfo>

namespace frontend {

QProcessEnvironment ScriptCommand::fullEnvironment() const
{
    QProcessEnvironment result = QProcessEnvironment::systemEnvironment();
    for (const QString &item : environment) {
        const int split = item.indexOf('=');
        result.insert(item.left(split), item.mid(split + 1));
    }
    return result;
}

ScriptRunner::ScriptRunner(QObject *parent) : QObject(parent)
{
    process_.setProcessChannelMode(QProcess::MergedChannels);
    timeout_.setSingleShot(true);
    connect(&process_, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this](int code, QProcess::ExitStatus status) {
                const QString output = QString::fromLocal8Bit(process_.readAll()).trimmed();
                finish(status == QProcess::NormalExit && code == 0, output);
            });
    connect(&process_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {  // 其他错误之后还会发出 finished
            finish(false, QStringLiteral("无法执行 %1：%2").arg(current_.script, process_.errorString()));
        }
    });
    connect(&timeout_, &QTimer::timeout, this, [this]() {
        const QString message = QStringLiteral("%1 %2 超过 %3 秒没有结束")
                                    .arg(QFileInfo(current_.script).fileName(), current_.arguments.join(' '))
                                    .arg(current_.timeout_ms / 1000);
        process_.blockSignals(true);
        process_.kill();
        process_.waitForFinished(1000);
        process_.blockSignals(false);
        finish(false, message);
    });
}

ScriptRunner::~ScriptRunner()
{
    queue_.clear();
    drain(0);
}

void ScriptRunner::enqueue(const ScriptCommand &command)
{
    queue_.enqueue(command);
    startNext();
}

void ScriptRunner::startNext()
{
    if (running_ || queue_.isEmpty()) {
        return;
    }
    running_ = true;
    current_ = queue_.dequeue();
    process_.setProcessEnvironment(current_.fullEnvironment());
    timeout_.start(current_.timeout_ms);
    process_.start(current_.script, current_.arguments, QIODevice::ReadOnly);
}

void ScriptRunner::finish(bool ok, const QString &message)
{
    if (!running_) {
        return;
    }
    timeout_.stop();
    running_ = false;
    const auto done = current_.done;
    if (done) {
        done(ok, message);
    }
    // 回到事件循环后再启动下一个，不能在 QProcess 自己的信号里重新启动它
    QMetaObject::invokeMethod(this, [this]() { startNext(); }, Qt::QueuedConnection);
}

void ScriptRunner::drain(int timeout_ms)
{
    const QDeadlineTimer deadline(timeout_ms);
    process_.blockSignals(true);
    startNext();
    while (running_) {
        if (!process_.waitForFinished(static_cast<int>(deadline.remainingTime()))) {
            process_.kill();
            process_.waitForFinished(1000);
            queue_.clear();
        }
        running_ = false;
        startNext();
    }
    timeout_.stop();
    process_.blockSignals(false);
}

}  // namespace frontend
