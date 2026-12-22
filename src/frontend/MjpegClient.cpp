#include "MjpegClient.hpp"

#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>

namespace frontend {

namespace {
constexpr int kMaxHeaderBytes = 4096;
constexpr int kMaxFrameBytes = 16 * 1024 * 1024;
constexpr int kRetryMs = 1000;
constexpr int kStallMs = 5000;
}  // namespace

bool MjpegParser::feed(const QByteArray &data)
{
    static const QByteArray kLength = "content-length:";

    buffer_ += data;
    for (;;) {
        const int header_end = buffer_.indexOf("\r\n\r\n");
        if (header_end < 0) {
            return buffer_.size() <= kMaxHeaderBytes;
        }
        const QByteArray header = buffer_.left(header_end + 2).toLower();
        const int key = header.indexOf(kLength);
        if (key < 0) {
            return false;
        }
        const int value = key + kLength.size();
        bool ok = false;
        const int size = header.mid(value, header.indexOf("\r\n", value) - value).trimmed().toInt(&ok);
        if (!ok || size <= 0 || size > kMaxFrameBytes) {
            return false;
        }
        if (buffer_.size() < header_end + 4 + size) {
            return true;
        }
        latest_ = buffer_.mid(header_end + 4, size);
        buffer_.remove(0, header_end + 4 + size);
    }
}

QByteArray MjpegParser::takeLatest()
{
    QByteArray result;
    result.swap(latest_);
    return result;
}

MjpegClient::MjpegClient(QObject *parent) : QObject(parent)
{
    network_.setProxy(QNetworkProxy::NoProxy);  // 预览在本机，不能经过系统代理
    retry_.setSingleShot(true);
    stall_.setSingleShot(true);
    connect(&retry_, &QTimer::timeout, this, [this]() { connectNow(); });
    connect(&stall_, &QTimer::timeout, this, [this]() { lost(); });
}

void MjpegClient::setUrl(const QUrl &url)
{
    if (url == url_) {
        return;
    }
    url_ = url;
    failures_ = 0;
    disconnectNow();
    if (!url_.isEmpty()) {
        connectNow();
    }
}

void MjpegClient::connectNow()
{
    parser_ = MjpegParser();
    QNetworkReply *reply = network_.get(QNetworkRequest(url_));
    reply_ = reply;
    stall_.start(kStallMs);
    connect(reply, &QNetworkReply::readyRead, this, [this]() { readData(); });
    connect(reply, &QNetworkReply::finished, this, [this]() { lost(); });
}

void MjpegClient::disconnectNow()
{
    retry_.stop();
    stall_.stop();
    if (reply_) {
        reply_->disconnect(this);  // abort 会触发 finished，这里是主动断开，不算失败
        reply_->abort();
        reply_->deleteLater();
        reply_ = nullptr;
    }
    if (playing_) {
        playing_ = false;
        emit stopped();
    }
}

void MjpegClient::lost()
{
    disconnectNow();
    retry_.start(kRetryMs);
    emit connectFailed(++failures_);
}

void MjpegClient::readData()
{
    if (!parser_.feed(reply_->readAll())) {
        lost();
        return;
    }
    const QByteArray jpeg = parser_.takeLatest();
    if (jpeg.isEmpty()) {
        return;
    }
    stall_.start(kStallMs);
    const QImage image = QImage::fromData(jpeg, "JPEG");
    if (!image.isNull()) {  // 偶尔一张损坏时保留上一张
        failures_ = 0;
        playing_ = true;
        emit frameReady(image);
    }
}

}  // namespace frontend
