#ifndef RECORD_DEVICE_APP_FRONTEND_RECORD_PROFILES_HPP
#define RECORD_DEVICE_APP_FRONTEND_RECORD_PROFILES_HPP

#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

namespace frontend {

QJsonObject readJsonFile(const QString &path);  // 读不出来时返回空对象
bool writeJsonFile(const QString &path, const QJsonObject &object);

struct RecordProfile {
    QJsonObject json;  // 原样保存，空闲预览脚本会读取 selected_record_profile.json
    QString id;
    QString name;

    int value(const char *key) const { return json.value(QLatin1String(key)).toInt(); }
    QString videoText() const;    // 例如 1920x1080@30
    QString previewText() const;
    QString mode() const { return json.value("mode").toString("base"); }  // 控制脚本的模式：base 或 usb
    QString device() const { return json.value("device").toString(); }    // 为空时使用脚本默认的摄像头
    bool isUsb() const { return mode() == "usb"; }
    QStringList environment() const;  // 传给录像脚本的环境变量
};

// 找出已连接的 USB 摄像头，每个对应一项 720p30 配置。
// links_dir 是 /dev/v4l/by-id：里面的链接按厂家和序列号命名，重新插拔或重启后不变，而 /dev/videoN 的编号会变。
// names_dir 是 /sys/class/video4linux，用来取得摄像头的名称。
QVector<RecordProfile> findUsbCameras(const QString &links_dir, const QString &names_dir);

// 录像配置列表和用户的选择
class RecordProfiles {
public:
    // 读取失败或没有可用配置时，使用内置的 1080p30 和 720p30
    void load(const QString &profiles_path, const QString &selected_path);
    // 更新列表中的 USB 摄像头。正在使用的即使已经拔掉也保留，避免悄悄换成别的摄像头
    void setUsbCameras(const QVector<RecordProfile> &cameras);
    // 选择会写入 selected_path，下次启动仍然有效。写入失败时返回 false，选择不变。
    bool select(int index);

    const QVector<RecordProfile> &all() const { return profiles_; }
    int selectedIndex() const { return selected_; }
    const RecordProfile &selected() const { return profiles_.at(selected_); }

private:
    int indexOf(const QString &id, const QString &device = QString()) const;

    QVector<RecordProfile> profiles_;
    QString selected_path_;
    int selected_ = 0;
};

}  // namespace frontend

#endif
