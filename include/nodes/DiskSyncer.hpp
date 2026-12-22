#ifndef RECORD_DEVICE_APP_NODES_DISK_SYNCER_HPP
#define RECORD_DEVICE_APP_NODES_DISK_SYNCER_HPP

#include "nodes/UniqueFd.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace nodes {

// 定时把正在录的文件写到磁盘。
//
// write() 只是把数据交给系统缓存，系统默认约 30 秒后才写盘，这期间断电数据就没了。
// 文件由 ffmpeg 写入，这里用另一个描述符对同一个文件调用 fdatasync，效果相同。
// 写盘可能很慢，所以用单独的线程，编码线程和写管道的线程都不等它。
class DiskSyncer {
public:
    // 返回第 index 个文件的路径，没有更多文件时返回空字符串
    using PathOf = std::function<std::string(unsigned index)>;
    using SyncFunction = std::function<int(int fd)>;

    struct Stats {
        std::uint64_t syncs = 0;
        std::uint64_t errors = 0;
        double max_ms = 0.0;
        unsigned files = 0;  // 已经出现的文件数，也就是分段数
    };

    DiskSyncer() = default;
    ~DiskSyncer();

    DiskSyncer(const DiskSyncer &) = delete;
    DiskSyncer &operator=(const DiskSyncer &) = delete;

    // sync 只在测试中替换
    void start(PathOf path_of, int interval_ms, SyncFunction sync = ::fdatasync);
    // 写入方结束之后调用：把剩余数据写到磁盘。返回整个过程中是否没有出过错
    bool finish();
    Stats stats() const;

private:
    void run();
    bool openNext();
    void syncAll();
    void syncFd(int fd);

    PathOf path_of_;
    SyncFunction sync_;
    int interval_ms_ = 0;
    std::thread thread_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool stopping_ = false;

    // 以下只由写盘线程使用
    UniqueFd current_;
    unsigned next_index_ = 0;

    Stats stats_;  // 由 mutex_ 保护
};

}  // namespace nodes

#endif
