// 录像面板的单元测试：按键怎样触发开始和停止、什么状态亮什么灯、脚本失败或状态文件异常时的处理。
// 用假的控制脚本代替真实脚本，不需要驱动和开发板。

#include "nodes/RecordPanel.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iterator>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utime.h>

namespace {

using nodes::PanelLight;
using nodes::RecordPanel;
using nodes::RecordPanelConfig;
using Clock = std::chrono::steady_clock;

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

void sleepMs(int ms)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

// 假的项目目录。脚本把收到的命令写进 calls；存在 slow、fail 这类文件时模拟对应的情况
class Project {
public:
    Project()
    {
        char path[] = "/tmp/test_record_panel.XXXXXX";
        if (!::mkdtemp(path)) {
            std::perror("mkdtemp");
            std::exit(1);
        }
        root_ = path;
        ::mkdir((root_ + "/scripts").c_str(), 0755);
        write("scripts/record_app_control.sh",
              "cd \"$(dirname \"$0\")/..\"\n"
              "echo \"$* $RECORD_APP_RECORD_MODE\" >>calls\n"
              "case $1 in\n"
              "status) [ -f slow_status ] && sleep 0.3 ;;\n"
              "start)\n"
              "  [ -f slow ] && sleep 0.3\n"
              "  [ -f hang ] && exec sleep 30\n"
              "  [ -f fail ] && exit 1\n"
              "  echo '{\"state\": \"recording\"}' >\"$RECORD_APP_STATUS_PATH\" ;;\n"
              "mark) [ -f fail ] && exit 1 ;;\n"
              "standby)\n"
              "  [ -f fail ] && exit 1\n"
              "  echo \"preroll $RECORD_APP_PREROLL_SEC\" >>calls\n"
              "  echo '{\"state\": \"standby\"}' >\"$RECORD_APP_STATUS_PATH\" ;;\n"
              "stop)\n"
              "  [ -f fail ] && exit 1\n"
              "  echo '{\"state\": \"stopped\"}' >\"$RECORD_APP_STATUS_PATH\" ;;\n"
              "esac\n"
              "exit 0\n");
        write("scripts/preview_only_control.sh", "cd \"$(dirname \"$0\")/..\"\necho \"preview $*\" >>calls\n");
    }
    ~Project()
    {
        const std::string command = "rm -rf '" + root_ + "'";
        if (std::system(command.c_str()) != 0) {
            std::printf("cleanup failed: %s\n", root_.c_str());
        }
    }
    Project(const Project &) = delete;
    Project &operator=(const Project &) = delete;

    std::string path(const std::string &name) const { return root_ + "/" + name; }
    void write(const std::string &name, const std::string &text) const { std::ofstream(path(name)) << text; }
    void remove(const std::string &name) const { ::unlink(path(name).c_str()); }
    void status(const std::string &json) const { write("status.json", json); }

    // 返回到目前为止的命令并清空
    std::string takeCalls() const
    {
        std::ifstream file(path("calls"));
        const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        remove("calls");
        return text;
    }

    RecordPanelConfig config() const
    {
        RecordPanelConfig config;
        config.root = root_;
        config.status_path = path("status.json");
        return config;
    }

private:
    std::string root_;
};

// 一直推进到脚本全部执行完
PanelLight settle(RecordPanel &panel)
{
    const auto deadline = Clock::now() + std::chrono::seconds(10);
    PanelLight light = panel.update();
    while (panel.busy() && Clock::now() < deadline) {
        sleepMs(5);
        light = panel.update();
    }
    CHECK(!panel.busy());
    return light;
}

void press(RecordPanel &panel, int hold_ms = 100)
{
    static std::uint64_t now_ns = 1000000000U;
    panel.onKey(true, now_ns);
    now_ns += static_cast<std::uint64_t>(hold_ms) * 1000000U;
    panel.onKey(false, now_ns);
    now_ns += 1000000000U;
}

const char *const kStartCalls = "preview stop\nstart base manual\n";

void testStartAndStop()
{
    Project project;
    RecordPanel panel(project.config());

    // 启动时先检查一次状态，没有状态文件表示空闲
    CHECK(settle(panel) == PanelLight::Off);
    CHECK(project.takeCalls() == "status manual\n");

    press(panel);
    CHECK(settle(panel) == PanelLight::Recording);
    CHECK(project.takeCalls() == kStartCalls);

    press(panel);
    CHECK(settle(panel) == PanelLight::Off);
    CHECK(project.takeCalls() == "stop manual\n");
}

void testMode()
{
    Project project;
    RecordPanelConfig config = project.config();
    config.mode = "usb";
    RecordPanel panel(config);
    settle(panel);
    project.takeCalls();

    press(panel);
    settle(panel);
    CHECK(project.takeCalls() == "preview stop\nstart usb manual\n");
}

void testIgnoredKeys()
{
    Project project;
    RecordPanel panel(project.config());
    settle(panel);
    project.takeCalls();

    panel.onKey(false, 5);  // 程序启动时已经按着，只收到松开
    press(panel, 1000);     // 长按
    panel.onKey(true, 10);  // 只按下，还没有松开
    CHECK(settle(panel) == PanelLight::Off);
    CHECK(project.takeCalls().empty());

    // 丢了一次松开事件：以最后一次按下为准，不会当成长按
    panel.onKey(true, 5000000000U);
    panel.onKey(false, 5100000000U);
    CHECK(settle(panel) == PanelLight::Recording);
    CHECK(project.takeCalls() == kStartCalls);
}

void testMark()
{
    Project project;
    RecordPanelConfig config = project.config();
    config.blink_ms = 100;
    RecordPanel panel(config);
    settle(panel);

    // 没有在录像：长按不起作用
    for (const char *json : {R"({"state": "stopped"})", R"({"state": "error"})", R"({"state": "stopping"})"}) {
        project.status(json);
        project.takeCalls();
        press(panel, 1500);
        settle(panel);
        CHECK(project.takeCalls().empty());
    }

    // 标记成功：录像灯灭一下再亮，录像不受影响
    project.status(R"({"state": "recording"})");
    CHECK(panel.update() == PanelLight::Recording);
    press(panel, 1500);
    CHECK(settle(panel) == PanelLight::Off);
    CHECK(project.takeCalls() == "mark manual\n");
    sleepMs(120);
    CHECK(panel.update() == PanelLight::Recording);

    // 标记失败：错误灯亮一下，之后仍显示录像中
    project.write("fail", "");
    press(panel, 1500);
    CHECK(settle(panel) == PanelLight::Error);
    sleepMs(120);
    CHECK(panel.update() == PanelLight::Recording);

    // 标记之后短按仍能停止
    project.remove("fail");
    project.takeCalls();
    press(panel);
    CHECK(settle(panel) == PanelLight::Off);
    CHECK(project.takeCalls() == "stop manual\n");
}

// 识别到名单中的车牌：两个灯交替闪一会儿，之后恢复
void testHitAlert()
{
    Project project;
    RecordPanelConfig config = project.config();
    config.blink_ms = 100;
    config.alert_ms = 400;
    project.status(R"({"state": "running", "last_hit_id": "old"})");
    RecordPanel panel(config);
    CHECK(settle(panel) == PanelLight::Recording);  // 程序启动之前的命中不提醒

    const auto countErrors = [&panel]() {
        int errors = 0;
        PanelLight last = PanelLight::Recording;
        for (int i = 0; i < 60; ++i) {
            const PanelLight light = panel.update();
            errors += light == PanelLight::Error && last != PanelLight::Error;
            last = light;
            sleepMs(10);
        }
        CHECK(last == PanelLight::Recording);
        return errors;
    };
    project.status(R"({"state": "running", "last_hit_id": "new"})");
    CHECK(countErrors() == 2);
    CHECK(countErrors() == 0);  // 同一次命中只提醒一次
    project.status(R"({"state": "running", "last_hit_id": ""})");
    CHECK(countErrors() == 0);
    project.status(R"({"state": "running", "last_hit_id": "third"})");
    CHECK(panel.update() == PanelLight::Error);

    // 停止录像后不再闪；提醒期间按键照常工作
    project.takeCalls();
    press(panel);
    CHECK(settle(panel) == PanelLight::Off);
    CHECK(project.takeCalls() == "stop manual\n");

    // 启动时还没有状态文件，之后的第一次命中也要提醒
    project.remove("status.json");
    RecordPanel fresh(config);
    settle(fresh);
    project.status(R"({"state": "running", "last_hit_id": "first"})");
    CHECK(fresh.update() == PanelLight::Error);
}

const char *const kStandbyCalls = "preview stop\nstandby base manual\npreroll 5\n";

// 预录：空闲时自动待机，录完再回到待机
void testStandby()
{
    Project project;
    RecordPanelConfig config = project.config();
    config.preroll_seconds = 5;
    config.stale_ms = 200;
    RecordPanel panel(config);
    CHECK(settle(panel) == PanelLight::Off);
    CHECK(project.takeCalls() == std::string("status manual\n") + kStandbyCalls);
    panel.update();
    CHECK(!panel.busy());  // 已经在待机，不重复执行

    press(panel);  // 摄像头已经在用，不需要停预览
    CHECK(settle(panel) == PanelLight::Recording);
    CHECK(project.takeCalls() == "start base manual\n");
    press(panel);
    CHECK(settle(panel) == PanelLight::Off);
    CHECK(project.takeCalls() == std::string("stop manual\n") + kStandbyCalls);

    // 待机程序异常退出：状态很久不更新，让脚本检查
    const std::time_t old_time = std::time(nullptr) - 100;
    const struct utimbuf times = {old_time, old_time};
    sleepMs(250);
    CHECK(::utime(project.path("status.json").c_str(), &times) == 0);
    settle(panel);
    CHECK(project.takeCalls() == "status manual\n");

    // 录像失败后不自动待机，等用户按键
    project.status(R"({"state": "error"})");
    CHECK(settle(panel) == PanelLight::Error);
    CHECK(project.takeCalls().empty());

    // 待机启动失败：亮错误灯，不反复重试
    project.write("fail", "");
    project.status(R"({"state": "stopped"})");
    CHECK(settle(panel) == PanelLight::Error);
    CHECK(project.takeCalls() == "preview stop\nstandby base manual\n");
    CHECK(settle(panel) == PanelLight::Error && project.takeCalls().empty());
    project.remove("fail");
    press(panel);
    CHECK(settle(panel) == PanelLight::Recording);
    project.takeCalls();

    // 退出程序：录像不停，待机要停
    panel.finish();
    CHECK(project.takeCalls().empty());
    project.status(R"({"state": "standby"})");
    panel.finish();
    CHECK(project.takeCalls() == "stop manual\n");
}

void testKeyWhileBusy()
{
    Project project;
    project.write("slow", "");
    RecordPanel panel(project.config());
    settle(panel);
    project.takeCalls();

    // 正在启动时连按，不能启动两次，也不能刚启动就停止
    press(panel);
    panel.update();
    press(panel);
    press(panel);
    CHECK(settle(panel) == PanelLight::Recording);
    CHECK(project.takeCalls() == kStartCalls);
}

void testKeyDuringRefresh()
{
    Project project;
    project.write("slow_status", "");
    RecordPanel panel(project.config());
    panel.update();

    // 后台检查状态时按键不能丢
    press(panel);
    CHECK(settle(panel) == PanelLight::Recording);
    CHECK(project.takeCalls() == std::string("status manual\n") + kStartCalls);
}

void testStartFailure()
{
    Project project;
    project.write("fail", "");
    RecordPanel panel(project.config());
    settle(panel);
    project.takeCalls();

    press(panel);
    CHECK(settle(panel) == PanelLight::Error);
    CHECK(project.takeCalls() == kStartCalls);

    // 之后改由界面录像并正常结束，错误灯不能再亮起来
    project.status(R"({"state": "recording"})");
    CHECK(panel.update() == PanelLight::Recording);
    project.status(R"({"state": "stopped"})");
    CHECK(panel.update() == PanelLight::Off);

    press(panel);
    CHECK(settle(panel) == PanelLight::Error);
    project.takeCalls();

    // 再按一次重新开始，成功后错误灯熄灭
    project.remove("fail");
    press(panel);
    CHECK(settle(panel) == PanelLight::Recording);
    CHECK(project.takeCalls() == kStartCalls);
}

void testStopFailure()
{
    Project project;
    project.status(R"({"state": "recording"})");
    RecordPanel panel(project.config());
    settle(panel);

    // 停止失败时录像可能还在继续，灯不能灭；之后保存成功也不能显示出错
    project.write("fail", "");
    press(panel);
    CHECK(settle(panel) == PanelLight::Recording);
    project.status(R"({"state": "stopped"})");
    CHECK(panel.update() == PanelLight::Off);
}

void testMissingScript()
{
    Project project;
    project.remove("scripts/record_app_control.sh");
    RecordPanel panel(project.config());
    CHECK(settle(panel) == PanelLight::Off);

    press(panel);
    CHECK(settle(panel) == PanelLight::Error);
}

void testHangingScript()
{
    Project project;
    RecordPanelConfig config = project.config();
    config.script_timeout_ms = 300;
    RecordPanel panel(config);
    settle(panel);

    project.write("hang", "");
    press(panel);
    CHECK(settle(panel) == PanelLight::Error);

    // 超时之后按键仍然可用
    project.remove("hang");
    press(panel);
    CHECK(settle(panel) == PanelLight::Recording);
}

void testStatusToLight()
{
    const struct {
        const char *json;
        PanelLight light;
    } cases[] = {
        {R"({"state": "idle"})", PanelLight::Off},
        {R"({"state":"stopped","startup_state":"stopped"})", PanelLight::Off},
        {R"({"state": "starting", "recording_active": false})", PanelLight::Off},
        {R"({"state": "starting", "recording_active": true})", PanelLight::Recording},
        {R"({"startup_state": "capturing", "state": "running"})", PanelLight::Recording},
        {R"({"state": "running", "startup_state": "stopping"})", PanelLight::Recording},
        {R"({"state": "stopping"})", PanelLight::Recording},
        {R"({"state": "error"})", PanelLight::Error},
        {"{\n  \"state\" :\n \"error\"\n}\n", PanelLight::Error},
        // 其他字段的内容里出现 state，不能认错
        {R"({"error_message": "\"state\": \"error\"", "x": "state", "state": "recording"})", PanelLight::Recording},
    };

    Project project;
    RecordPanel panel(project.config());
    settle(panel);
    for (const auto &c : cases) {
        project.status(c.json);
        const PanelLight light = panel.update();
        CHECK(light == c.light);
        if (light != c.light) {
            std::printf("  json: %s\n", c.json);
        }
    }

    // 文件损坏时保留上一次的状态
    for (const char *broken : {"", "{", "{\"state\"", "{\"state\":", "{\"state\": \"stop"}) {
        project.status(broken);
        CHECK(panel.update() == PanelLight::Recording);
    }
}

void testKeyFollowsStatus()
{
    Project project;
    RecordPanel panel(project.config());
    settle(panel);
    project.takeCalls();

    // 录像由界面启动，按键也能停止
    project.status(R"({"state": "starting"})");
    press(panel);
    CHECK(settle(panel) == PanelLight::Off);
    CHECK(project.takeCalls() == "stop manual\n");

    // 正在保存时按键无效
    project.status(R"({"state": "stopping"})");
    press(panel);
    CHECK(settle(panel) == PanelLight::Recording);
    CHECK(project.takeCalls().empty());

    // 上次出错之后可以直接重新开始
    project.status(R"({"state": "error"})");
    press(panel);
    CHECK(settle(panel) == PanelLight::Recording);
    CHECK(project.takeCalls() == kStartCalls);
}

void testStaleStatus()
{
    Project project;
    RecordPanelConfig config = project.config();
    config.stale_ms = 200;
    project.status(R"({"state": "recording"})");
    RecordPanel panel(config);
    settle(panel);
    project.takeCalls();

    // 状态很久没有更新：让脚本检查，但不会每次都检查
    const std::time_t old_time = std::time(nullptr) - 100;
    const struct utimbuf times = {old_time, old_time};
    CHECK(::utime(project.path("status.json").c_str(), &times) == 0);
    sleepMs(250);
    panel.update();
    settle(panel);
    panel.update();
    CHECK(project.takeCalls() == "status manual\n");

    // 空闲时文件本来就不更新，不需要检查
    project.status(R"({"state": "stopped"})");
    CHECK(::utime(project.path("status.json").c_str(), &times) == 0);
    sleepMs(250);
    panel.update();
    settle(panel);
    CHECK(project.takeCalls().empty());
}

}  // namespace

int main()
{
    testStartAndStop();
    testMode();
    testIgnoredKeys();
    testMark();
    testHitAlert();
    testStandby();
    testKeyWhileBusy();
    testKeyDuringRefresh();
    testStartFailure();
    testStopFailure();
    testMissingScript();
    testHangingScript();
    testStatusToLight();
    testKeyFollowsStatus();
    testStaleStatus();
    std::printf("test_record_panel: checks=%d failures=%d\nresult=%s\n", g_checks, g_failures,
                g_failures ? "fail" : "pass");
    return g_failures ? 1 : 0;
}
