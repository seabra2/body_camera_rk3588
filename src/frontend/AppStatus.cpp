#include "AppStatus.hpp"

#include <QJsonDocument>
#include <QJsonObject>

namespace frontend {

namespace {

// 停止优先于录像，录像优先于启动：三个字段不是同时更新的，按这个顺序不会来回跳
Phase derivePhase(const QString &state, const QString &startup, bool recording_active)
{
    if (state == "stopped" || state == "idle" || state == "standby") {  // standby：待机预录，还没有开始录像
        return Phase::Idle;
    }
    if (state != "starting" && state != "running" && state != "recording" && state != "stopping") {
        return Phase::Error;
    }
    if (state == "stopping" || startup == "stopping") {
        return Phase::Stopping;
    }
    return state != "starting" || recording_active ? Phase::Recording : Phase::Starting;
}

}  // namespace

QString phaseText(Phase phase)
{
    switch (phase) {
    case Phase::Idle: return QStringLiteral("空闲");
    case Phase::Starting: return QStringLiteral("启动中");
    case Phase::Recording: return QStringLiteral("录像中");
    case Phase::Stopping: return QStringLiteral("正在保存");
    case Phase::Error: return QStringLiteral("错误");
    case Phase::Unreadable: return QStringLiteral("状态未知");
    }
    return QString();
}

bool AppStatus::parse(const QByteArray &json, AppStatus *status, QString *error)
{
    QJsonParseError parse_error{};
    const QJsonDocument document = QJsonDocument::fromJson(json, &parse_error);
    if (parse_error.error != QJsonParseError::NoError || !document.isObject()) {
        *error = QStringLiteral("状态文件格式错误：%1").arg(parse_error.errorString());
        return false;
    }

    const QJsonObject object = document.object();
    const auto text = [&](const char *key) { return object.value(QLatin1String(key)).toString().trimmed(); };
    const auto number = [&](const char *key) { return object.value(QLatin1String(key)).toDouble(); };
    const auto integer = [&](const char *key) { return static_cast<int>(number(key)); };
    const auto big = [&](const char *key) { return static_cast<qint64>(number(key)); };

    AppStatus s;
    s.startup_state = text("startup_state");
    s.phase = derivePhase(text("state"), s.startup_state, object.value(QLatin1String("recording_active")).toBool());
    s.standby = text("state") == "standby";
    s.preview_url = text("preview_url");
    s.preview_status = text("preview_status");
    s.rtsp_status = text("rtsp_status");
    s.ai_status = text("ai_status");
    s.ai_result_path = text("ai_result_path");
    s.camera_status = text("camera_status");
    s.audio_status = text("audio_status");
    s.error_message = text("error_message");
    s.record_profile = text("record_profile");
    s.fps_warning = text("fps_mismatch_warning");
    s.time_warning = text("time_warning");
    s.video_width = integer("video_width");
    s.video_height = integer("video_height");
    s.video_fps = integer("video_fps");
    s.capture_width = integer("actual_capture_width");
    s.capture_height = integer("actual_capture_height");
    s.capture_fps = number("actual_capture_fps");
    s.temperature_c = number("temperature_c");
    s.disk_free_bytes = big("disk_free_bytes");
    s.elapsed_ms = big("recording_elapsed_ms");
    s.last_result = text("last_record_result");
    s.last_path = text("last_record_path");
    s.last_message = text("last_record_message");
    s.last_size_bytes = big("last_record_size_bytes");
    s.segment_count = integer("segment_count");
    s.last_hit_id = text("last_hit_id");
    s.last_hit_plate = text("last_hit_plate");
    s.last_hit_reason = text("last_hit_reason");
    s.last_hit_time = text("last_hit_time");
    if (s.phase == Phase::Error && s.error_message.isEmpty()) {
        s.error_message = QStringLiteral("后端报告错误，没有说明原因（state=%1）").arg(text("state"));
    }
    *status = s;
    return true;
}

}  // namespace frontend
