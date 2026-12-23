#include "nodes/RuntimeStatus.hpp"

#include "nodes/Json.hpp"

#include <algorithm>
#include <cstdio>
#include <sys/statvfs.h>
#include <unistd.h>

extern "C" {
#include "utils.h"
}

namespace nodes {

namespace {

std::string parentDir(const std::string &path)
{
    const std::string::size_type slash = path.find_last_of('/');
    if (slash == std::string::npos) {
        return ".";
    }
    return slash == 0U ? "/" : path.substr(0U, slash);
}

std::uint64_t diskFreeBytes(const std::string &path)
{
    struct statvfs info {};
    if (::statvfs(parentDir(path).c_str(), &info) != 0) {
        return 0;
    }
    return static_cast<std::uint64_t>(info.f_bavail) * info.f_frsize;
}

}  // namespace

double highestTemperatureC()
{
    double highest = -1.0;
    for (int i = 0;; ++i) {
        const std::string path = "/sys/class/thermal/thermal_zone" + std::to_string(i) + "/temp";
        FILE *file = std::fopen(path.c_str(), "r");
        if (!file) {
            return highest;
        }
        long millidegrees = 0;
        if (std::fscanf(file, "%ld", &millidegrees) == 1) {
            highest = std::max(highest, static_cast<double>(millidegrees) / 1000.0);
        }
        std::fclose(file);
    }
}

bool ensureParentDir(const std::string &path)
{
    return utils_mkdir_p(parentDir(path).c_str()) == 0;
}

std::string RuntimeStatus::toJson() const
{
    JsonObject json;
    json.add("state", state)
        .add("pid", static_cast<long>(::getpid()))
        .addOptional("preview_url", preview_url)
        .add("preview_status", preview_status)
        .addOptional("rtsp_url", rtsp_url)
        .add("rtsp_status", rtsp_status)
        .add("ai_status", ai_status)
        .add("ai_interval", ai_interval)
        .add("ai_slow_reason", ai_slow_reason)
        .addOptional("ai_result_path", ai_result_path)
        .add("last_hit_id", last_hit_id)
        .add("last_hit_plate", last_hit_plate)
        .add("last_hit_reason", last_hit_reason)
        .add("last_hit_time", last_hit_time)
        .add("camera_status", camera_status)
        .add("audio_status", audio_status)
        .add("error_code", error_code)
        .add("error_message", error_message)
        .add("disk_free_bytes", diskFreeBytes(record_path));
    json.add("temperature_c", highestTemperatureC())
        .add("last_record_result", last_record_result)
        .add("last_record_path", record_path)
        .add("last_record_size_bytes", 0)  // 录像结束后由 record_app_status.py 填写
        .add("last_record_message", last_record_message)
        .add("segment_count", segment_count)
        .add("restart_count", restart_count);
    json.add("record_profile", record_profile)
        .add("video_width", video_width)
        .add("video_height", video_height)
        .add("video_fps", video_fps)
        .add("preview_width", preview_width)
        .add("preview_height", preview_height)
        .add("preview_fps", preview_fps)
        .add("actual_capture_width", actual_capture_width)
        .add("actual_capture_height", actual_capture_height)
        .add("actual_capture_fps", actual_capture_fps)
        .add("actual_pixfmt", actual_pixfmt)
        .add("fps_mismatch_warning", fps_mismatch_warning)
        .add("time_warning", time_warning)
        .add("audio_enabled", audio_enabled)
        .add("container", container);
    json.add("encoder_input_frames", encoder_input_frames)
        .add("encoder_output_frames", encoder_output_frames)
        .add("encoder_callback_max_ms", encoder_callback_max_ms)
        .add("encoder_callback_over_20ms_count", encoder_callback_over_20ms)
        .add("encoder_callback_over_100ms_count", encoder_callback_over_100ms)
        .add("encoder_callback_over_500ms_count", encoder_callback_over_500ms)
        .add("writer_write_max_ms", writer_write_max_ms)
        .add("writer_write_over_100ms_count", writer_write_over_100ms)
        .add("startup_state", startup_state)
        .add("recording_active", recording_active)
        .add("capture_started_at", capture_started_at)
        .add("recording_elapsed_ms", recording_elapsed_ms)
        .add("startup_latency_ms", startup_latency_ms)
        .add("preroll_ms", preroll_ms);
    return json.str();
}

bool RuntimeStatus::writeTo(const std::string &path) const
{
    const std::string temporary = path + ".tmp";
    const std::string text = toJson() + "\n";

    if (!ensureParentDir(path)) {
        return false;
    }
    FILE *file = std::fopen(temporary.c_str(), "wb");
    if (!file) {
        return false;
    }
    const bool written = std::fwrite(text.data(), 1U, text.size(), file) == text.size();
    if (std::fclose(file) != 0 || !written) {
        return false;
    }
    return std::rename(temporary.c_str(), path.c_str()) == 0;
}

}  // namespace nodes
