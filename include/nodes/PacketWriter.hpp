#ifndef RECORD_DEVICE_APP_NODES_PACKET_WRITER_HPP
#define RECORD_DEVICE_APP_NODES_PACKET_WRITER_HPP

#include "nodes/UniqueFd.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace nodes {

// 编码后的一包数据，多个输出共享同一份内存
using PacketBuffer = std::shared_ptr<const std::vector<std::uint8_t>>;

// 有界队列加一个写线程，把数据写到文件或管道。
//
// 编码线程只负责入队，磁盘或 ffmpeg 的短时停顿由队列吸收。队列按字节数限长，
// 满了以后怎么办由调用方决定：本地录像等待，推流放弃。
class PacketWriter {
public:
    struct Stats {
        std::uint64_t packets = 0;
        std::uint64_t bytes = 0;
        std::size_t max_queued_bytes = 0;
        double write_total_ms = 0.0;
        double write_max_ms = 0.0;
        std::uint64_t write_over_100ms = 0;
    };

    // stall_timeout_ms：对端持续这么久不接收数据就算失败
    explicit PacketWriter(std::size_t max_queued_bytes, int stall_timeout_ms = 15000);
    ~PacketWriter();

    PacketWriter(const PacketWriter &) = delete;
    PacketWriter &operator=(const PacketWriter &) = delete;

    // 开始写入。允许先 push 再 start，数据会留在队列里。
    bool start(UniqueFd fd);

    // 入队，队列满时最多等待 timeout_ms。返回 false 表示已失败、已结束或等待超时。
    bool push(PacketBuffer packet, int timeout_ms);

    // 不再接收新数据，写完剩余部分后关闭描述符。不等待。
    void requestFinish();
    // 等待写线程结束，返回数据是否全部写出
    bool finish();
    // 丢弃剩余数据，立即结束
    void abort();

    bool failed() const { return failed_.load(); }
    Stats stats() const;
    // 对端还没有读走的字节数，包括队列和管道里的。只能用于管道
    std::size_t unreadBytes() const;

private:
    void run();
    bool writeAll(const std::vector<std::uint8_t> &data);
    void join();

    const std::size_t max_queued_bytes_;
    const int stall_timeout_ms_;
    UniqueFd fd_;
    std::thread thread_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<PacketBuffer> queue_;
    std::size_t queued_bytes_ = 0;
    bool finishing_ = false;
    std::atomic<bool> aborting_{false};
    std::atomic<bool> failed_{false};
    Stats stats_;
};

}  // namespace nodes

#endif
