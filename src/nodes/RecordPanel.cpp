#include "nodes/RecordPanel.hpp"

#include "nodes/UniqueFd.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iterator>
#include <sys/stat.h>
#include <thread>
#include <utility>

namespace nodes {

namespace {

// 取出状态文件中一个字段的值，没有时返回空字符串。状态文件是只有一层的 JSON 对象，
// 字符串内部的引号都有反斜杠，所以带引号的键名后面跟着冒号就一定是这个字段。
// 要读的几个字段都是不含转义字符的短字符串或布尔值。
std::string statusField(const std::string &json, const std::string &key)
{
    static const char *const kSpace = " \t\r\n";
    const std::string quoted = "\"" + key + "\"";

    for (std::size_t pos = json.find(quoted); pos != std::string::npos; pos = json.find(quoted, pos + 1U)) {
        std::size_t begin = json.find_first_not_of(kSpace, pos + quoted.size());
        if (begin == std::string::npos || json[begin] != ':') {
            continue;
        }
        begin = json.find_first_not_of(kSpace, begin + 1U);
        if (begin == std::string::npos) {
            return "";
        }
        const bool is_string = json[begin] == '"';
        begin += is_string ? 1U : 0U;
        const std::size_t end = json.find_first_of(is_string ? "\"" : ",} \t\r\n", begin);
        return end == std::string::npos ? "" : json.substr(begin, end - begin);
    }
    return "";
}

// 距离文件上次修改的毫秒数，文件不存在时返回 0
long long fileAgeMs(const std::string &path)
{
    struct stat info {};
    struct timespec now {};
    if (::stat(path.c_str(), &info) != 0 || ::clock_gettime(CLOCK_REALTIME, &now) != 0) {
        return 0;
    }
    return (static_cast<long long>(now.tv_sec) - info.st_mtim.tv_sec) * 1000LL +
           (now.tv_nsec - info.st_mtim.tv_nsec) / 1000000LL;
}

}  // namespace

RecordPanel::RecordPanel(RecordPanelConfig config) : config_(std::move(config))
{
    // 上次断电可能让状态停留在“录像中”，先让脚本检查并改正
    enqueue(Action::Refresh);
}

void RecordPanel::onKey(bool pressed, std::uint64_t time_ns)
{
    if (pressed) {
        pressed_ = true;
        pressed_at_ns_ = time_ns;
        return;
    }
    if (!pressed_) {  // 程序启动时按键已经按着
        return;
    }
    pressed_ = false;
    const bool long_press = time_ns - pressed_at_ns_ >= static_cast<std::uint64_t>(config_.long_press_ms) * 1000000U;
    if (user_action_) {
        std::printf("record_panel: busy, key ignored\n");
        return;
    }

    readStatus();
    if (long_press) {
        if (phase_ == Phase::Recording) {
            enqueue(Action::Mark);
        } else {
            std::printf("record_panel: not recording, long press ignored\n");
        }
        return;
    }
    switch (phase_) {
    case Phase::Idle:
    case Phase::Error:
        // 界面的空闲预览会占用摄像头，要先停掉。待机时摄像头已经在用，不用再停
        if (!standby_) {
            enqueue(Action::StopPreview);
        }
        enqueue(Action::Start);
        break;
    case Phase::Starting:
    case Phase::Recording:
        enqueue(Action::Stop);
        break;
    case Phase::Stopping:
        std::printf("record_panel: saving, key ignored\n");
        break;
    }
}

PanelLight RecordPanel::update()
{
    runCommands();
    readStatus();
    checkStale();
    keepStandby();
    return light();
}

void RecordPanel::finish()
{
    queue_.clear();
    const auto wait = [this]() {
        while (busy()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            runCommands();
        }
    };
    wait();
    readStatus();
    if (config_.preroll_seconds > 0 && standby_) {
        enqueue(Action::Stop);
        runCommands();
        wait();
    }
}

PanelLight RecordPanel::light() const
{
    if (phase_ == Phase::Recording && Clock::now() < blink_until_) {
        return blink_light_;
    }
    if (phase_ == Phase::Recording && Clock::now() < alert_until_) {
        const auto turns = (Clock::now() - alert_at_) / std::chrono::milliseconds(config_.blink_ms);
        return turns % 2 == 0 ? PanelLight::Error : PanelLight::Recording;
    }
    // 保存期间录像灯继续亮，灯灭了才表示文件已经写完
    if (phase_ == Phase::Recording || phase_ == Phase::Stopping) {
        return PanelLight::Recording;
    }
    return phase_ == Phase::Error || start_failed_ ? PanelLight::Error : PanelLight::Off;
}

// ---------- 控制脚本 ----------

void RecordPanel::enqueue(Action action)
{
    if (action == Action::Start || action == Action::Stop || action == Action::Mark) {
        user_action_ = true;
    }
    if (action == Action::Start || action == Action::Stop) {
        start_failed_ = false;
    }
    if (action == Action::Refresh) {
        refreshed_at_ = Clock::now();
    }
    queue_.push_back(action);
}

std::vector<std::string> RecordPanel::commandLine(Action action) const
{
    const std::string scripts = config_.root + "/scripts/";
    if (action == Action::StopPreview) {
        return {"bash", scripts + "preview_only_control.sh", "stop"};
    }

    std::vector<std::string> args = {"env", "RECORD_APP_STATUS_PATH=" + config_.status_path,
                                     "RECORD_APP_RECORD_MODE=manual", "bash", scripts + "record_app_control.sh"};
    if (action == Action::Standby) {
        args.insert(args.begin() + 1, "RECORD_APP_PREROLL_SEC=" + std::to_string(config_.preroll_seconds));
        args.insert(args.end(), {"standby", config_.mode});
    } else if (action == Action::Start) {
        args.insert(args.end(), {"start", config_.mode});
    } else {
        args.push_back(action == Action::Stop ? "stop" : action == Action::Mark ? "mark" : "status");
    }
    return args;
}

void RecordPanel::runCommands()
{
    for (;;) {
        if (running_) {
            if (process_.running()) {
                if (Clock::now() < deadline_) {
                    return;
                }
                std::fprintf(stderr, "record_panel: script timed out\n");
                process_.terminate();
            }
            finishCommand(process_.succeeded());
        }
        if (queue_.empty()) {
            return;
        }

        current_ = queue_.front();
        queue_.pop_front();
        running_ = true;
        deadline_ = Clock::now() + std::chrono::milliseconds(config_.script_timeout_ms);

        // 查询状态时脚本会打印整个状态文件，这里不需要
        const UniqueFd null_fd(::open("/dev/null", O_WRONLY | O_CLOEXEC));
        std::vector<FdMapping> fds;
        if (current_ == Action::Refresh && null_fd.valid()) {
            fds.push_back({null_fd.get(), STDOUT_FILENO});
        }
        if (!process_.start(commandLine(current_), fds)) {
            std::fprintf(stderr, "record_panel: run script failed: %s\n", std::strerror(errno));
            finishCommand(false);
        }
    }
}

void RecordPanel::finishCommand(bool ok)
{
    running_ = false;
    if (current_ == Action::Start || current_ == Action::Stop || current_ == Action::Mark) {
        user_action_ = false;
    }
    if (current_ == Action::Mark) {
        blink_light_ = ok ? PanelLight::Off : PanelLight::Error;
        blink_until_ = Clock::now() + std::chrono::milliseconds(config_.blink_ms);
    }
    if (ok || current_ == Action::Refresh) {
        return;
    }
    // 停止失败不亮错误灯：可能只是还没保存完，最后的结果以状态文件为准。
    // 停止预览失败也继续：摄像头如果真被占用，开始录像会失败
    if (current_ == Action::Start || current_ == Action::Standby) {
        start_failed_ = true;
    }
    static const char *const kNames[] = {"status", "stop preview", "standby", "start", "stop", "mark"};
    std::fprintf(stderr, "record_panel: %s failed\n", kNames[static_cast<int>(current_)]);
}

// ---------- 录像状态 ----------

// 判断规则与 Qt 界面的 AppStatus.cpp 相同，保证灯和界面显示一致
void RecordPanel::readStatus()
{
    std::ifstream file(config_.status_path, std::ios::binary);
    if (!file) {
        if (errno == ENOENT) {  // 还没有录过像
            phase_ = Phase::Idle;
            standby_ = false;
            hit_known_ = true;
        }
        return;
    }
    const std::string json((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const std::string state = statusField(json, "state");

    if (state.empty()) {
        return;  // 内容损坏时保留上一次的状态，避免误操作
    }
    standby_ = state == "standby";
    if (state == "stopped" || state == "idle" || standby_) {
        phase_ = Phase::Idle;
    } else if (state != "starting" && state != "running" && state != "recording" && state != "stopping") {
        phase_ = Phase::Error;
    } else if (state == "stopping" || statusField(json, "startup_state") == "stopping") {
        phase_ = Phase::Stopping;
    } else if (state != "starting" || statusField(json, "recording_active") == "true") {
        phase_ = Phase::Recording;
        start_failed_ = false;  // 已经通过其他途径（例如界面）录上了
    } else {
        phase_ = Phase::Starting;
    }
    checkHit(statusField(json, "last_hit_id"));
}

void RecordPanel::checkHit(const std::string &id)
{
    if (hit_known_ && !id.empty() && id != last_hit_id_) {
        alert_at_ = Clock::now();
        alert_until_ = alert_at_ + std::chrono::milliseconds(config_.alert_ms);
    }
    if (!id.empty()) {
        last_hit_id_ = id;
    }
    hit_known_ = true;
}

// 录像程序每秒更新一次状态。长时间没有更新，说明它可能已经异常退出，由脚本检查并改正
void RecordPanel::checkStale()
{
    if ((phase_ == Phase::Idle && !standby_) || phase_ == Phase::Error || busy() ||
        fileAgeMs(config_.status_path) < config_.stale_ms ||
        Clock::now() - refreshed_at_ < std::chrono::milliseconds(config_.stale_ms)) {
        return;
    }
    enqueue(Action::Refresh);
}

// 空闲时自动进入待机。出错后不自动重试，等用户按键，否则会一直反复失败
void RecordPanel::keepStandby()
{
    if (config_.preroll_seconds <= 0 || phase_ != Phase::Idle || standby_ || start_failed_ || busy()) {
        return;
    }
    enqueue(Action::StopPreview);
    enqueue(Action::Standby);
}

}  // namespace nodes
