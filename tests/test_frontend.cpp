// Qt 界面的测试：状态解析、录像配置、AI 摘要、脚本执行、预览接收，以及用假脚本走完整的录像流程。
// 使用 QT_QPA_PLATFORM=offscreen 运行，不需要显示器和摄像头。

#include "../src/frontend/MainWindow.hpp"

#include <QApplication>
#include <QBuffer>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>

#include <cstdio>
#include <functional>
#include <memory>

namespace {

using namespace frontend;

int g_checks = 0;
int g_failures = 0;

#define CHECK(condition)                                                     \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(condition)) {                                                  \
            ++g_failures;                                                    \
            std::printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition); \
        }                                                                    \
    } while (0)

bool waitFor(const std::function<bool()> &done, int timeout_ms = 5000)
{
    QElapsedTimer timer;
    timer.start();
    while (!done() && timer.elapsed() < timeout_ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents, 10);
        QThread::msleep(1);
    }
    return done();
}

void runFor(int ms)
{
    waitFor([]() { return false; }, ms);
}

void write(const QString &path, const QByteArray &data, bool executable = false)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    CHECK(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(data) == data.size());
    file.close();
    if (executable) {
        file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    }
}

QString readText(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
}

AppStatus parse(const QByteArray &json)
{
    AppStatus status;
    QString error;
    CHECK(AppStatus::parse(json, &status, &error));
    return status;
}

// ---------- 数据解析 ----------

void testStatus()
{
    const struct {
        const char *json;
        Phase phase;
    } cases[] = {
        {R"({"state":"stopped","startup_state":"stopped"})", Phase::Idle},
        {R"({"state":"idle"})", Phase::Idle},
        {R"({"state":"standby","startup_state":"capturing"})", Phase::Idle},
        {R"({"state":"starting","startup_state":"starting"})", Phase::Starting},
        {R"({"state":"starting","startup_state":"encoder_ready"})", Phase::Starting},
        {R"({"state":"running","startup_state":"capturing","recording_active":true})", Phase::Recording},
        {R"({"state":"running","startup_state":"stopping","recording_active":true})", Phase::Stopping},
        {R"({"state":"stopping","startup_state":"capturing","recording_active":true})", Phase::Stopping},
        // 停止后残留的标记不能让界面继续显示录像中
        {R"({"state":"stopped","startup_state":"capturing","recording_active":true})", Phase::Idle},
        {R"({"state":"error","startup_state":"failed","recording_active":true})", Phase::Error},
        {R"({"state":"something"})", Phase::Error},
        {R"({})", Phase::Error},
    };
    for (const auto &item : cases) {
        const AppStatus status = parse(item.json);
        CHECK(status.phase == item.phase);
        CHECK((status.phase == Phase::Error) == !status.error_message.isEmpty());
    }

    const AppStatus status = parse(R"({"state":"running","disk_free_bytes":64424509440,"actual_capture_fps":29.97,"preview_url":null})");
    CHECK(status.disk_free_bytes == 64424509440LL);
    CHECK(qAbs(status.capture_fps - 29.97) < 0.001);
    CHECK(status.preview_url.isEmpty());
    CHECK(status.last_hit_id.isEmpty() && status.last_hit_plate.isEmpty());

    const AppStatus hit = parse(R"({"state":"running","last_hit_id":"a-1","last_hit_plate":"京A12345","last_hit_reason":"模拟：套牌",
        "last_hit_time":"2026-12-23T10:23:45+0800"})");
    CHECK(hit.last_hit_id == "a-1" && hit.last_hit_plate == "京A12345" && hit.last_hit_reason == "模拟：套牌");
    CHECK(hit.last_hit_time == "2026-12-23T10:23:45+0800");

    AppStatus kept = status;
    QString error;
    for (const char *bad : {"", "{\"state\":", "[1]", "null"}) {
        error.clear();
        CHECK(!AppStatus::parse(bad, &kept, &error));
        CHECK(kept.phase == Phase::Recording && !error.isEmpty());
    }
}

void testProfiles()
{
    QTemporaryDir dir;
    const QString list = dir.filePath("profiles.json");
    const QString selected = dir.filePath("runtime/selected.json");

    RecordProfiles profiles;
    profiles.load(list, selected);  // 文件不存在
    CHECK(profiles.all().size() == 2 && profiles.selected().id == "1080p30");

    write(list, R"({"default_profile":"b","profiles":[
        {"id":"a","name":"甲","video_width":1280,"video_height":720,"video_fps":30,"gop":60},
        {"id":"x","video_width":10,"video_height":10,"video_fps":30,"enabled":false},
        {"id":"y","video_width":0,"video_height":10,"video_fps":30},
        {"id":"b","video_width":1920,"video_height":1080,"video_fps":30,"pixfmt":"NV12","video_bitrate_kbps":8000,"notes":"保留"}]})");
    profiles.load(list, selected);
    CHECK(profiles.all().size() == 2);
    CHECK(profiles.selected().id == "b" && profiles.selected().name == "b");
    CHECK(profiles.selected().videoText() == "1920x1080@30");
    CHECK(profiles.selected().environment().contains("RECORD_APP_VIDEO_BITRATE_KBPS=8000"));
    CHECK(profiles.selected().environment().filter("RECORD_APP_VIDEO_GOP").isEmpty());

    CHECK(!profiles.select(-1) && !profiles.select(2));
    CHECK(profiles.select(0));
    CHECK(readText(selected).contains("\"a\""));
    RecordProfiles again;
    again.load(list, selected);
    CHECK(again.selected().id == "a" && again.selected().environment().contains("RECORD_APP_VIDEO_GOP=60"));

    write(selected, R"({"id":"deleted"})");  // 选中的配置后来被删掉
    again.load(list, selected);
    CHECK(again.selected().id == "b");

    write(dir.filePath("file"), "x");  // 目录建不出来，保存失败
    again.load(list, dir.filePath("file/selected.json"));
    CHECK(!again.select(0) && again.selected().id == "b");
}

// 假的 /dev/v4l/by-id 和 /sys/class/video4linux
void addUsbCamera(const QTemporaryDir &dir, const QString &link, const QString &node, const QByteArray &name)
{
    write(dir.filePath("dev/" + node), "");
    if (!name.isEmpty()) {
        write(dir.filePath("sys/" + node + "/name"), name);
    }
    QDir().mkpath(dir.filePath("by-id"));
    QFile::remove(dir.filePath("by-id/" + link));
    CHECK(QFile::link(dir.filePath("dev/" + node), dir.filePath("by-id/" + link)));
}

void testUsbCameras()
{
    QTemporaryDir dir;
    const QString links = dir.filePath("by-id");
    const QString names = dir.filePath("sys");
    const QString selected = dir.filePath("selected.json");
    CHECK(findUsbCameras(links, names).isEmpty());  // 没有插过 USB 摄像头时目录不存在

    addUsbCamera(dir, "usb-Vendor_CamA_01-video-index0", "video21", "Camera A\n");
    addUsbCamera(dir, "usb-Vendor_CamA_01-video-index1", "video22", "Camera A\n");  // 元数据节点，不能采集
    addUsbCamera(dir, "usb-Vendor_CamB_02-video-index0", "video23", "");
    const QVector<RecordProfile> cameras = findUsbCameras(links, names);
    CHECK(cameras.size() == 2 && cameras.value(0).name.endsWith("Camera A") && cameras.value(1).name.endsWith("Vendor_CamB_02"));
    const QStringList env = cameras.value(0).environment();
    CHECK(cameras.value(0).mode() == "usb" && cameras.value(0).videoText() == "1280x720@30");
    CHECK(env.contains("RECORD_APP_CAPTURE_DEVICE=" + links + "/usb-Vendor_CamA_01-video-index0"));
    CHECK(env.contains("RECORD_APP_VIDEO_PIXFMT=MJPEG") && env.contains("RECORD_APP_VIDEO_BITRATE_KBPS=4000"));

    RecordProfiles profiles;
    profiles.load(dir.filePath("none.json"), selected);
    CHECK(profiles.selected().mode() == "base" && profiles.selected().environment().filter("CAPTURE_DEVICE").isEmpty());
    profiles.setUsbCameras(cameras);
    CHECK(profiles.all().size() == 4 && profiles.selected().id == "1080p30");
    CHECK(profiles.select(3));

    // 重新启动界面后仍然是同一个摄像头；拔掉后保留在列表中，插回来不重复
    RecordProfiles again;
    again.load(dir.filePath("none.json"), selected);
    CHECK(again.all().size() == 3 && again.selected().device().contains("CamB"));
    again.setUsbCameras({cameras.value(0)});
    CHECK(again.all().size() == 4 && again.selected().device().contains("CamB"));
    again.setUsbCameras(cameras);
    CHECK(again.all().size() == 4 && again.selected().device().contains("CamB"));
    CHECK(again.select(0));
    again.setUsbCameras({});
    CHECK(again.all().size() == 2 && again.selected().id == "1080p30");
}

void testAiSummary()
{
    QTemporaryDir dir;
    const QString path = dir.filePath("ai.jsonl");
    AiSummary summary;
    summary.update(path);
    CHECK(summary.text().contains("暂无结果"));

    write(path, "{\"detections\":[]}\n");
    summary.update(path);
    CHECK(summary.text() == "暂无目标");

    // 最后一行还没写完，不能算进去；坏行跳过
    const QByteArray car = R"({"detections":[{"label":"car","score":0.5}]})";
    const QByteArray person = R"({"detections":[{"label":"person","score":0.876}]})";
    write(path, "bad\n" + car + "\n" + person.left(30));
    summary.update(path);
    CHECK(summary.text() == "检测到目标，最近 car 0.50");
    write(path, "bad\n" + car + "\n" + person + "\n");
    summary.update(path);
    CHECK(summary.text() == "检测到人员，最近 person 0.88");

    // 只看末尾：很早以前的人员不影响当前结果
    write(path, person + "\n" + (car + "\n").repeated(20000));
    summary.update(path);
    CHECK(summary.text() == "检测到目标，最近 car 0.50");
}

QByteArray jpeg(int width, int height)
{
    QImage image(width, height, QImage::Format_RGB32);
    image.fill(Qt::darkGreen);
    QByteArray data;
    QBuffer buffer(&data);
    buffer.open(QIODevice::WriteOnly);
    CHECK(image.save(&buffer, "JPEG"));
    return data;
}

// 与 MjpegServer 发送的格式相同
QByteArray part(const QByteArray &body)
{
    return "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body + "\r\n";
}

void testParser()
{
    const QByteArray stream = part("first") + part("se\r\n\r\ncond");
    for (int split = 0; split <= stream.size(); ++split) {
        MjpegParser parser;
        CHECK(parser.feed(stream.left(split)) && parser.feed(stream.mid(split)));
        CHECK(parser.takeLatest() == "se\r\n\r\ncond" && parser.takeLatest().isEmpty());
    }
    MjpegParser bytes;
    QList<QByteArray> frames;
    for (const char c : stream) {
        CHECK(bytes.feed(QByteArray(1, c)));
        const QByteArray frame = bytes.takeLatest();
        if (!frame.isEmpty()) {
            frames << frame;
        }
    }
    CHECK(frames.size() == 2 && frames.first() == "first");

    for (const QByteArray &bad : {QByteArray("--frame\r\nContent-Type: image/jpeg\r\n\r\n"), QByteArray("Content-Length: -5\r\n\r\n"),
                                  QByteArray("Content-Length: 99999999999\r\n\r\n"), QByteArray("Content-Length: 20000000\r\n\r\n"),
                                  QByteArray(5000, 'x')}) {
        MjpegParser parser;
        CHECK(!parser.feed(bad));
    }
}

// ---------- 预览接收 ----------

class FakeStream {
public:
    explicit FakeStream(quint16 port = 0)
    {
        CHECK(server_.listen(QHostAddress::LocalHost, port));
        QObject::connect(&server_, &QTcpServer::newConnection, [this]() {
            socket_ = server_.nextPendingConnection();
            ++connections;
            socket_->write("HTTP/1.0 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=frame\r\n\r\n");
            if (send_frame) {
                socket_->write(part(jpeg(64, 36)));
            }
        });
    }
    void send(const QByteArray &data) { socket_->write(data); }
    void drop() { socket_->disconnectFromHost(); }
    quint16 port() const { return server_.serverPort(); }
    QUrl url() const { return QUrl(QStringLiteral("http://127.0.0.1:%1/stream.mjpg").arg(port())); }

    int connections = 0;
    bool send_frame = true;

private:
    QTcpServer server_;
    QTcpSocket *socket_ = nullptr;
};

void testMjpegClient()
{
    FakeStream server;
    MjpegClient client;
    int frames = 0;
    int stops = 0;
    int failures = 0;
    QSize size;
    QObject::connect(&client, &MjpegClient::frameReady, [&](const QImage &image) { ++frames; size = image.size(); });
    QObject::connect(&client, &MjpegClient::stopped, [&]() { ++stops; });
    QObject::connect(&client, &MjpegClient::connectFailed, [&](int count) { failures = count; });

    client.setUrl(server.url());
    CHECK(waitFor([&]() { return frames == 1; }));
    CHECK(size == QSize(64, 36) && client.playing());
    client.setUrl(server.url());  // 同一个地址不重新连接
    server.send(part("not a jpeg"));
    server.send(part(jpeg(32, 18)));
    CHECK(waitFor([&]() { return size == QSize(32, 18); }));
    CHECK(server.connections == 1 && stops == 0);

    server.drop();
    CHECK(waitFor([&]() { return stops == 1; }));
    CHECK(!client.playing() && failures == 1);
    CHECK(waitFor([&]() { return server.connections == 2 && client.playing(); }));

    server.send("garbage without header" + QByteArray(5000, 'x'));  // 格式错误也重新连接
    CHECK(waitFor([&]() { return server.connections == 3 && client.playing(); }));

    server.send_frame = false;  // 连得上但一直没有画面
    server.drop();
    CHECK(waitFor([&]() { return server.connections == 4; }));
    CHECK(waitFor([&]() { return server.connections == 5; }, 8000));
    CHECK(failures == 2);

    const int before = server.connections;
    client.setUrl(QUrl());
    runFor(1500);
    CHECK(server.connections == before && !client.playing());
}

// ---------- 脚本执行 ----------

void testScriptRunner()
{
    QTemporaryDir dir;
    const QString script = dir.filePath("s.sh");
    write(script, "#!/bin/bash\necho \"$1 begin $EXTRA\" >> \"$0.log\"\ncase $1 in slow) sleep 0.3;; hang) exec sleep 30;; bad) echo reason; exit 3;; esac\necho \"$1 end\" >> \"$0.log\"\n", true);

    ScriptRunner runner;
    QStringList results;
    const auto add = [&](const QString &path, const QString &argument, int timeout_ms = 5000) {
        ScriptCommand command;
        command.script = path;
        command.arguments = QStringList{argument};
        command.environment = QStringList{"EXTRA=a=b"};
        command.timeout_ms = timeout_ms;
        command.done = [&results, argument](bool ok, const QString &message) { results << argument + (ok ? ":ok:" : ":fail:") + message; };
        runner.enqueue(command);
    };
    QElapsedTimer timer;
    timer.start();
    add(script, "slow");
    add(script, "bad");
    add(dir.filePath("missing.sh"), "none");
    add(script, "hang", 300);
    add(script, "last");
    CHECK(timer.elapsed() < 200);  // 加入队列不等待
    CHECK(waitFor([&]() { return results.size() == 5; }));
    CHECK(results.value(0) == "slow:ok:" && results.value(1) == "bad:fail:reason");
    CHECK(results.value(2).startsWith("none:fail:") && results.value(3).startsWith("hang:fail:") && results.value(4) == "last:ok:");
    CHECK(readText(script + ".log") == "slow begin a=b\nslow end\nbad begin a=b\nhang begin a=b\nlast begin a=b\nlast end\n");
    CHECK(waitFor([&]() { return !runner.busy(); }));

    // 退出：排队的也做完，但不再回调
    add(script, "slow");
    add(script, "tail");
    runner.drain(5000);
    CHECK(readText(script + ".log").endsWith("slow begin a=b\nslow end\ntail begin a=b\ntail end\n"));
    CHECK(results.size() == 5 && !runner.busy());
    add(script, "hang");
    timer.start();
    runner.drain(200);
    CHECK(timer.elapsed() < 1500 && !runner.busy());
}

// ---------- 整个流程 ----------

// 一个假的项目目录：脚本把每次调用记到 calls，并像真实脚本一样改写状态文件
class FakeProject {
public:
    FakeProject()
    {
        const QByteArray log = "#!/bin/bash\nR=\"$RECORD_APP_ROOT\"\n";
        write(path("scripts/record_app_control.sh"),
              log + "echo \"record $1\" >> \"$R/calls\"\necho \"$*\" > \"$R/$1_args\"\nenv | grep ^RECORD_APP_ | sort > \"$R/$1_env\"\n"
                    "sleep 0.4\n[ -f \"$R/fail_$1\" ] && { echo \"原因 $1\"; exit 1; }\n"
                    "[ -f \"$R/after_$1\" ] && cp \"$R/after_$1\" \"$RECORD_APP_STATUS_PATH\"\necho \"record $1 done\" >> \"$R/calls\"\n",
              true);
        write(path("scripts/preview_only_control.sh"),
              log + "echo \"preview $1\" >> \"$R/calls\"\n[ -f \"$R/fail_preview\" ] && { echo 没有摄像头; exit 1; }\nsleep 0.1\necho \"preview $1 done\" >> \"$R/calls\"\n", true);
        after("start", R"({"state":"running","startup_state":"capturing","recording_active":true,"recording_elapsed_ms":3661000,
            "preview_url":"http://0.0.0.0:18080/stream.mjpg","rtsp_status":"reconnecting","ai_status":"disabled","audio_status":"ok",
            "record_profile":"720p30","actual_capture_width":1280,"actual_capture_height":720,"actual_capture_fps":29.97})");
        after("stop", R"({"state":"stopped","startup_state":"stopped","last_record_result":"stopped","segment_count":3,"last_record_path":"/x/a.mp4","last_record_size_bytes":1048576})");
        after("standby", R"({"state":"standby","startup_state":"capturing","last_record_result":"none","audio_status":"ok",
            "preview_url":"http://127.0.0.1:18080/stream.mjpg","record_profile":"1080p30"})");
        config.root = dir_.path();
        config.status_path = path("status.json");
        config.usb_links_dir = path("by-id");
        config.video_names_dir = path("sys");
        config.poll_ms = 50;
        config.preview_retry_ms = 300;
        config.stale_ms = 60000;
    }

    QString path(const QString &name) const { return dir_.filePath(name); }
    void after(const QString &command, const QByteArray &json) const { write(path("after_" + command), json); }
    QStringList calls() const {
        QStringList lines = readText(path("calls")).split('\n');
        lines.removeAll(QString());
        return lines;
    }
    const QTemporaryDir &dir() const { return dir_; }
    void clearCalls() const { QFile::remove(path("calls")); }

    ControllerConfig config;

private:
    QTemporaryDir dir_;
};

void testRecordFlow()
{
    FakeProject project;
    RecorderController controller(project.config);
    int changes = 0;
    QObject::connect(&controller, &RecorderController::changed, [&]() { ++changes; });
    controller.begin();
    CHECK(controller.phase() == Phase::Idle && controller.canStart() && !controller.canStop());
    CHECK(waitFor([&]() { return !controller.previewUrl().isEmpty(); }));
    CHECK(controller.previewUrl() == QUrl("http://127.0.0.1:8081/stream.mjpg"));
    CHECK(controller.applySettings(1, 0));
    CHECK(waitFor([&]() { return project.calls().size() == 6; }));
    CHECK(project.calls().mid(2) == QStringList({"preview stop", "preview stop done", "preview start", "preview start done"}));

    project.clearCalls();
    QElapsedTimer timer;
    timer.start();
    controller.start();
    controller.start();  // 连续点两次只执行一次
    CHECK(timer.elapsed() < 200);
    CHECK(controller.phase() == Phase::Starting && !controller.canStart() && !controller.canStop());
    CHECK(controller.previewUrl().isEmpty());
    CHECK(!controller.applySettings(0, 0));
    changes = 0;
    CHECK(waitFor([&]() { return controller.phase() == Phase::Recording; }));
    CHECK(changes >= 4);  // 脚本执行期间界面仍在刷新
    CHECK(project.calls() == QStringList({"preview stop", "preview stop done", "record start", "record start done"}));
    const QStringList env = readText(project.path("start_env")).split('\n');
    CHECK(env.contains("RECORD_APP_RECORD_MODE=manual") && env.contains("RECORD_APP_RECORD_PROFILE=720p30"));
    CHECK(env.contains("RECORD_APP_VIDEO_WIDTH=1280") && env.contains("RECORD_APP_PREVIEW_PORT=8080"));
    CHECK(env.contains("RECORD_APP_PREVIEW_BIND=127.0.0.1"));
    CHECK(env.contains("RECORD_APP_STATUS_PATH=" + project.config.status_path));
    CHECK(env.filter("RECORD_APP_LIVE_MUX_OUTPUT=" + project.path("media/test_output/record_app_gui_manual_")).size() == 1);
    CHECK(controller.previewUrl() == QUrl("http://127.0.0.1:18080/stream.mjpg"));  // 状态文件里是 0.0.0.0

    // 标记重点不改变录像状态；失败时说明原因，录像照常
    project.clearCalls();
    CHECK(controller.canMark() && !controller.justMarked());
    controller.mark();
    CHECK(controller.phase() == Phase::Recording && controller.canStop() && !controller.previewUrl().isEmpty());
    CHECK(waitFor([&]() { return controller.justMarked(); }));
    CHECK(project.calls() == QStringList({"record mark", "record mark done"}) && controller.message().isEmpty());
    CHECK(waitFor([&]() { return !controller.justMarked(); }));
    write(project.path("fail_mark"), "");
    controller.mark();
    CHECK(waitFor([&]() { return controller.message().contains("标记重点失败：原因 mark"); }));
    CHECK(!controller.justMarked() && controller.canStop());
    CHECK(controller.canStop());
    runFor(300);
    CHECK(project.calls().filter("preview").isEmpty());  // 录像期间不能启动空闲预览

    controller.refresh();
    CHECK(controller.phase() == Phase::Recording && !controller.previewUrl().isEmpty());  // 刷新不影响预览
    controller.stop();
    CHECK(controller.phase() == Phase::Stopping && !controller.canStop());
    CHECK(waitFor([&]() { return project.calls().contains("record status done"); }));
    runFor(150);
    CHECK(controller.phase() == Phase::Stopping);  // 刷新状态先结束，不影响“正在保存”
    CHECK(waitFor([&]() { return controller.phase() == Phase::Idle; }));
    CHECK(controller.status().last_path == "/x/a.mp4");
    CHECK(waitFor([&]() { return !controller.previewUrl().isEmpty(); }));
    CHECK(project.calls().contains("record stop done") && project.calls().value(project.calls().size() - 1) == "preview start done");

    // 空闲预览断开后自动重新启动
    project.clearCalls();
    controller.idlePreviewLost();
    CHECK(controller.previewUrl().isEmpty());
    CHECK(waitFor([&]() { return !controller.previewUrl().isEmpty(); }));
    controller.shutdown();
    CHECK(waitFor([&]() { return project.calls().value(project.calls().size() - 1) == "preview stop done"; }));
}

// 启用预录：空闲时待机，录像从待机开始，录完再回到待机
void testStandby()
{
    FakeProject project;
    const QUrl url("http://127.0.0.1:18080/stream.mjpg");
    write(project.path("runtime/frontend_settings.json"), R"({"preroll_seconds":99})");
    CHECK(RecorderController(project.config).prerollSeconds() == 30);
    QFile::remove(project.path("runtime/frontend_settings.json"));
    {
        RecorderController controller(project.config);
        controller.begin();
        CHECK(controller.prerollSeconds() == 0);
        CHECK(waitFor([&]() { return !controller.previewUrl().isEmpty(); }));
        project.clearCalls();
        CHECK(controller.applySettings(0, 10) && controller.previewUrl().isEmpty());
        CHECK(waitFor([&]() { return controller.status().standby; }));
        CHECK(project.calls() == QStringList({"preview stop", "preview stop done", "preview stop", "preview stop done", "record standby", "record standby done"}));
        CHECK(controller.phase() == Phase::Idle && controller.canStart() && !controller.canStop() && !controller.canMark());
        CHECK(controller.previewUrl() == url && controller.message().isEmpty());
        const QStringList env = readText(project.path("standby_env")).split('\n');
        CHECK(env.contains("RECORD_APP_PREROLL_SEC=10") && env.contains("RECORD_APP_RECORD_MODE=manual"));
        CHECK(env.contains("RECORD_APP_PREVIEW_ENABLE=1") && env.contains("RECORD_APP_VIDEO_WIDTH=1920"));
        CHECK(env.filter("RECORD_APP_LIVE_MUX_OUTPUT").isEmpty());
        runFor(300);
        CHECK(project.calls().size() == 6);  // 待机期间不重复启动，也不启动空闲预览
        controller.shutdown();
        CHECK(waitFor([&]() { return project.calls().contains("record stop done"); }));
    }
    QFile::remove(project.config.status_path);
    project.clearCalls();

    RecorderController controller(project.config);  // 设置保存下来，下次启动直接待机
    CHECK(controller.prerollSeconds() == 10);
    controller.begin();
    CHECK(waitFor([&]() { return controller.status().standby; }));
    bool preview_lost = false;
    QObject::connect(&controller, &RecorderController::changed, [&]() { preview_lost = preview_lost || controller.previewUrl() != url; });
    controller.start();
    CHECK(controller.phase() == Phase::Starting);
    CHECK(waitFor([&]() { return controller.phase() == Phase::Recording; }));
    CHECK(!preview_lost);  // 从待机开始录像时预览不中断
    project.clearCalls();
    controller.stop();
    CHECK(waitFor([&]() { return controller.status().standby; }));
    CHECK(project.calls().contains("record standby done") && !project.calls().contains("preview start"));
    CHECK(controller.status().last_path == "/x/a.mp4" && controller.status().segment_count == 3);  // 待机时仍显示上一次的结果

    // 关闭预录：停掉待机，回到空闲预览
    project.clearCalls();
    CHECK(controller.applySettings(0, 0));
    CHECK(waitFor([&]() { return project.calls().contains("preview start done"); }));
    CHECK(project.calls().contains("record stop done") && !controller.status().standby);

    // 待机启动失败：说明原因，按间隔重试，仍然可以直接录像
    write(project.path("fail_standby"), "");
    CHECK(controller.applySettings(0, 5));
    CHECK(waitFor([&]() { return controller.message().contains("待机预录启动失败：原因 standby"); }));
    CHECK(controller.canStart());
    project.clearCalls();
    runFor(1500);
    CHECK(project.calls().count("record standby") >= 1 && project.calls().count("record standby") <= 3);
    controller.start();
    CHECK(waitFor([&]() { return controller.phase() == Phase::Recording; }));
}

// 预览正在启动时改配置：旧的停掉之后，要用新配置重新启动
void testSettingsWhilePreviewStarts()
{
    FakeProject project;
    RecorderController controller(project.config);
    controller.begin();
    CHECK(waitFor([&]() { return project.calls().contains("preview start"); }));
    CHECK(controller.applySettings(1, 0));
    CHECK(waitFor([&]() { return project.calls().count("preview start done") == 2; }));
    CHECK(waitFor([&]() { return !controller.previewUrl().isEmpty(); }));
}

// 选择 USB 摄像头后，待机、录像和刷新状态都使用它
void testUsbFlow()
{
    FakeProject project;
    const QString link = "usb-Vendor_CamA_01-video-index0";
    const QString device = "RECORD_APP_CAPTURE_DEVICE=" + project.path("by-id/" + link);
    addUsbCamera(project.dir(), link, "video21", "Camera A");
    RecorderController controller(project.config);
    controller.begin();
    controller.findCameras();
    CHECK(controller.profiles().all().size() == 3 && controller.applySettings(2, 5));
    CHECK(waitFor([&]() { return controller.status().standby; }));
    CHECK(readText(project.path("standby_args")) == "standby usb\n" && readText(project.path("standby_env")).contains(device + "\n"));
    CHECK(readText(project.path("runtime/selected_record_profile.json")).contains(link));  // 空闲预览脚本读取它
    controller.start();
    CHECK(waitFor([&]() { return controller.phase() == Phase::Recording; }));
    CHECK(readText(project.path("start_args")) == "start usb\n" && readText(project.path("start_env")).contains(device + "\n"));
    controller.refresh();
    CHECK(waitFor([&]() { return project.calls().contains("record status done"); }));
    CHECK(readText(project.path("status_env")).contains(device + "\n"));
}

// 按键程序启动的待机：显示它的预览，不抢摄像头，退出时也不停掉它
void testForeignStandby()
{
    FakeProject project;
    write(project.config.status_path, R"({"state":"standby","startup_state":"capturing","preview_url":null})");
    RecorderController controller(project.config);
    controller.begin();
    runFor(300);
    CHECK(project.calls().isEmpty() && controller.previewUrl().isEmpty() && controller.canStart());
    controller.shutdown();
    runFor(300);
    CHECK(project.calls().isEmpty());
}

// 待机正在启动时退出：要等它启动完再停，否则会一直占着摄像头
void testShutdownWhileStandbyStarts()
{
    FakeProject project;
    write(project.path("runtime/frontend_settings.json"), R"({"preroll_seconds":5})");
    RecorderController controller(project.config);
    controller.begin();
    CHECK(waitFor([&]() { return project.calls().contains("record standby"); }));
    controller.shutdown();
    CHECK(waitFor([&]() { return project.calls().contains("record stop done"); }));
    CHECK(project.calls().contains("record standby done"));
}

void testFailures()
{
    FakeProject project;
    write(project.path("fail_preview"), "");
    write(project.path("fail_start"), "");
    RecorderController controller(project.config);
    controller.begin();
    CHECK(waitFor([&]() { return controller.message().contains("没有摄像头"); }));
    CHECK(controller.canStart() && controller.previewUrl().isEmpty());
    runFor(500);
    CHECK(project.calls().size() >= 2 && project.calls().size() <= 4);  // 按间隔重试，不是每次轮询都试

    controller.start();
    CHECK(waitFor([&]() { return controller.message().contains("开始录像失败：原因 start"); }));
    CHECK(controller.canStart());

    // 状态文件短暂读不到时保持原状态，持续读不到才报告；此时不能开始，但可以停止
    QFile::remove(project.path("fail_start"));
    controller.start();
    CHECK(waitFor([&]() { return controller.phase() == Phase::Recording; }));
    write(project.config.status_path, "{\"state\":");
    runFor(100);
    CHECK(controller.phase() == Phase::Recording);
    CHECK(waitFor([&]() { return controller.phase() == Phase::Unreadable; }));
    CHECK(!controller.canStart() && controller.canStop() && controller.message().contains("读不到录像状态"));
    QFile::remove(project.config.status_path);
    runFor(200);
    CHECK(controller.phase() == Phase::Unreadable);
    controller.stop();
    CHECK(waitFor([&]() { return controller.phase() == Phase::Idle; }));

    // 停止失败时录像还在，要能再次停止
    controller.start();
    CHECK(waitFor([&]() { return controller.phase() == Phase::Recording; }));
    write(project.path("fail_stop"), "");
    controller.stop();
    CHECK(waitFor([&]() { return controller.message().contains("停止录像失败"); }));
    CHECK(controller.phase() == Phase::Recording && controller.canStop());
}

// 录像程序异常退出后状态文件停在“录像中”，由脚本检查并改正
void testStaleStatus()
{
    FakeProject project;
    project.config.stale_ms = 400;
    write(project.config.status_path, R"({"state":"running","recording_active":true})");
    project.after("status", R"({"state":"stopped","last_record_result":"failed","last_record_message":"录像结束但未发现输出文件"})");
    RecorderController controller(project.config);
    controller.begin();
    CHECK(controller.phase() == Phase::Recording);
    runFor(200);
    CHECK(project.calls().isEmpty());
    CHECK(waitFor([&]() { return controller.phase() == Phase::Idle; }));
    CHECK(controller.message() == "录像结束但未发现输出文件");
    CHECK(project.calls().count("record status") == 1);
}

// 用户点了停止马上退出：停止必须执行完
void testShutdownWhileStopping()
{
    FakeProject project;
    write(project.config.status_path, R"({"state":"running","recording_active":true})");
    {
        RecorderController controller(project.config);
        controller.begin();
        controller.refresh();
        controller.stop();
        controller.shutdown();
    }
    CHECK(project.calls() == QStringList({"record status", "record status done", "record stop", "record stop done"}));
}

// ---------- 界面 ----------

QString textOf(const MainWindow &window, const char *name)
{
    const auto *label = window.findChild<QLabel *>(name);
    return label ? label->text() : QStringLiteral("<没有这个控件>");
}

void click(const MainWindow &window, const char *name)
{
    auto *button = window.findChild<QPushButton *>(name);
    CHECK(button && button->isEnabled());
    if (button) {
        button->click();
    }
}

bool enabled(const MainWindow &window, const char *name)
{
    return window.findChild<QPushButton *>(name)->isEnabled();
}

void testWindow()
{
    FakeStream recording_stream(18080);
    FakeProject project;
    MainWindow window(project.config);
    window.resize(1024, 600);
    window.show();
    CHECK(window.size() == QSize(1024, 600));  // 内容没有把窗口撑大
    CHECK(textOf(window, "state") == "空闲" && textOf(window, "profile") == "1080p30");
    CHECK(textOf(window, "stream") == "未推流" && textOf(window, "duration") == "--:--:--");
    CHECK(enabled(window, "start") && !enabled(window, "stop") && !enabled(window, "mark"));

    click(window, "openProfiles");
    auto *list = window.findChild<QListWidget *>();
    CHECK(list->count() == 2);
    list->setCurrentRow(1);
    click(window, "cancelProfile");
    const QString link = "usb-Vendor_CamA_01-video-index0";
    addUsbCamera(project.dir(), link, "video21", "Camera A");  // 插上后重新打开配置页就能看到
    click(window, "openProfiles");
    CHECK(list->count() == 3 && list->item(2)->text().contains("Camera A\n") && list->currentRow() == 0);
    list->setCurrentRow(2);
    click(window, "applyProfile");
    CHECK(textOf(window, "profile") == "usb720p30");
    QFile::remove(project.path("by-id/" + link));
    click(window, "openProfiles");
    CHECK(list->count() == 3 && list->item(2)->text().contains("（未连接）") && list->currentRow() == 2);
    list->setCurrentRow(0);
    click(window, "applyProfile");
    CHECK(textOf(window, "profile") == "1080p30");
    click(window, "openProfiles");
    window.findChild<QListWidget *>()->setCurrentRow(1);
    click(window, "applyProfile");
    CHECK(textOf(window, "profile") == "720p30" && textOf(window, "video") == "1280x720@30");
    CHECK(!QFile::exists(project.path("runtime/frontend_settings.json")));
    click(window, "openProfiles");
    CHECK(window.findChild<QPushButton *>("preroll0")->isChecked());
    click(window, "preroll10");
    click(window, "applyProfile");
    CHECK(waitFor([&]() { return textOf(window, "state") == "待机预录中"; }));
    CHECK(waitFor([&]() { return textOf(window, "live") == "● 实时"; }) && enabled(window, "start"));
    click(window, "openProfiles");
    CHECK(window.findChild<QPushButton *>("preroll10")->isChecked());
    click(window, "preroll0");
    click(window, "applyProfile");
    CHECK(waitFor([&]() { return textOf(window, "state") == "空闲" && project.calls().contains("record stop done"); }));

    click(window, "start");
    CHECK(textOf(window, "state") == "启动中" && !enabled(window, "start") && !enabled(window, "openProfiles"));
    CHECK(waitFor([&]() { return textOf(window, "previewState") == "正常"; }));
    CHECK(textOf(window, "state") == "录像中" && textOf(window, "duration") == "01:01:01");
    CHECK(textOf(window, "stream") == "推流中断" && textOf(window, "audio") == "正常" && textOf(window, "ai") == "关闭");
    CHECK(textOf(window, "capture") == "1280x720@29.97" && textOf(window, "live") == "● 录像");
    CHECK(window.findChild<QLabel *>("message")->isHidden());
    // 后端 RtspOutput::stateName 的每一种取值
    const QString recording_status = readText(project.config.status_path);
    const QStringList stream_texts = {"connecting", "推流连接中", "streaming", "推流中", "disabled", "未推流", "reconnecting", "推流中断"};
    for (int i = 0; i < stream_texts.size(); i += 2) {
        QString json = recording_status;
        write(project.config.status_path, json.replace("\"reconnecting\"", "\"" + stream_texts[i] + "\"").toUtf8());
        CHECK(waitFor([&]() { return textOf(window, "stream") == stream_texts[i + 1]; }));
    }

    // 系统时间和帧率的提示用同一个位置，消失后也跟着消失
    const auto warn = [&](const QString &warnings) {
        QString json = recording_status;
        write(project.config.status_path, json.replace("\"recording_active\"", warnings + "\"recording_active\"").toUtf8());
    };
    warn("\"time_warning\":\"早于已有录像\",");
    CHECK(waitFor([&]() { return textOf(window, "message") == "系统时间不对，水印和车牌的时间会出错"; }));
    CHECK(!window.findChild<QLabel *>("message")->isHidden() && textOf(window, "state") == "录像中");
    warn("\"time_warning\":\"T\",\"fps_mismatch_warning\":\"F\",");
    CHECK(waitFor([&]() { return textOf(window, "message").endsWith("时间会出错；帧率异常：F"); }));
    warn("");
    CHECK(waitFor([&]() { return window.findChild<QLabel *>("message")->isHidden(); }));

    click(window, "mark");
    CHECK(waitFor([&]() { return window.findChild<QPushButton *>("mark")->text() == "已标记 ✓"; }));
    CHECK(waitFor([&]() { return window.findChild<QPushButton *>("mark")->text() == "标记重点"; }));

    click(window, "stop");
    CHECK(textOf(window, "state") == "正在保存" && !enabled(window, "mark"));
    CHECK(waitFor([&]() { return textOf(window, "state") == "空闲"; }));
    CHECK(textOf(window, "lastRecord").contains("1.0 MB，3 段") && textOf(window, "lastRecord").contains("a.mp4"));
    CHECK(waitFor([&]() { return project.calls().value(project.calls().size() - 1) == "preview start done"; }));
    // 8081 上没有预览服务：连不上几次后重新启动空闲预览
    const int starts = project.calls().count("preview start");
    CHECK(waitFor([&]() { return project.calls().count("preview start") > starts; }, 8000));

    project.clearCalls();
    click(window, "quit");
    CHECK(!window.isVisible());
    CHECK(waitFor([&]() { return project.calls().contains("preview stop done"); }));
    CHECK(!project.calls().contains("record stop"));
}

// 命中名单的提示：录像中有命中时才显示，停止后状态文件里还留着上一次的命中，不能再显示
void testHitNotice(const QString &screenshots)
{
    FakeProject project;
    const auto status = [](const char *state, const QByteArray &id, const QByteArray &plate, const QByteArray &reason) {
        return QByteArray(R"({"state":")") + state + R"(","startup_state":"capturing","recording_active":true,"recording_elapsed_ms":754000,)"
               R"("ai_status":"ok","audio_status":"ok","last_record_result":"stopped","last_record_path":"/x/a.mp4",)"
               R"("last_hit_id":")" + id + R"(","last_hit_plate":")" + plate + R"(","last_hit_reason":")" + reason +
               R"(","last_hit_time":"2026-12-23T10:23:45+0800"})";
    };
    const auto set = [&](const QByteArray &json) {  // 和后端一样先写临时文件再改名
        write(project.path("status.new"), json);
        CHECK(std::rename(project.path("status.new").toUtf8().constData(), project.config.status_path.toUtf8().constData()) == 0);
    };
    // 上一次录像留下的命中
    set(status("stopped", "a-1", "京A12345", "套牌"));
    MainWindow window(project.config);
    window.resize(1024, 600);
    window.show();
    auto *hit = window.findChild<QLabel *>("hit");
    CHECK(hit != nullptr);
    if (!hit) {
        return;
    }
    const auto shot = [&](const QString &name) {
        runFor(700);  // 等布局和下一次刷新
        CHECK(window.size() == QSize(1024, 600));
        if (!screenshots.isEmpty()) {
            CHECK(window.grab().save(screenshots + "/" + name + ".jpg", "JPEG", 92));
        }
    };
    CHECK(textOf(window, "state") == "空闲" && hit->isHidden());

    // 开始录像，还没有命中
    set(status("running", "", "", ""));
    CHECK(waitFor([&]() { return textOf(window, "state") == "录像中"; }));
    CHECK(hit->isHidden());
    shot("no_hit");

    set(status("running", "b-1", "京A12345", "套牌"));
    CHECK(waitFor([&]() { return hit->isVisible(); }));
    CHECK(hit->text() == "命中名单  京A12345  套牌  10:23:45");
    shot("hit");
    CHECK(hit->isVisible());  // 一直留着
    set(status("running", "b-2", "沪B66666", ""));
    CHECK(waitFor([&]() { return hit->text() == "命中名单  沪B66666  10:23:45"; }) && hit->isVisible());

    // 原因很长、带换行或 HTML 标签：按原样显示，放不下的省略，车牌和时间仍然能看到，窗口不变大
    set(status("running", "b-3", "京A12345", "<b>套牌</b>\\n<img src=x>"));
    CHECK(waitFor([&]() { return hit->text().contains("<b>套牌</b> <img src=x>"); }));
    CHECK(hit->textFormat() == Qt::PlainText);
    shot("hit_html");
    set(status("running", "b-4", "粤Z1234港", QByteArray("涉嫌套牌请注意安全").repeated(60)));
    CHECK(waitFor([&]() { return hit->text().contains("粤Z1234港"); }));
    shot("hit_long");
    CHECK(hit->text().startsWith("命中名单  粤Z1234港  涉嫌套牌") && hit->text().endsWith("…  10:23:45"));
    CHECK(hit->fontMetrics().horizontalAdvance(hit->text()) <= hit->contentsRect().width());

    // 正在保存、停止之后都不显示，状态文件里的命中还在
    project.after("stop", status("stopped", "b-4", "粤Z1234港", "套牌"));
    click(window, "stop");
    CHECK(textOf(window, "state") == "正在保存" && hit->isHidden());
    CHECK(waitFor([&]() { return textOf(window, "state") == "空闲"; }));
    CHECK(hit->isHidden() && readText(project.config.status_path).contains("b-4"));
    for (const char *state : {"starting", "standby", "error"}) {
        QByteArray json = status(state, "b-4", "粤Z1234港", "套牌");
        json.replace("\"recording_active\":true", "\"recording_active\":false");
        set(json);
        runFor(150);
        CHECK(hit->isHidden());
    }
}

void testMockWindow(const QString &screenshots)
{
    ControllerConfig config;
    config.root = QDir::currentPath();
    config.status_path = "tests/fixtures/record_app_status_recording.json";
    config.mock = true;
    MainWindow window(config);
    window.resize(1024, 600);
    window.show();
    const auto shot = [&](const QString &name) {
        QCoreApplication::processEvents();
        if (!screenshots.isEmpty()) {
            CHECK(window.grab().save(screenshots + "/" + name + ".jpg", "JPEG", 92));
        }
    };
    CHECK(textOf(window, "state") == "录像中" && textOf(window, "duration") == "00:03:04");
    CHECK(!enabled(window, "start") && enabled(window, "stop"));
    shot("recording");
    click(window, "stop");
    CHECK(textOf(window, "state") == "空闲" && textOf(window, "lastRecord").contains("176.0 MB"));
    shot("idle");
    click(window, "openProfiles");
    shot("profiles");
    click(window, "cancelProfile");
    click(window, "start");
    CHECK(textOf(window, "state") == "录像中");
}

}  // namespace

// 用法：test_frontend [测试名] [截图目录]，不带参数时运行全部
int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    const QString only = app.arguments().value(1);
    const QString screenshots = app.arguments().value(2);
    const struct {
        const char *name;
        std::function<void()> run;
    } tests[] = {
        {"status", testStatus},
        {"profiles", testProfiles},
        {"usb", testUsbCameras},
        {"ai", testAiSummary},
        {"parser", testParser},
        {"mjpeg", testMjpegClient},
        {"script", testScriptRunner},
        {"flow", testRecordFlow},
        {"standby", testStandby},
        {"settings_race", testSettingsWhilePreviewStarts},
        {"usb_flow", testUsbFlow},
        {"foreign_standby", testForeignStandby},
        {"shutdown_standby", testShutdownWhileStandbyStarts},
        {"failures", testFailures},
        {"stale", testStaleStatus},
        {"shutdown", testShutdownWhileStopping},
        {"window", testWindow},
        {"hit", [&]() { testHitNotice(screenshots); }},
        {"mock", [&]() { testMockWindow(screenshots); }},
    };
    for (const auto &test : tests) {
        if (only.isEmpty() || only == test.name) {
            test.run();
        }
    }
    std::printf("test_frontend: %d checks, %d failures\n", g_checks, g_failures);
    return g_checks > 0 && g_failures == 0 ? 0 : 1;
}
