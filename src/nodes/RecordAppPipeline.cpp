#include "nodes/RecordAppPipeline.hpp"

#include "nodes/AiInferNode.hpp"
#include "nodes/AiRateController.hpp"
#include "nodes/AiResultSink.hpp"
#include "nodes/ClockCheck.hpp"
#include "nodes/Env.hpp"
#include "nodes/FramePool.hpp"
#include "nodes/FrameWorker.hpp"
#include "nodes/PlateMonitor.hpp"
#include "nodes/PreviewNode.hpp"
#include "nodes/RecordOutput.hpp"
#include "nodes/RuntimeStatus.hpp"
#include "nodes/StageProfiler.hpp"
#include "nodes/StorageCleaner.hpp"
#include "nodes/VideoEncoderNode.hpp"
#include "nodes/VideoPreprocessNode.hpp"
#include "nodes/VideoSourceNode.hpp"
#include "nodes/WallClock.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <future>
#include <memory>
#include <string>

extern "C" {
#include "min_demo/demo_pipeline.h"
#include "min_demo/v4l2_capture.h"
}

namespace nodes {

namespace {

volatile std::sig_atomic_t g_stop_requested = 0;

void onSignal(int)
{
    g_stop_requested = 1;
}

// 控制脚本启动录像的时刻，用来计算启动耗时。没有时返回 0。
std::int64_t controlStartedAtMs()
{
    return std::strtoll(envString("RECORD_APP_STARTED_AT_MS").c_str(), nullptr, 10);
}

// 大于 0 时先待机预录，由 record_app_control.sh standby 设置
std::uint32_t prerollSeconds()
{
    return std::min(envUint("RECORD_APP_PREROLL_SEC", 0U), 30U);
}

// 由 MP4 路径得到同目录的其他文件名：a.mp4 -> a<suffix>
std::string siblingPath(const DemoPipelineConfig &config, const std::string &suffix)
{
    const std::string path = config.mp4_output_path[0] ? config.mp4_output_path : config.output_path;
    const std::size_t dot = path.rfind(".mp4");
    return (dot == std::string::npos ? path : path.substr(0U, dot)) + suffix;
}

// 由配置文件和环境变量决定有哪些输出。
// live_mux：由运行脚本启用，录制带音频的 MP4，可同时推流；否则按配置文件只录视频。
RecordOutputConfig makeOutputConfig(const DemoPipelineConfig &config, bool live_mux)
{
    RecordOutputConfig output;
    output.ffmpeg = envString("RECORD_APP_FFMPEG", config.mp4_mux_tool[0] ? config.mp4_mux_tool : "ffmpeg");
    output.codec = config.codec == MPP_ENCODER_CODEC_H265 ? media::VideoCodec::H265 : media::VideoCodec::H264;
    output.bitrate = config.bitrate;

    if (!live_mux) {
        output.mp4_path = config.enable_mp4_mux ? config.mp4_output_path : "";
        output.raw_path = config.keep_raw_h264 || !config.enable_mp4_mux ? config.output_path : "";
        return output;
    }

    output.mp4_path = envString("RECORD_APP_LIVE_MUX_OUTPUT", siblingPath(config, "_record_app_live_mux.mp4"));
    output.preroll_seconds = prerollSeconds();
    if (output.preroll_seconds > 0U) {
        output.mp4_path.clear();  // 开始录像时才知道
    }
    output.segment_seconds = envUint("RECORD_APP_SEGMENT_SEC", 180U);
    output.sync_interval_ms = static_cast<int>(std::min(envUint("RECORD_APP_SYNC_MS", 1000U), 60000U));
    output.rtsp_url = envString("RECORD_APP_RTSP_URL");
    output.audio_enabled = !envEnabled("RECORD_APP_DISABLE_AUDIO");
    output.audio.ffmpeg = output.ffmpeg;
    output.audio.device = envString("AUDIO_DEVICE", output.audio.device);
    output.audio.bitrate = envString("AUDIO_BITRATE", output.audio.bitrate);
    output.audio.sample_rate = envUint("AUDIO_RATE", output.audio.sample_rate);
    output.audio.channels = envUint("AUDIO_CHANNELS", output.audio.channels);
    output.audio.period_time_us = envUint("AUDIO_PERIOD_TIME_US", output.audio.period_time_us);
    output.audio.buffer_time_us = envUint("AUDIO_BUFFER_TIME_US", output.audio.buffer_time_us);
    output.audio.avail_min_us = envUint("AUDIO_AVAIL_MIN_US", output.audio.avail_min_us);
    output.audio.offset_ms = envInt("AUDIO_OFFSET_MS", output.audio.offset_ms, 2000);
    return output;
}

PreprocessConfig makePreprocessConfig(const DemoPipelineConfig &config)
{
    PreprocessConfig preprocess;
    preprocess.transform_enable = config.rga_enable != 0;
    preprocess.transform.output_width = static_cast<std::int32_t>(config.rga_output_width);
    preprocess.transform.output_height = static_cast<std::int32_t>(config.rga_output_height);
    preprocess.transform.crop_enable = config.rga_crop_enable;
    preprocess.transform.crop_x = config.rga_crop_x;
    preprocess.transform.crop_y = config.rga_crop_y;
    preprocess.transform.crop_width = config.rga_crop_w;
    preprocess.transform.crop_height = config.rga_crop_h;
    preprocess.transform.rotate = config.rga_rotate;
    preprocess.osd.enable = config.osd_enable;
    preprocess.osd.show_timestamp = config.osd_show_timestamp;
    preprocess.osd.show_device_id = config.osd_show_device_id;
    preprocess.osd.show_rec = config.osd_show_rec;
    std::snprintf(preprocess.osd.device_id, sizeof(preprocess.osd.device_id), "%s", config.osd_device_id);
    preprocess.osd.pos_x = config.osd_pos_x;
    preprocess.osd.pos_y = config.osd_pos_y;
    preprocess.osd.scale = config.osd_scale;
    return preprocess;
}

PlateMonitorConfig makePlateMonitorConfig()
{
    PlateMonitorConfig plates;
    plates.voter.window_ms = std::max(1U, envUint("RECORD_APP_PLATE_WINDOW_MS", 5000U));
    plates.voter.min_votes = std::max(1U, envUint("RECORD_APP_PLATE_MIN_VOTES", 3U));
    plates.voter.min_score = static_cast<float>(std::min(envUint("RECORD_APP_PLATE_MIN_SCORE", 80U), 100U)) / 100.0F;
    plates.voter.repeat_ms = std::int64_t{envUint("RECORD_APP_PLATE_REPEAT_SEC", 60U)} * 1000;
    plates.watchlist_path = envString("RECORD_APP_PLATE_WATCHLIST");
    plates.mark_script = envString("RECORD_APP_MARK_SCRIPT");
    return plates;
}

AiRateConfig makeAiRateConfig(std::uint32_t fps, bool plates_enabled)
{
    AiRateConfig rate;
    rate.enabled = envUint("RECORD_APP_AI_ADAPTIVE", 1U) != 0U;
    rate.base_interval = std::max(1U, envUint("RECORD_APP_AI_INTERVAL", 1U));
    rate.max_interval = envUint("RECORD_APP_AI_MAX_INTERVAL", fps / 2U);  // 默认最慢每秒检测 2 次
    rate.hot_c = envUint("RECORD_APP_AI_HOT_C", 80U);
    rate.cool_c = envUint("RECORD_APP_AI_COOL_C", 72U);
    if (plates_enabled) {
        const PlateVoterConfig voter = makePlateMonitorConfig().voter;
        rate.max_interval =
            std::min(rate.max_interval, AiRateController::maxIntervalForVotes(fps, voter.window_ms, voter.min_votes));
    }
    return rate;
}

PreviewConfig makePreviewConfig(const DemoPipelineConfig &config)
{
    PreviewConfig preview;
    preview.server.bind = config.preview_bind[0] ? config.preview_bind : "0.0.0.0";
    preview.server.port = config.preview_port;
    preview.width = config.preview_width;
    preview.height = config.preview_height;
    preview.max_fps = config.preview_fps;
    preview.jpeg_quality = config.preview_jpeg_quality;
    preview.show_fps = config.show_fps_overlay != 0;
    preview.show_fps_on_right = std::strcmp(config.fps_overlay_position, "top-right") == 0;
    preview.fps_interval_ms = config.fps_overlay_interval_ms;
    preview.font_scale = config.fps_overlay_font_scale;
    return preview;
}

// 统计实际采集帧率
struct CaptureStats {
    std::uint64_t frames = 0;
    std::int64_t first_ms = 0;
    std::int64_t last_ms = 0;

    void record(std::int64_t now_ms)
    {
        first_ms = frames == 0U ? now_ms : first_ms;
        last_ms = now_ms;
        ++frames;
    }

    double seconds() const { return static_cast<double>(last_ms - first_ms) / 1000.0; }
    double fps() const { return seconds() > 0.0 ? static_cast<double>(frames - 1U) / seconds() : 0.0; }

    // 按要求的帧率估算少采了多少帧
    std::uint64_t deficit(std::uint32_t requested_fps) const
    {
        const auto expected = static_cast<std::uint64_t>(std::llround(seconds() * requested_fps)) + 1U;
        return frames > 0U && expected > frames ? expected - frames : 0U;
    }
};

constexpr std::uint32_t kMaxAiFailures = 10;  // AI 连续失败这么多帧就关闭
constexpr int kBranchStopTimeoutMs = 3000;    // 录像保存完后，预览和 AI 各最多再等这么久

// 录像程序主流程：
//
//   摄像头 -> 预处理 -> 共用画面 --+--> 录像分支：编码 -> RecordOutput（MP4、裸码流、推流）
//        （主线程）              +--> 预览分支：JPEG -> HTTP
//                                +--> AI 分支：检测 -> JSONL；识别车牌时 -> 去重、比对名单 -> 车牌记录
//
// 本地录像优先：摄像头、编码器和录像文件出错才算失败，预览和 AI 出错只关闭它们自己。
// 仅预览模式（Qt 空闲时使用）没有录像和 AI 分支，这时预览出错就算失败。
class RecordApp {
public:
    explicit RecordApp(const DemoPipelineConfig &config);
    int run();

private:
    bool openCamera();
    bool openEncoder();
    bool openPreview();
    bool openAi();
    bool openOutput();
    void startCleaner(const std::string &mp4_path);
    void startClockCheck(const std::string &mp4_path);
    void readClockCheck(bool wait);
    bool beginIfRequested();
    void adjustAiRate(std::int64_t now_ms);
    void markStarted(std::int64_t preroll_ms);
    bool captureFrames();
    bool requiredBranchFailed() const;
    bool finish(bool ok);

    void updateStatus(const char *state, const char *startup_state, const char *message);

    const DemoPipelineConfig config_;
    const bool preview_only_ = envEnabled("RECORD_APP_PREVIEW_ONLY");
    const bool live_mux_ = !preview_only_ && (envEnabled("RECORD_APP_LIVE_MUX") || envEnabled("RECORD_APP_RTSP_ENABLE") ||
                                              envEnabled("RECORD_APP_RTSP_URL"));
    const bool ai_strict_ = envEnabled("RECORD_APP_AI_STRICT");  // 验证 AI 时使用：AI 出错就停止
    const std::string status_path_ = envString("RECORD_APP_STATUS_PATH");
    const std::string active_path_ = envString("RECORD_APP_ACTIVE_FILE");  // 待机时，这个文件出现就开始录像，内容是录像路径
    bool standby_ = live_mux_ && prerollSeconds() > 0U;

    FramePool pool_;  // 放在编码器前面：编码器先关闭，硬件不再读取画面后才释放内存
    VideoSourceNode source_;
    VideoPreprocessNode preprocess_;
    VideoEncoderNode encoder_;
    PreviewNode preview_;
    AiInferNode ai_;
    AiResultSink ai_results_;
    PlateMonitor plates_;
    const bool plates_enabled_ = !envString("RECORD_APP_AI_PLATE_MODEL").empty();
    AiRateController ai_rate_;       // 每隔几帧检测一次
    std::uint64_t ai_sent_ = 0;      // 送给 AI 的帧数
    std::uint32_t next_ai_frame_ = 0;
    std::uint32_t ai_failures_ = 0;  // 连续失败次数
    RecordOutput output_;
    StorageCleaner cleaner_;
    std::future<std::string> clock_check_;
    StageProfiler profiler_;
    CaptureStats capture_stats_;
    RuntimeStatus status_;
    media::MediaFrame format_;  // 预处理之后的画面格式
    std::int64_t capture_started_ms_ = 0;

    // 放在最后：分支线程会用到上面的成员，必须最先析构
    FrameWorker record_branch_{"record", envUint("RECORD_APP_RECORD_QUEUE_CAPACITY", 4U), FrameWorker::WhenFull::Wait};
    FrameWorker preview_branch_{"preview", envUint("RECORD_APP_PREVIEW_QUEUE_CAPACITY", 2U), FrameWorker::WhenFull::DropOldest};
    FrameWorker ai_branch_{"ai", envUint("RECORD_APP_AI_QUEUE_CAPACITY", 1U), FrameWorker::WhenFull::DropOldest};
    bool preview_opened_ = false;
    bool ai_opened_ = false;
};

RecordApp::RecordApp(const DemoPipelineConfig &config) : config_(config)
{
    status_.last_record_result = preview_only_ || standby_ ? "none" : "running";
    status_.record_path = envString("RECORD_APP_LIVE_MUX_OUTPUT",
                                    config.enable_mp4_mux && config.mp4_output_path[0] ? config.mp4_output_path : config.output_path);
    if (standby_) {
        status_.record_path.clear();
    }
    status_.audio_enabled = live_mux_ && !envEnabled("RECORD_APP_DISABLE_AUDIO");
    status_.container = live_mux_ || config.enable_mp4_mux ? "mp4" : mpp_encoder_codec_name(config.codec);
    status_.restart_count = envUint("RECORD_APP_RESTARTS", 0U);  // 由 record_app_control.sh 设置
    status_.record_profile = envString("RECORD_APP_RECORD_PROFILE", "unknown");
    status_.video_width = envUint("RECORD_APP_VIDEO_WIDTH", config.width);
    status_.video_height = envUint("RECORD_APP_VIDEO_HEIGHT", config.height);
    status_.video_fps = envUint("RECORD_APP_VIDEO_FPS", config.fps);
    status_.preview_width = envUint("RECORD_APP_PREVIEW_WIDTH", config.preview_width);
    status_.preview_height = envUint("RECORD_APP_PREVIEW_HEIGHT", config.preview_height);
    status_.preview_fps = envUint("RECORD_APP_PREVIEW_FPS", config.preview_fps);
}

int RecordApp::run()
{
    profiler_.openFromEnv();
    bool ok = openCamera();
    if (ok && preview_only_) {
        ok = openPreview();
    } else if (ok) {
        ok = openEncoder();
        if (ok && !openPreview()) {
            std::fprintf(stderr, "record_app: preview unavailable, recording continues\n");
        }
        if (ok && !openAi()) {
            std::fprintf(stderr, "record_app: ai unavailable, recording %s\n", ai_strict_ ? "aborted" : "continues");
            ok = !ai_strict_;
        }
        // 最后才打开输出：麦克风从这里开始录音，之后要尽快送入画面
        ok = ok && openOutput();
    }
    ok = ok && captureFrames();
    return finish(ok) ? 0 : 1;
}

bool RecordApp::openCamera()
{
    if (!source_.open(config_)) {
        status_.camera_status = "unavailable";
        return false;
    }

    const V4L2Capture &capture = source_.capture();
    status_.actual_capture_width = capture.width;
    status_.actual_capture_height = capture.height;
    status_.actual_pixfmt = v4l2_capture_pixfmt_name(capture.pixfmt);
    std::printf("record_app: requested_capture=%s %ux%u %s@%u\n", config_.capture_device, config_.width, config_.height,
                v4l2_capture_pixfmt_name(config_.pixfmt), config_.fps);
    std::printf("record_app: accepted_capture=%s %ux%u %s bytesperline=%u sizeimage=%zu\n", config_.capture_device,
                capture.width, capture.height, v4l2_capture_pixfmt_name(capture.pixfmt), capture.bytesperline,
                capture.sizeimage);
    updateStatus("starting", "camera_opened", "摄像头已打开");

    if (!preprocess_.open(makePreprocessConfig(config_), source_.format())) {
        std::perror("VideoPreprocessNode::open");
        return false;
    }
    format_ = preprocess_.format();
    std::printf("record_app: preprocess output=%ux%u %s scaler=%s osd=%s\n", format_.width, format_.height,
                v4l2_capture_pixfmt_name(format_.format), preprocess_.scaler(), config_.osd_enable ? "on" : "off");
    return true;
}

bool RecordApp::openEncoder()
{
    if (!encoder_.open(config_, format_)) {
        return false;
    }
    // RGA 往这种内存里写还没有在板子上验证过，用到 RGA 时仍然复制
    std::shared_ptr<FrameMemory> memory;
    if (envUint("RECORD_APP_DIRECT_ENCODE", 1U) != 0U && std::strcmp(preprocess_.scaler(), "rga") != 0) {
        memory = encoder_.frameMemory();
    }
    std::printf("record_app: encoder input=%s\n", memory ? "direct" : "copy");
    pool_.setMemory(std::move(memory));
    updateStatus("starting", "encoder_ready", "编码器已就绪");
    return true;
}

bool RecordApp::openPreview()
{
    if (!config_.preview_enable) {
        return true;
    }
    status_.preview_status = "unavailable";
    if (!preview_.open(makePreviewConfig(config_), format_)) {
        std::fprintf(stderr, "preview: cannot open on %s:%d: %s\n", config_.preview_bind, config_.preview_port,
                     std::strerror(errno));
        return false;
    }

    preview_opened_ = true;
    preview_branch_.start([this](const media::MediaFrame &frame, bool) {
        const std::int64_t start_ms = StageProfiler::nowMs();
        if (!preview_.process(frame)) {
            std::perror("PreviewNode::process");
            preview_.close();
            return false;
        }
        profiler_.recordStage("preview", start_ms, StageProfiler::nowMs());
        return true;
    });
    return true;
}

bool RecordApp::openAi()
{
    if (!envEnabled("RECORD_APP_AI_ENABLE")) {
        return true;
    }
    status_.ai_status = "unavailable";
    if (!ai_.open(envString("RECORD_APP_AI_MODEL"), format_, envString("RECORD_APP_AI_PLATE_MODEL"))) {
        std::fprintf(stderr, "ai: %s\n", ai_.error().c_str());
        return false;
    }
    if (!ai_results_.open(envString("RECORD_APP_AI_RESULT_PATH", siblingPath(config_, "_ai_results.jsonl")))) {
        std::perror("AiResultSink::open");
        return false;
    }

    if (plates_enabled_) {
        plates_.open(makePlateMonitorConfig());
    }
    ai_opened_ = true;
    ai_rate_ = AiRateController(makeAiRateConfig(config_.fps, plates_enabled_));
    status_.ai_result_path = ai_results_.path();
    ai_branch_.start([this](const media::MediaFrame &frame, bool) {
        const std::int64_t start_ms = StageProfiler::nowMs();
        AiResult result;
        if (!ai_.infer(frame, result)) {
            // 偶尔一帧失败可以跳过；连续失败说明 NPU 已经不可用，关闭 AI，录像继续
            std::fprintf(stderr, "ai: frame %llu failed: %s\n", static_cast<unsigned long long>(frame.seq),
                         ai_.error().c_str());
            return !ai_strict_ && ++ai_failures_ < kMaxAiFailures;
        }
        ai_failures_ = 0;
        if (!ai_results_.write(result)) {
            std::fprintf(stderr, "ai: cannot write %s\n", ai_results_.path().c_str());
            return false;
        }
        if (plates_enabled_) {
            if (plates_.process(frame.time_us, result.detections, output_.recordStartUs(), output_.syncStats().files)) {
                preview_.setPlates(plates_.recentJson());
            }
        }
        profiler_.recordStage("ai", start_ms, StageProfiler::nowMs());
        return true;
    });
    return true;
}

bool RecordApp::openOutput()
{
    const auto write_packet = [this](const media::EncodedVideoPacket &packet) { return output_.writeVideo(packet); };

    if (envEnabled("RECORD_APP_RTSP_ENABLE") && !envEnabled("RECORD_APP_RTSP_URL")) {
        std::fprintf(stderr, "record_app: RECORD_APP_RTSP_ENABLE=1 requires RECORD_APP_RTSP_URL\n");
        return false;
    }
    if (!output_.open(makeOutputConfig(config_, live_mux_)) || !encoder_.writeHeaders(write_packet)) {
        return false;
    }
    status_.record_path = output_.recordPath();
    status_.rtsp_url = output_.rtspUrl();
    if (standby_) {
        std::printf("record_app: standby, keeping last %u seconds in memory\n", prerollSeconds());
    } else {
        const std::string mp4_path = makeOutputConfig(config_, live_mux_).mp4_path;
        if (live_mux_) {
            startCleaner(mp4_path);
            startClockCheck(mp4_path);
        }
        if (ai_opened_ && plates_enabled_) {
            plates_.beginRecording(mp4_path.empty() ? siblingPath(config_, ".mp4") : mp4_path);
        }
        std::printf("record_app: recording to %s, codec=%s\n", output_.recordPath().c_str(),
                    mpp_encoder_codec_name(config_.codec));
    }

    record_branch_.start([this, write_packet](const media::MediaFrame &frame, bool is_last) {
        const std::int64_t start_ms = StageProfiler::nowMs();
        if (!encoder_.encode(frame, is_last, write_packet)) {
            std::perror("VideoEncoderNode::encode");
            return false;
        }
        profiler_.recordStage("encode", start_ms, StageProfiler::nowMs());
        return true;
    });
    return true;
}

void RecordApp::startCleaner(const std::string &mp4_path)
{
    StorageCleanerConfig cleaner;
    cleaner.mp4_path = mp4_path;
    cleaner.min_free_bytes = std::uint64_t{envUint("RECORD_APP_LOOP_MIN_FREE_MB", 0U)} * 1024U * 1024U;
    cleaner_.start(cleaner);
}

// 录像多时查看整个目录需要一些时间，所以在后台进行，不推迟录像
void RecordApp::startClockCheck(const std::string &mp4_path)
{
    const std::size_t slash = mp4_path.rfind('/');
    const std::string folder = slash == std::string::npos ? "." : mp4_path.substr(0U, slash + 1U);
    clock_check_ = std::async(std::launch::async, [folder, now_ms = wallNowMs()]() { return clockWarning(folder, now_ms); });
}

void RecordApp::readClockCheck(bool wait)
{
    if (!clock_check_.valid() ||
        (!wait && clock_check_.wait_for(std::chrono::seconds(0)) != std::future_status::ready)) {
        return;
    }
    status_.time_warning = clock_check_.get();
    if (!status_.time_warning.empty()) {
        std::fprintf(stderr, "record_app: warning: system time looks wrong: %s\n", status_.time_warning.c_str());
    }
}

// 待机时每帧检查一次。返回 false 表示要求开始录像，但没能开始
bool RecordApp::beginIfRequested()
{
    std::ifstream file(active_path_);
    std::string path;
    if (!standby_ || !std::getline(file, path) || path.empty()) {
        return true;
    }
    standby_ = false;
    status_.last_record_result = "running";
    if (!output_.begin(path)) {
        std::fprintf(stderr, "record_app: cannot start recording to %s\n", path.c_str());
        return false;
    }
    status_.record_path = output_.recordPath();
    startCleaner(path);
    startClockCheck(path);
    if (ai_opened_ && plates_enabled_) {
        plates_.beginRecording(path);
    }
    markStarted(output_.prerollMs());
    std::printf("record_app: recording to %s, codec=%s preroll_ms=%lld\n", output_.recordPath().c_str(),
                mpp_encoder_codec_name(config_.codec), static_cast<long long>(output_.prerollMs()));
    return true;
}

// 录像从现在往前 preroll_ms 开始
void RecordApp::markStarted(std::int64_t preroll_ms)
{
    capture_started_ms_ = wallNowMs() - preroll_ms;
    status_.recording_active = true;
    status_.capture_started_at = isoTime(capture_started_ms_);
    status_.preroll_ms = preroll_ms;
}

// 大约每秒一次。板子太热或处理不过来时少检测几帧，把资源留给录像
void RecordApp::adjustAiRate(std::int64_t now_ms)
{
    if (!ai_opened_ || standby_) {
        return;
    }
    AiRateController::Sample sample;
    sample.time_ms = now_ms;
    sample.temperature_c = highestTemperatureC();
    sample.ai_sent = ai_sent_;
    sample.ai_dropped = ai_branch_.stats().dropped;
    sample.record_waits = record_branch_.stats().waits;
    const std::uint32_t before = ai_rate_.interval();
    if (ai_rate_.update(sample)) {
        std::printf("record_app: ai interval %u -> %u reason=%s temperature_c=%.1f\n", before, ai_rate_.interval(),
                    ai_rate_.reason()[0] ? ai_rate_.reason() : "recovered", sample.temperature_c);
    }
}

bool RecordApp::requiredBranchFailed() const
{
    return record_branch_.failed() || (preview_only_ && preview_branch_.failed()) || (ai_strict_ && ai_branch_.failed());
}

// 采集循环，运行在主线程。正常结束或收到停止信号时返回 true。
bool RecordApp::captureFrames()
{
    const std::uint32_t limit = preview_only_ || standby_ ? 0U : config_.frame_count;  // 0 表示一直录
    const std::int64_t control_started_ms = controlStartedAtMs();
    std::int64_t last_status_ms = 0;

    for (std::uint32_t i = 0; limit == 0U || i < limit; ++i) {
        media::MediaFrame raw;

        if (g_stop_requested) {
            return true;
        }
        if (requiredBranchFailed()) {
            return false;
        }
        const bool was_standby = standby_;
        if (!beginIfRequested()) {
            return false;
        }

        profiler_.beginFrame();
        const std::int64_t read_ms = StageProfiler::nowMs();
        // 画面最后要写到共用的内存里。不用转换时，从摄像头直接读到那里，省去一次整帧拷贝
        const std::shared_ptr<PooledFrame> frame = pool_.acquire(std::max(source_.format().size, format_.size));
        if (!frame) {
            std::perror("FramePool::acquire");
            return false;
        }
        if (!source_.read(raw, preprocess_.inPlace() ? frame->data() : nullptr)) {
            if (g_stop_requested) {
                return true;
            }
            std::perror("VideoSourceNode::read");
            return false;
        }
        const std::int64_t preprocess_ms = StageProfiler::nowMs();
        profiler_.recordStage("read", read_ms, preprocess_ms);
        capture_stats_.record(preprocess_ms);

        if (!preprocess_.process(raw, frame->info, frame->data())) {
            std::perror("VideoPreprocessNode::process");
            return false;
        }
        const std::int64_t sync_ms = StageProfiler::nowMs();
        profiler_.recordStage("preprocess", preprocess_ms, sync_ms);
        frame->endWrite();
        const std::int64_t fanout_ms = StageProfiler::nowMs();
        profiler_.recordStage("sync", sync_ms, fanout_ms);

        frame->is_last = i + 1U == limit;
        if (!preview_only_ && !record_branch_.push(frame)) {
            return false;
        }
        if (preview_opened_) {
            preview_branch_.push(frame);
        }
        if (ai_opened_ && !standby_ && i >= next_ai_frame_) {
            next_ai_frame_ = i + ai_rate_.interval();
            ai_sent_ += ai_branch_.push(frame) ? 1U : 0U;
        }
        const std::int64_t now_ms = StageProfiler::nowMs();
        profiler_.recordStage("fanout", fanout_ms, now_ms);
        profiler_.endFrame();

        if (i == 0U && !preview_only_ && !was_standby) {
            markStarted(0);
            status_.startup_latency_ms =
                control_started_ms > 0 ? std::max<std::int64_t>(0, capture_started_ms_ - control_started_ms) : 0;
        }
        if (i == 0U || was_standby != standby_ || now_ms - last_status_ms >= 1000) {
            adjustAiRate(now_ms);
            updateStatus("running", "capturing",
                         preview_only_ ? "空闲预览中" : standby_ ? "待机中，正在预录" : "录像中");
            last_status_ms = now_ms;
        }
    }
    return true;
}

// 收尾：各分支处理完剩余的帧，再等录像文件封装完成。
// 摄像头中途出错也走这里，已经录到的内容仍然保存。
bool RecordApp::finish(bool ok)
{
    status_.recording_active = false;
    updateStatus("stopping", "stopping", preview_only_ ? "正在停止预览" : "正在停止并保存");

    record_branch_.finish();
    ok = ok && !requiredBranchFailed();

    std::printf("record_app: capture_summary frames=%llu requested_fps=%u actual_capture_fps=%.2f estimated_frame_deficit=%llu mismatch=%s\n",
                static_cast<unsigned long long>(capture_stats_.frames), config_.fps, capture_stats_.fps(),
                static_cast<unsigned long long>(capture_stats_.deficit(config_.fps)),
                status_.fps_mismatch_warning.empty() ? "none" : status_.fps_mismatch_warning.c_str());

    if (!preview_only_) {
        const VideoEncoderNode::Stats &encoder = encoder_.stats();
        status_.encoder_input_frames = capture_stats_.frames;
        status_.encoder_output_frames = encoder.frames;
        status_.encoder_callback_max_ms = encoder.callback_max_ms;
        status_.encoder_callback_over_20ms = encoder.callback_over_20ms;
        status_.encoder_callback_over_100ms = encoder.callback_over_100ms;
        status_.encoder_callback_over_500ms = encoder.callback_over_500ms;
        std::printf("record_app: encoder_summary input_frames=%llu output_frames=%llu callback_max_ms=%.2f callback_over_20ms=%llu callback_over_100ms=%llu callback_over_500ms=%llu direct_frames=%llu\n",
                    static_cast<unsigned long long>(capture_stats_.frames), static_cast<unsigned long long>(encoder.frames),
                    encoder.callback_max_ms, static_cast<unsigned long long>(encoder.callback_over_20ms),
                    static_cast<unsigned long long>(encoder.callback_over_100ms),
                    static_cast<unsigned long long>(encoder.callback_over_500ms),
                    static_cast<unsigned long long>(encoder.direct_frames));

        // recordPath 为空说明还没走到打开输出这一步
        if (!output_.finish() && !output_.recordPath().empty()) {
            std::fprintf(stderr, "record_app: local recording is incomplete: %s\n", status_.record_path.c_str());
            ok = false;
        }
        cleaner_.finish();
        const StorageCleaner::Stats storage = cleaner_.stats();
        if (storage.deleted_files > 0U || storage.full) {
            std::printf("record_app: storage_summary deleted_files=%llu deleted_bytes=%llu full=%d\n",
                        static_cast<unsigned long long>(storage.deleted_files),
                        static_cast<unsigned long long>(storage.deleted_bytes), storage.full ? 1 : 0);
        }
        const DiskSyncer::Stats sync = output_.syncStats();
        std::printf("record_app: sync_summary files=%u syncs=%llu errors=%llu max_ms=%.2f\n", sync.files,
                    static_cast<unsigned long long>(sync.syncs), static_cast<unsigned long long>(sync.errors), sync.max_ms);
        const PacketWriter::Stats writer = output_.writerStats();
        status_.writer_write_max_ms = writer.write_max_ms;
        status_.writer_write_over_100ms = writer.write_over_100ms;
        std::printf("record_app: writer_summary bytes=%llu packets=%llu write_avg_ms=%.2f write_max_ms=%.2f write_over_100ms=%llu max_queued_bytes=%zu\n",
                    static_cast<unsigned long long>(writer.bytes), static_cast<unsigned long long>(writer.packets),
                    writer.packets > 0U ? writer.write_total_ms / static_cast<double>(writer.packets) : 0.0,
                    writer.write_max_ms, static_cast<unsigned long long>(writer.write_over_100ms), writer.max_queued_bytes);
        if (ok && !standby_) {
            std::printf("record_app: output path: %s\n", output_.recordPath().c_str());
        }
    }
    // 录像保存完才等预览和 AI：它们就算卡住，也不会耽误保存
    preview_branch_.finish(kBranchStopTimeoutMs);
    ai_branch_.finish(kBranchStopTimeoutMs);
    const bool preview_stuck = preview_branch_.stuck();
    const bool ai_stuck = ai_branch_.stuck();
    ok = ok && !requiredBranchFailed();
    if (!ai_stuck && ai_.stats().frames > 0U) {
        const AiInferNode::Stats &ai = ai_.stats();
        const auto frames = static_cast<double>(ai.frames);
        std::printf("record_app: ai_summary frames=%llu prepare_avg_ms=%.2f npu_avg_ms=%.2f decode_avg_ms=%.2f\n",
                    static_cast<unsigned long long>(ai.frames), ai.prepare_ms / frames, ai.npu_ms / frames,
                    ai.decode_ms / frames);
        if (ai.plates > 0U) {
            std::printf("record_app: plate_summary plates=%llu read_avg_ms=%.2f\n", static_cast<unsigned long long>(ai.plates),
                        ai.read_ms / static_cast<double>(ai.plates));
        }
    }
    if (!ai_stuck && ai_opened_ && plates_enabled_) {
        plates_.finish(output_.syncStats().files);
        const PlateMonitor::Stats &plates = plates_.stats();
        std::printf("record_app: vehicle_summary readings=%llu vehicles=%llu hits=%llu marks=%llu\n",
                    static_cast<unsigned long long>(plates.readings), static_cast<unsigned long long>(plates.vehicles),
                    static_cast<unsigned long long>(plates.hits), static_cast<unsigned long long>(plates.marks));
    }
    for (const FrameWorker *branch : {&record_branch_, &preview_branch_, &ai_branch_}) {
        const FrameWorker::Stats stats = branch->stats();
        if (stats.max_depth > 0U) {
            std::printf("record_app: %s dropped frames=%llu processed=%llu max_queue=%zu max_wait_ms=%.1f\n",
                        branch->name().c_str(), static_cast<unsigned long long>(stats.dropped),
                        static_cast<unsigned long long>(stats.processed), stats.max_depth, stats.max_wait_ms);
        }
    }
    if (!preview_stuck) {
        preview_.close();
    }

    if (ok) {
        status_.last_record_result = preview_only_ || standby_ ? "none" : g_stop_requested ? "stopped" : "completed";
        updateStatus("stopped", "stopped",
                     preview_only_ ? "空闲预览已停止" : standby_ ? "待机已停止" : g_stop_requested ? "录像已停止并保存" : "录像完成");
    } else {
        status_.last_record_result = "failed";
        status_.error_code = preview_only_ ? "PREVIEW_ONLY_FAILED" : "RECORD_APP_FAILED";
        status_.error_message = preview_only_ ? "preview-only 采集或预览失败" : "record_app 采集或封装失败";
        updateStatus("error", "failed", preview_only_ ? "空闲预览失败" : "录像失败");
    }
    if (preview_stuck || ai_stuck) {
        // 卡住的线程还在使用本对象，不能正常析构。录像和状态都已写完，直接结束进程，
        // 否则摄像头一直被占用，下一次录像开始不了
        std::fprintf(stderr, "record_app: %s did not stop in %d ms, exiting without it\n",
                     ai_stuck ? (preview_stuck ? "preview and ai" : "ai") : "preview", kBranchStopTimeoutMs);
        std::fflush(stdout);
        std::_Exit(ok ? 0 : 1);
    }
    return ok;
}

void RecordApp::updateStatus(const char *state, const char *startup_state, const char *message)
{
    const bool preview_running = preview_opened_ && !preview_branch_.failed();

    // 待机时没有在录像，界面和按键程序要按空闲处理
    const bool ended = std::strcmp(state, "stopped") == 0 || std::strcmp(state, "error") == 0;
    readClockCheck(ended);
    status_.state = standby_ && !ended ? "standby" : state;
    status_.startup_state = startup_state;
    status_.last_record_message = message;
    const PlateMonitor::Hit hit = plates_.lastHit();
    status_.last_hit_id = hit.id;
    status_.last_hit_plate = hit.plate;
    status_.last_hit_reason = hit.reason;
    status_.last_hit_time = hit.time;
    if (preview_opened_) {
        status_.preview_status = preview_running ? "ok" : "unavailable";
    }
    status_.preview_url = preview_running ? std::string("http://") + config_.preview_bind + ":" +
                                                std::to_string(preview_.port()) + "/stream.mjpg"
                                          : "";
    if (ai_opened_) {
        status_.ai_status = ai_branch_.failed() ? "unavailable" : "ok";
        status_.ai_interval = ai_branch_.failed() ? 0U : ai_rate_.interval();
        status_.ai_slow_reason = ai_branch_.failed() ? "" : ai_rate_.reason();
    }
    status_.audio_status = output_.audioStatus();
    status_.rtsp_status = output_.rtspStatus();
    status_.segment_count = output_.syncStats().files;
    // 保存完成后不再更新，否则会把保存花的时间也算进录像时长
    if (capture_started_ms_ > 0 && !preview_only_ && !ended) {
        status_.recording_elapsed_ms = std::max<std::int64_t>(0, wallNowMs() - capture_started_ms_);
    }

    const double requested = config_.fps;
    status_.actual_capture_fps = capture_stats_.fps();
    status_.fps_mismatch_warning.clear();
    if (requested > 0.0 && capture_stats_.frames >= 10U &&
        std::fabs(status_.actual_capture_fps - requested) > std::max(2.0, requested * 0.10)) {
        char warning[96];
        std::snprintf(warning, sizeof(warning), "requested_fps=%u actual_capture_fps=%.2f", config_.fps,
                      status_.actual_capture_fps);
        status_.fps_mismatch_warning = warning;
    }

    if (!status_path_.empty() && !status_.writeTo(status_path_)) {
        std::perror("record_app: write status");
    }
}

}  // namespace

int runRecordAppPipeline(const char *config_path)
{
    DemoPipelineConfig config{};

    if (demo_pipeline_load_config(config_path, &config) != 0) {
        return 1;
    }

    g_stop_requested = 0;
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    // 写管道时对端已退出：让 write 返回 EPIPE，而不是结束整个程序
    std::signal(SIGPIPE, SIG_IGN);

    return RecordApp(config).run();
}

}  // namespace nodes
