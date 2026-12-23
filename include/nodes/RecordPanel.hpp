#ifndef RECORD_DEVICE_APP_NODES_RECORD_PANEL_HPP
#define RECORD_DEVICE_APP_NODES_RECORD_PANEL_HPP

#include "nodes/ProcessNode.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace nodes {

enum class PanelLight { Off, Recording, Error };

struct RecordPanelConfig {
    std::string root = ".";  // 项目目录，从这里找 scripts/
    std::string status_path = "media/test_output/record_app_status.json";
    std::string mode = "base";    // 传给 record_app_control.sh start 的录像模式
    int preroll_seconds = 0;      // 大于 0 时，空闲期间自动待机，开始录像时带上之前这么多秒
    int long_press_ms = 1000;     // 按住这么久算长按，录像时用来标记重点
    int blink_ms = 400;           // 标记成功后录像灯熄灭这么久，失败后错误灯亮这么久
    int alert_ms = 5000;          // 识别到名单中的车牌后，两个灯交替闪这么久，每次亮 blink_ms
    int stale_ms = 5000;          // 录像中的状态文件超过这么久没更新，就让脚本检查一次
    int script_timeout_ms = 40000;  // 停止脚本自己最多等 25 秒，这里留出余量
};

// 按键和指示灯的判断逻辑：根据按键调用控制脚本，根据状态文件决定亮哪个灯。
// 不直接访问设备，所以可以在没有硬件的电脑上测试。由一个线程使用。
class RecordPanel {
public:
    explicit RecordPanel(RecordPanelConfig config);

    // 松开时生效。短按：空闲或出错时开始录像，录像时停止。长按：录像时把当前内容标记为重点
    void onKey(bool pressed, std::uint64_t time_ns);

    // 需要定时调用：推进脚本、读取状态，返回现在应该亮的灯
    PanelLight update();

    // 退出之前调用：停止待机。正在录像时不停止
    void finish();

    // 还有脚本在运行或等待运行
    bool busy() const { return running_ || !queue_.empty(); }

private:
    using Clock = std::chrono::steady_clock;
    enum class Phase { Idle, Starting, Recording, Stopping, Error };
    enum class Action { Refresh, StopPreview, Standby, Start, Stop, Mark };

    void enqueue(Action action);
    void runCommands();
    void finishCommand(bool ok);
    std::vector<std::string> commandLine(Action action) const;
    void readStatus();
    void checkHit(const std::string &id);
    void checkStale();
    void keepStandby();
    PanelLight light() const;

    RecordPanelConfig config_;
    Phase phase_ = Phase::Idle;
    bool standby_ = false;  // 状态文件显示正在待机，这时 phase_ 是 Idle

    bool pressed_ = false;
    std::uint64_t pressed_at_ns_ = 0;

    ProcessNode process_;
    std::deque<Action> queue_;
    Action current_ = Action::Refresh;
    bool running_ = false;
    bool user_action_ = false;   // 开始或停止还没执行完，期间忽略按键
    bool start_failed_ = false;  // 脚本没能启动录像或待机，直到下一次按键或录像开始
    Clock::time_point deadline_;
    Clock::time_point refreshed_at_;
    PanelLight blink_light_ = PanelLight::Off;
    Clock::time_point blink_until_;
    bool hit_known_ = false;  // 已经读过状态文件。启动之前的命中不提醒
    std::string last_hit_id_;
    Clock::time_point alert_at_;
    Clock::time_point alert_until_;
};

}  // namespace nodes

#endif
