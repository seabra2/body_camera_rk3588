#include "nodes/PlateMonitor.hpp"

#include "nodes/Json.hpp"
#include "nodes/RuntimeStatus.hpp"
#include "nodes/WallClock.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <thread>

namespace nodes {

namespace {

constexpr int kMaxMarkFailures = 5;
constexpr std::size_t kMaxRecent = 20;

// 每条记录的编号，上传后台据此去重，所以不同设备、不同录像之间也不能相同
std::string newId()
{
    std::string id;
    std::ifstream file("/proc/sys/kernel/random/uuid");
    return std::getline(file, id) ? id : "";
}

}  // namespace

void PlateMonitor::open(const PlateMonitorConfig &config)
{
    config_ = config;
    voter_ = PlateVoter(config.voter);
    if (config.watchlist_path.empty()) {
        return;
    }
    if (!watchlist_.load(config.watchlist_path)) {
        std::fprintf(stderr, "plate: no watchlist, plates are only recorded\n");
    } else if (config.mark_script.empty()) {
        std::fprintf(stderr, "plate: not started by record_app_control.sh, recordings with hits will not be marked\n");
    }
}

void PlateMonitor::beginRecording(const std::string &mp4_path)
{
    const std::size_t slash = mp4_path.rfind('/');
    recording_ = slash == std::string::npos ? mp4_path : mp4_path.substr(slash + 1U);
    const std::size_t dot = mp4_path.rfind(".mp4");
    log_path_ = mp4_path.substr(0U, dot) + "_plates.jsonl";
    if (ensureParentDir(log_path_)) {
        log_.reset(::open(log_path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644));
    }
    if (!log_.valid()) {
        std::fprintf(stderr, "plate: cannot create %s: %s\n", log_path_.c_str(), std::strerror(errno));
        return;
    }
    std::printf("plate: records in %s\n", log_path_.c_str());
}

bool PlateMonitor::process(std::int64_t time_us, const std::vector<AiDetection> &detections, std::int64_t record_start_us,
                           unsigned segments)
{
    const std::uint64_t vehicles = stats_.vehicles;
    stats_.readings += static_cast<std::uint64_t>(
        std::count_if(detections.begin(), detections.end(), [](const AiDetection &item) { return item.plate.has_value(); }));
    for (const PlateVoter::Sighting &sighting : voter_.update(time_us / 1000, detections)) {
        const std::string *const reason = watchlist_.find(sighting.vehicle->text);
        if (sighting.first) {
            const std::int64_t start_ms = record_start_us >= 0 ? record_start_us / 1000 : time_us / 1000;
            record(*sighting.vehicle, reason, std::max<std::int64_t>(0, sighting.vehicle->first_seen_ms - start_ms));
        }
        if (reason && !config_.mark_script.empty() && (sighting.first || segments > (marking_ ? marking_segments_ : marked_segments_))) {
            mark_wanted_ = true;
        }
    }
    updateMark(segments);
    return stats_.vehicles != vehicles;
}

void PlateMonitor::record(const PlateVoter::Vehicle &vehicle, const std::string *reason, std::int64_t video_ms)
{
    const std::string id = newId();
    const std::string time = isoTime(wallNowMs());
    JsonObject json;
    json.add("id", id)
        .add("plate", vehicle.text)
        .add("color", vehicle.color)
        .add("double_line", vehicle.double_line)
        .add("score", static_cast<double>(vehicle.score))
        .add("confirmed_at", time)
        .add("recording", recording_)
        .add("video_ms", video_ms)  // 第一次看到这辆车的时刻，从录像开头算起
        .add("hit", reason != nullptr)
        .add("reason", reason ? *reason : "");
    ++stats_.vehicles;
    std::printf("plate: %s %s video_ms=%lld%s%s\n", vehicle.text.c_str(), vehicle.color, static_cast<long long>(video_ms),
                reason ? " HIT " : "", reason ? reason->c_str() : "");

    // 一次写完一整行。马上写到磁盘：记录很少，断电时不能丢
    const std::string line = json.str() + "\n";
    if (log_.valid() && (::write(log_.get(), line.data(), line.size()) != static_cast<ssize_t>(line.size()) ||
                         ::fdatasync(log_.get()) != 0)) {
        std::fprintf(stderr, "plate: cannot write %s: %s\n", log_path_.c_str(), std::strerror(errno));
    }

    JsonObject shown;
    shown.add("time", time)
        .add("plate", vehicle.text)
        .add("color", vehicle.color)
        .add("hit", reason != nullptr)
        .add("reason", reason ? *reason : "");
    std::lock_guard<std::mutex> lock(mutex_);
    recent_.push_front(shown.str());
    if (recent_.size() > kMaxRecent) {
        recent_.pop_back();
    }
    if (reason) {
        ++stats_.hits;
        last_hit_ = {id, vehicle.text, *reason, time};
    }
}

// 推进标记脚本，不等待它
void PlateMonitor::updateMark(unsigned segments)
{
    const Clock::time_point now = Clock::now();
    if (marking_) {
        if (mark_.running()) {
            if (now >= mark_deadline_) {
                mark_.sendSignal(SIGKILL);  // 下次再来检查结果
            }
            return;
        }
        marking_ = false;
        if (mark_.succeeded()) {
            ++stats_.marks;
            mark_failures_ = 0;
            marked_segments_ = marking_segments_;
        } else if (++mark_failures_ < kMaxMarkFailures) {
            mark_wanted_ = true;
            mark_retry_at_ = now + std::chrono::milliseconds(config_.mark_retry_ms);
        } else {
            std::fprintf(stderr, "plate: cannot mark recording, giving up on this segment\n");
            mark_failures_ = 0;
            marked_segments_ = marking_segments_;
        }
    }
    if (!mark_wanted_ || segments == 0U || now < mark_retry_at_) {
        return;
    }
    mark_wanted_ = false;
    marking_segments_ = segments;
    mark_deadline_ = now + std::chrono::milliseconds(config_.mark_timeout_ms);
    marking_ = true;
    if (!mark_.start({"bash", config_.mark_script, "mark"})) {
        std::fprintf(stderr, "plate: cannot run %s: %s\n", config_.mark_script.c_str(), std::strerror(errno));
    }
}

void PlateMonitor::finish(unsigned segments, int timeout_ms)
{
    const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while ((marking_ || mark_wanted_) && Clock::now() < deadline) {
        updateMark(std::max(1U, segments));
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (marking_ || mark_wanted_) {
        std::fprintf(stderr, "plate: recording may not be marked\n");
        mark_.terminate();
        marking_ = mark_wanted_ = false;
    }
    log_.reset();
}

PlateMonitor::Hit PlateMonitor::lastHit() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return last_hit_;
}

std::string PlateMonitor::recentJson() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::string json;
    for (const std::string &item : recent_) {
        json += (json.empty() ? "" : ",") + item;
    }
    return "[" + json + "]";
}

}  // namespace nodes
