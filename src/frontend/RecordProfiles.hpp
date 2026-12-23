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
    QStringList environment() const;  // 传给录像脚本的环境变量
};

// 录像配置列表和用户的选择
class RecordProfiles {
public:
    // 读取失败或没有可用配置时，使用内置的 1080p30 和 720p30
    void load(const QString &profiles_path, const QString &selected_path);
    // 选择会写入 selected_path，下次启动仍然有效。写入失败时返回 false，选择不变。
    bool select(int index);

    const QVector<RecordProfile> &all() const { return profiles_; }
    int selectedIndex() const { return selected_; }
    const RecordProfile &selected() const { return profiles_.at(selected_); }

private:
    int indexOf(const QString &id) const;

    QVector<RecordProfile> profiles_;
    QString selected_path_;
    int selected_ = 0;
};

}  // namespace frontend

#endif
