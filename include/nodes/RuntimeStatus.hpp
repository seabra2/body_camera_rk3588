#ifndef RECORD_DEVICE_APP_NODES_RUNTIME_STATUS_HPP
#define RECORD_DEVICE_APP_NODES_RUNTIME_STATUS_HPP

#include <cstdint>
#include <string>

namespace nodes {

// 运行状态，每秒写一次 JSON 文件，由控制脚本和 Qt 界面读取。
// 字段名是和它们约定的接口，改名要同步修改 scripts/record_app_status.py、src/frontend/AppStatus.cpp
// 和 src/nodes/RecordPanel.cpp。
struct RuntimeStatus {
    std::string state = "starting";          // starting / standby / running / stopping / stopped / error
    std::string startup_state = "starting";  // 更细的阶段：camera_opened、encoder_ready、capturing 等
    bool recording_active = false;
    std::string last_record_result = "none";
    std::string last_record_message;
    std::string error_code;
    std::string error_message;

    std::string record_path;
    std::uint32_t restart_count = 0;  // 这次录像中断后重新开始过几次
    std::uint32_t segment_count = 0;  // 这次录像已经有几个文件
    std::string preview_url;  // 空表示没有预览
    std::string rtsp_url;     // 空表示没有推流
    std::string ai_result_path;
    std::string last_hit_id;  // 最近一次命中名单的记录编号，空表示这次录像还没有命中
    std::string last_hit_plate;
    std::string last_hit_reason;
    std::string last_hit_time;
    std::string camera_status = "ok";
    std::string preview_status = "disabled";  // disabled / ok / unavailable，ai_status 相同
    std::string ai_status = "disabled";
    std::uint32_t ai_interval = 0;  // 现在每隔几帧检测一次，0 表示没有运行 AI
    std::string ai_slow_reason;     // 检测频率降低的原因，空表示没有降低，见 AiRateController
    std::string audio_status = "disabled";
    std::string rtsp_status = "disabled";

    std::string capture_started_at;
    std::int64_t recording_elapsed_ms = 0;
    std::int64_t startup_latency_ms = 0;
    std::int64_t preroll_ms = 0;  // 录像开头有多少来自预录

    std::string record_profile = "unknown";
    std::uint32_t video_width = 0;
    std::uint32_t video_height = 0;
    std::uint32_t video_fps = 0;
    std::uint32_t preview_width = 0;
    std::uint32_t preview_height = 0;
    std::uint32_t preview_fps = 0;

    std::uint32_t actual_capture_width = 0;
    std::uint32_t actual_capture_height = 0;
    double actual_capture_fps = 0.0;
    std::string actual_pixfmt = "unknown";
    std::string fps_mismatch_warning;
    std::string time_warning;  // 开始录像时系统时间明显不对，见 ClockCheck；空表示没有发现问题

    bool audio_enabled = false;
    std::string container = "h264";
    std::uint64_t encoder_input_frames = 0;
    std::uint64_t encoder_output_frames = 0;
    double encoder_callback_max_ms = 0.0;
    std::uint64_t encoder_callback_over_20ms = 0;
    std::uint64_t encoder_callback_over_100ms = 0;
    std::uint64_t encoder_callback_over_500ms = 0;
    double writer_write_max_ms = 0.0;
    std::uint64_t writer_write_over_100ms = 0;

    std::string toJson() const;
    // 先写临时文件再改名，读取方不会看到写了一半的内容
    bool writeTo(const std::string &path) const;
};

// 各温度传感器中的最高值，读不到时返回 -1
double highestTemperatureC();

// 需要时创建文件所在的目录
bool ensureParentDir(const std::string &path);

}  // namespace nodes

#endif
