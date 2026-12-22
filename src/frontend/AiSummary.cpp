#include "AiSummary.hpp"

#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

namespace frontend {

namespace {
constexpr qint64 kTailBytes = 65536;
constexpr int kMaxLines = 80;
}  // namespace

void AiSummary::update(const QString &path)
{
    const QFileInfo info(path);
    const qint64 size = info.exists() ? info.size() : -1;
    if (path == path_ && size == size_ && info.lastModified() == modified_) {
        return;
    }
    path_ = path;
    size_ = size;
    modified_ = info.lastModified();
    results_ = detections_ = persons_ = 0;
    last_label_.clear();
    if (size > 0) {
        read(path);
    }
}

void AiSummary::read(const QString &path)
{
    QFile file(path);
    const qint64 offset = qMax<qint64>(0, size_ - kTailBytes);
    if (!file.open(QIODevice::ReadOnly) || !file.seek(offset)) {
        return;
    }

    // 第一行可能从中间开始，最后一行可能还没写完：它们不是完整的 JSON，下面会跳过
    const QList<QByteArray> lines = file.read(kTailBytes).split('\n');
    for (const QByteArray &line : lines.mid(qMax(0, lines.size() - kMaxLines))) {
        const QJsonDocument document = QJsonDocument::fromJson(line);
        if (!document.isObject()) {
            continue;
        }
        ++results_;
        for (const QJsonValue &item : document.object().value("detections").toArray()) {
            const QJsonObject detection = item.toObject();
            last_label_ = detection.value("label").toString();
            last_score_ = detection.value("score").toDouble();
            persons_ += last_label_ == "person";
            ++detections_;
        }
    }
}

QString AiSummary::text() const
{
    if (results_ == 0) {
        return QStringLiteral("运行中，暂无结果");
    }
    if (detections_ == 0) {
        return QStringLiteral("暂无目标");
    }
    return QStringLiteral("%1，最近 %2 %3")
        .arg(persons_ > 0 ? QStringLiteral("检测到人员") : QStringLiteral("检测到目标"), last_label_)
        .arg(last_score_, 0, 'f', 2);
}

}  // namespace frontend
