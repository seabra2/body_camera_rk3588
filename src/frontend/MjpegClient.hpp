#ifndef RECORD_DEVICE_APP_FRONTEND_MJPEG_CLIENT_HPP
#define RECORD_DEVICE_APP_FRONTEND_MJPEG_CLIENT_HPP

#include <QByteArray>
#include <QImage>
#include <QNetworkAccessManager>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QUrl>

class QNetworkReply;

namespace frontend {

// 从 multipart 数据流中切出一张张 JPEG。数据可以在任意位置分段到达。
class MjpegParser {
public:
    // 返回 false 表示数据格式不对，应该重新连接
    bool feed(const QByteArray &data);
    // 取出最新的一张；界面来不及显示时，中间的画面直接跳过
    QByteArray takeLatest();

private:
    QByteArray buffer_;
    QByteArray latest_;
};

// 接收后端的 HTTP MJPEG 预览，断开或没有数据时自动重连
class MjpegClient : public QObject {
    Q_OBJECT

public:
    explicit MjpegClient(QObject *parent = nullptr);

    // 空地址表示停止。地址没变时什么都不做。
    void setUrl(const QUrl &url);
    bool playing() const { return playing_; }

signals:
    void frameReady(const QImage &image);
    void stopped();                  // 画面中断或停止
    void connectFailed(int failures);  // 连续第几次连接失败

private:
    void connectNow();
    void disconnectNow();
    void lost();
    void readData();

    QNetworkAccessManager network_;
    QPointer<QNetworkReply> reply_;
    QTimer retry_;
    QTimer stall_;
    MjpegParser parser_;
    QUrl url_;
    int failures_ = 0;
    bool playing_ = false;
};

}  // namespace frontend

#endif
