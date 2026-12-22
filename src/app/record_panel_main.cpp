// 录像面板程序：等待按键，控制录像，更新指示灯。需要先加载 drivers/record_panel 驱动。

#include "nodes/Env.hpp"
#include "nodes/RecordPanel.hpp"
#include "nodes/UniqueFd.hpp"

#include "../../drivers/record_panel/record_panel.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <sys/ioctl.h>

namespace {

constexpr int kUpdateIntervalMs = 200;

volatile std::sig_atomic_t g_stop = 0;

void onSignal(int)
{
    g_stop = 1;
}

// 取出队列中所有的按键事件。设备出错或被移除时返回 false
bool readKeys(int fd, nodes::RecordPanel &panel)
{
    for (;;) {
        struct record_panel_event event {};
        const ssize_t count = ::read(fd, &event, sizeof(event));
        if (count == static_cast<ssize_t>(sizeof(event))) {
            panel.onKey(event.pressed != 0U, event.time_ns);
        } else if (count < 0 && errno == EAGAIN) {
            return true;
        } else if (count >= 0 || errno != EINTR) {
            return false;
        }
    }
}

bool setLight(int fd, nodes::PanelLight light)
{
    __u32 state = RECORD_PANEL_IDLE;
    if (light == nodes::PanelLight::Recording) {
        state = RECORD_PANEL_RECORDING;
    } else if (light == nodes::PanelLight::Error) {
        state = RECORD_PANEL_ERROR;
    }
    return ::ioctl(fd, RECORD_PANEL_SET_STATE, &state) == 0;
}

void usage(const char *program)
{
    std::fprintf(stderr,
                 "usage: %s\n"
                 "\n"
                 "env:\n"
                 "  RECORD_PANEL_DEVICE=" RECORD_PANEL_DEVICE "\n"
                 "  RECORD_PANEL_MODE=base   录像模式，见 record_app_control.sh\n"
                 "  RECORD_PANEL_PREROLL_SEC=0  空闲时待机，录像开头带上按键之前的几秒，最多 30\n"
                 "  RECORD_APP_ROOT=.        项目目录\n"
                 "  RECORD_APP_STATUS_PATH   状态文件，默认在项目目录的 media/test_output/ 中\n",
                 program);
}

}  // namespace

int main(int argc, char **)
{
    if (argc > 1) {
        usage("record_panel_app");
        return 1;
    }
    std::setvbuf(stdout, nullptr, _IOLBF, 0);

    nodes::RecordPanelConfig config;
    config.root = nodes::envString("RECORD_APP_ROOT", ".");
    config.status_path =
        nodes::envString("RECORD_APP_STATUS_PATH", config.root + "/media/test_output/record_app_status.json");
    config.mode = nodes::envString("RECORD_PANEL_MODE", "base");
    config.preroll_seconds = static_cast<int>(std::min(nodes::envUint("RECORD_PANEL_PREROLL_SEC", 0U), 30U));

    const std::string device = nodes::envString("RECORD_PANEL_DEVICE", RECORD_PANEL_DEVICE);
    const nodes::UniqueFd fd(::open(device.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC));
    if (!fd.valid()) {
        std::fprintf(stderr, "record_panel: open %s failed: %s\n", device.c_str(), std::strerror(errno));
        return 1;
    }

    // 不能用 sigprocmask 屏蔽信号：屏蔽状态会传给脚本和录像程序，它们就停不下来了
    struct sigaction action {};
    action.sa_handler = onSignal;
    ::sigaction(SIGINT, &action, nullptr);
    ::sigaction(SIGTERM, &action, nullptr);

    nodes::RecordPanel panel(config);
    nodes::PanelLight shown = nodes::PanelLight::Off;  // 打开设备时灯是灭的
    std::printf("record_panel: ready, device=%s mode=%s\n", device.c_str(), config.mode.c_str());

    // 退出时只停止待机，不停止录像，录像由独立的进程负责；关闭设备后驱动会熄灯
    while (!g_stop) {
        struct pollfd poll_fd = {fd.get(), POLLIN, 0};
        const int ready = ::poll(&poll_fd, 1, kUpdateIntervalMs);
        if (ready < 0 && errno != EINTR) {
            std::perror("record_panel: poll");
            return 1;
        }
        if (ready > 0 && ((poll_fd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 || !readKeys(fd.get(), panel))) {
            std::fprintf(stderr, "record_panel: device removed or read failed\n");
            return 1;
        }

        const nodes::PanelLight light = panel.update();
        if (light != shown) {
            if (!setLight(fd.get(), light)) {
                std::perror("record_panel: set light");
                return 1;
            }
            shown = light;
        }
    }
    panel.finish();
    return 0;
}
