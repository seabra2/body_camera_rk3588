#ifndef RECORD_DEVICE_APP_FRONTEND_AI_SUMMARY_HPP
#define RECORD_DEVICE_APP_FRONTEND_AI_SUMMARY_HPP

#include <QDateTime>
#include <QString>

namespace frontend {

// 从 AI 结果文件（每行一个 JSON）末尾读取最近的检测结果。只读文件末尾，文件再大也不会变慢。
class AiSummary {
public:
    // 文件没有变化时不重新读取
    void update(const QString &path);
    QString text() const;

private:
    void read(const QString &path);

    QString path_;
    QDateTime modified_;
    qint64 size_ = -1;
    int results_ = 0;
    int detections_ = 0;
    int persons_ = 0;
    QString last_label_;
    double last_score_ = 0.0;
};

}  // namespace frontend

#endif
