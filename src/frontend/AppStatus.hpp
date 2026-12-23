#ifndef RECORD_DEVICE_APP_FRONTEND_APP_STATUS_HPP
#define RECORD_DEVICE_APP_FRONTEND_APP_STATUS_HPP

#include <QByteArray>
#include <QString>

namespace frontend {

// 界面关心的录像阶段，由状态文件里的 state、startup_state、recording_active 三个字段推出
enum class Phase {
    Idle,
    Starting,
    Recording,
    Stopping,
    Error,
    Unreadable,  // 状态文件连续读取失败，不知道是否在录像
};

QString phaseText(Phase phase);

// 后端状态文件中界面用到的部分
struct AppStatus {
    Phase phase = Phase::Idle;
    bool standby = false;  // 待机预录：还没有开始录像，phase 是 Idle，但录像程序占用着摄像头
    QString startup_state;
    QString preview_url;
    QString preview_status;
    QString rtsp_status;
    QString ai_status;
    QString ai_result_path;
    QString camera_status;
    QString audio_status;
    QString error_message;
    QString record_profile;
    QString fps_warning;
    QString time_warning;
    int video_width = 0;
    int video_height = 0;
    int video_fps = 0;
    int capture_width = 0;
    int capture_height = 0;
    double capture_fps = 0.0;
    double temperature_c = 0.0;
    qint64 disk_free_bytes = 0;
    qint64 elapsed_ms = 0;
    QString last_result;
    QString last_path;
    QString last_message;
    qint64 last_size_bytes = 0;
    int segment_count = 0;
    QString last_hit_id;  // 最近一次命中名单的车牌。空表示这次录像还没有命中；停止后仍留着上一次的值
    QString last_hit_plate;
    QString last_hit_reason;  // 来自用户的名单，可能很长或带标签，只能按纯文本显示
    QString last_hit_time;

    // 解析失败时返回 false，不修改 status
    static bool parse(const QByteArray &json, AppStatus *status, QString *error);
};

}  // namespace frontend

#endif
