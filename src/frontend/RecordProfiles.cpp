#include "RecordProfiles.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>

namespace frontend {

namespace {

QJsonObject builtinProfile(const QString &id, const QString &name, int width, int height)
{
    return {{"id", id}, {"name", name}, {"video_width", width}, {"video_height", height}, {"video_fps", 30},
            {"preview_width", 640}, {"preview_height", 360}, {"preview_fps", 10}, {"video_bitrate_kbps", 8000},
            {"gop", 30}, {"pixfmt", "NV12"}};
}

QString sizeText(int width, int height, int fps)
{
    return QStringLiteral("%1x%2@%3").arg(width).arg(height).arg(fps);
}

}  // namespace

QJsonObject readJsonFile(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

bool writeJsonFile(const QString &path, const QJsonObject &object)
{
    // 先写临时文件再改名，断电或磁盘满时不会留下半个文件
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(QJsonDocument(object).toJson()) >= 0 && file.commit();
}

QString RecordProfile::videoText() const
{
    return sizeText(value("video_width"), value("video_height"), value("video_fps"));
}

QString RecordProfile::previewText() const
{
    return sizeText(value("preview_width"), value("preview_height"), value("preview_fps"));
}

QStringList RecordProfile::environment() const
{
    static const struct {
        const char *variable;
        const char *key;
    } kNumbers[] = {
        {"RECORD_APP_VIDEO_WIDTH", "video_width"},      {"RECORD_APP_VIDEO_HEIGHT", "video_height"},
        {"RECORD_APP_VIDEO_FPS", "video_fps"},          {"RECORD_APP_VIDEO_BITRATE_KBPS", "video_bitrate_kbps"},
        {"RECORD_APP_VIDEO_GOP", "gop"},                {"RECORD_APP_PREVIEW_WIDTH", "preview_width"},
        {"RECORD_APP_PREVIEW_HEIGHT", "preview_height"}, {"RECORD_APP_PREVIEW_FPS", "preview_fps"},
    };
    QStringList result{QStringLiteral("RECORD_APP_RECORD_PROFILE=") + id,
                       QStringLiteral("RECORD_APP_VIDEO_PIXFMT=") + json.value("pixfmt").toString("NV12")};
    if (!device().isEmpty()) {
        result << QStringLiteral("RECORD_APP_CAPTURE_DEVICE=") + device();
    }
    for (const auto &item : kNumbers) {
        if (value(item.key) > 0) {  // 没有配置的项由脚本使用自己的默认值
            result << QStringLiteral("%1=%2").arg(QLatin1String(item.variable)).arg(value(item.key));
        }
    }
    return result;
}

QVector<RecordProfile> findUsbCameras(const QString &links_dir, const QString &names_dir)
{
    QVector<RecordProfile> cameras;
    // 一个摄像头可能有多个节点，index0 是采集画面的那个
    const QFileInfoList links = QDir(links_dir).entryInfoList({"usb-*-video-index0"}, QDir::Files | QDir::System, QDir::Name);
    for (const QFileInfo &link : links) {
        const QString node = QFileInfo(link.canonicalFilePath()).fileName();  // 例如 video21
        QFile file(names_dir + "/" + node + "/name");
        QString camera = file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()).trimmed() : QString();
        if (camera.isEmpty()) {
            camera = link.fileName().section('-', 1, -3);
        }
        RecordProfile profile;
        profile.json = builtinProfile("usb720p30", QStringLiteral("USB 摄像头 720P 30帧：%1").arg(camera), 1280, 720);
        profile.json["mode"] = "usb";
        profile.json["device"] = link.absoluteFilePath();
        profile.json["pixfmt"] = "MJPEG";
        profile.json["video_bitrate_kbps"] = 4000;  // 与 config/usb_camera_720p.conf 相同
        profile.id = profile.json.value("id").toString();
        profile.name = profile.json.value("name").toString();
        cameras.append(profile);
    }
    return cameras;
}

void RecordProfiles::load(const QString &profiles_path, const QString &selected_path)
{
    const QJsonObject root = readJsonFile(profiles_path);
    QJsonArray items = root.value("profiles").toArray();
    const auto append = [this](const QJsonObject &json) {
        RecordProfile profile;
        profile.json = json;
        profile.id = json.value("id").toString();
        profile.name = json.value("name").toString(profile.id);
        if (json.value("enabled").toBool(true) && !profile.id.isEmpty() && profile.value("video_width") > 0 &&
            profile.value("video_height") > 0 && profile.value("video_fps") > 0) {
            profiles_.append(profile);
        }
    };

    profiles_.clear();
    selected_path_ = selected_path;
    for (const QJsonValue &item : items) {
        append(item.toObject());
    }
    if (profiles_.isEmpty()) {
        append(builtinProfile("1080p30", QStringLiteral("高清 1080P 30帧"), 1920, 1080));
        append(builtinProfile("720p30", QStringLiteral("流畅 720P 30帧"), 1280, 720));
    }

    const QJsonObject saved = readJsonFile(selected_path);
    if (saved.value("mode").toString() == "usb" && !saved.value("device").toString().isEmpty()) {
        append(saved);  // USB 摄像头不在配置文件里，从上次的选择恢复
    }
    selected_ = indexOf(saved.value("id").toString(), saved.value("device").toString());
    if (selected_ < 0) {
        selected_ = qMax(0, indexOf(root.value("default_profile").toString("1080p30")));
    }
}

void RecordProfiles::setUsbCameras(const QVector<RecordProfile> &cameras)
{
    const RecordProfile current = selected();
    QVector<RecordProfile> updated;
    for (const RecordProfile &profile : profiles_) {
        if (!profile.isUsb()) {
            updated.append(profile);
        }
    }
    updated += cameras;
    profiles_ = updated;
    selected_ = indexOf(current.id, current.device());
    if (selected_ < 0) {
        profiles_.append(current);
        selected_ = profiles_.size() - 1;
    }
}

bool RecordProfiles::select(int index)
{
    if (index < 0 || index >= profiles_.size() || !writeJsonFile(selected_path_, profiles_.at(index).json)) {
        return false;
    }
    selected_ = index;
    return true;
}

int RecordProfiles::indexOf(const QString &id, const QString &device) const
{
    for (int i = 0; i < profiles_.size(); ++i) {
        if (profiles_.at(i).id == id && profiles_.at(i).device() == device) {
            return i;
        }
    }
    return -1;
}

}  // namespace frontend
