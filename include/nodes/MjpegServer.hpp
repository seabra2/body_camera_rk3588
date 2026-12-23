#ifndef RECORD_DEVICE_APP_NODES_MJPEG_SERVER_HPP
#define RECORD_DEVICE_APP_NODES_MJPEG_SERVER_HPP

#include "nodes/UniqueFd.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace nodes {

struct MjpegServerConfig {
    std::string bind = "0.0.0.0";
    int port = 8080;  // 0 表示由系统分配，测试时使用
    std::size_t max_clients = 8;  // 最多几个人同时看画面。打开网页和读取车牌的短连接另外计算
    int stall_timeout_ms = 5000;  // 对方这么久不发请求或不接收数据就断开
};

// HTTP MJPEG 预览服务：/ 是带画面的网页，/stream.mjpg 是连续的 JPEG，/plates.json 是最近识别到的车牌。
// 没有登录验证，同一网络中的人都能看到。
//
// 一个线程用 poll 管理所有连接，套接字都是非阻塞的，所以某个观看者卡住不影响其他人，
// 也不影响停止。观看者跟不上时，发完手里这一帧就直接跳到最新一帧，不会越积越多。
class MjpegServer {
public:
    MjpegServer() = default;
    ~MjpegServer();

    MjpegServer(const MjpegServer &) = delete;
    MjpegServer &operator=(const MjpegServer &) = delete;

    // 失败时返回 false 并设置 errno，例如端口被占用
    bool start(const MjpegServerConfig &config);
    void stop();

    void publish(const std::uint8_t *jpeg, std::size_t size);
    // 更新 /plates.json 的内容。可以在任何线程中调用，服务没有启动时也可以
    void setPlates(const std::string &json);
    // 有人在看才需要编码
    bool hasViewers() const { return viewers_.load() > 0U; }

    int port() const { return port_; }
    std::uint64_t framesSent() const { return frames_sent_.load(); }

private:
    using Clock = std::chrono::steady_clock;
    using Message = std::shared_ptr<const std::string>;

    struct Client {
        UniqueFd fd;
        std::string request;
        Message sending;         // 正在发送的内容，空表示发完了
        std::size_t offset = 0;  // sending 已发送的字节数
        bool streaming = false;
        std::uint64_t frame = 0;  // 最近发送的帧号
        Clock::time_point last_progress;
    };

    void run();
    void acceptClients();
    bool serve(Client &client, short events);
    bool readRequest(Client &client);
    bool sendPending(Client &client);
    void wake();

    MjpegServerConfig config_;
    UniqueFd listen_;
    UniqueFd wake_read_;
    UniqueFd wake_write_;
    int port_ = 0;
    std::thread thread_;
    std::atomic<bool> stopping_{false};
    std::atomic<std::size_t> viewers_{0};
    std::atomic<std::uint64_t> frames_sent_{0};

    std::mutex mutex_;  // 保护下面三项
    std::string plates_ = "[]";
    Message latest_;
    std::uint64_t latest_frame_ = 0;

    std::vector<Client> clients_;  // 以下只由服务线程使用
    Message current_;
    std::uint64_t current_frame_ = 0;
};

}  // namespace nodes

#endif
