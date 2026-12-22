// Qt 界面入口：解析参数，创建主窗口。

#include "../frontend/MainWindow.hpp"

#include <QApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSocketNotifier>

#include <csignal>
#include <fcntl.h>
#include <unistd.h>

namespace {

int g_signal_pipe[2] = {-1, -1};

// 信号处理函数里只能做很少的事：写一个字节，让 Qt 的事件循环来关闭窗口
void onSignal(int)
{
    const char byte = 1;
    if (write(g_signal_pipe[1], &byte, 1) < 0) {
        // 管道已满说明已经通知过
    }
}

QString envOr(const char *name, const QString &fallback)
{
    const QString value = qEnvironmentVariable(name).trimmed();
    return value.isEmpty() ? fallback : value;
}

QSize windowSize(const QString &profile_path)
{
    QFile file(profile_path);
    const QJsonObject profile = file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
    const QSize size(profile.value("width").toInt(), profile.value("height").toInt());
    return size.isEmpty() ? QSize(1024, 600) : size;
}

}  // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);

    QCommandLineParser parser;
    parser.addHelpOption();
    parser.addOptions({{"mock", QStringLiteral("只展示示例状态，不执行录像脚本")},
                       {"fullscreen", QStringLiteral("全屏显示")},
                       {"windowed", QStringLiteral("窗口显示（默认）")},
                       {"profile", QStringLiteral("屏幕配置文件，决定窗口大小"), "path"},
                       {"status", QStringLiteral("录像状态文件"), "path"}});
    parser.process(app);

    frontend::ControllerConfig config;
    config.root = QDir(envOr("RECORD_APP_ROOT", QDir::currentPath())).absolutePath();
    const QDir root(config.root);
    config.mock = parser.isSet("mock") || envOr("RECORD_APP_MOCK_MODE", "0") == "1";
    // 真实模式的默认值与 record_app_control.sh 相同
    config.status_path = root.absoluteFilePath(
        parser.isSet("status") ? parser.value("status")
        : config.mock          ? QStringLiteral("tests/fixtures/record_app_status_recording.json")
                               : envOr("RECORD_APP_STATUS_PATH", "media/test_output/record_app_status.json"));
    const QString profile = parser.isSet("profile")
                                ? parser.value("profile")
                                : envOr("RECORD_APP_DISPLAY_PROFILE", "configs/display_profiles/opi5pro_7inch_dsi_1024x600.json");

    frontend::MainWindow window(config);
    window.resize(windowSize(root.absoluteFilePath(profile)));

    // Ctrl+C 或 kill 时也走正常退出，否则空闲预览进程会留在后台占着摄像头
    if (pipe2(g_signal_pipe, O_NONBLOCK | O_CLOEXEC) == 0) {
        auto *notifier = new QSocketNotifier(g_signal_pipe[0], QSocketNotifier::Read, &app);
        QObject::connect(notifier, &QSocketNotifier::activated, &window, [&window, notifier]() {
            notifier->setEnabled(false);
            window.close();
        });
        std::signal(SIGINT, onSignal);
        std::signal(SIGTERM, onSignal);
    }

    if (parser.isSet("fullscreen")) {
        window.showFullScreen();
    } else {
        window.show();
    }
    return app.exec();
}
