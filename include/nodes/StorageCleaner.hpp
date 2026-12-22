#ifndef RECORD_DEVICE_APP_NODES_STORAGE_CLEANER_HPP
#define RECORD_DEVICE_APP_NODES_STORAGE_CLEANER_HPP

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace nodes {

struct StorageCleanerConfig {
    std::string mp4_path;              // 正在录的文件，不带分段编号。在它所在的目录中清理
    std::uint64_t min_free_bytes = 0;  // 剩余空间少于这么多时开始删除
    int interval_ms = 5000;
};

// 循环覆盖：录像时剩余空间不足，就从最旧的分段开始删除，直到空间够用。
//
// 只删除名字是 xxx_partNNN.mp4 的普通文件。以下文件不删：
//   正在录的和它前一个分段；旁边有同名 .keep 文件的重点录像；其他任何名字的文件。
class StorageCleaner {
public:
    // 返回目录所在磁盘的剩余字节数，查询失败时返回负数
    using FreeBytes = std::function<std::int64_t(const std::string &folder)>;

    struct Stats {
        std::uint64_t deleted_files = 0;
        std::uint64_t deleted_bytes = 0;
        bool full = false;  // 空间不足，但已经没有可以删除的录像
    };

    StorageCleaner() = default;
    ~StorageCleaner();

    StorageCleaner(const StorageCleaner &) = delete;
    StorageCleaner &operator=(const StorageCleaner &) = delete;

    // 在单独的线程中定时检查：删除大文件可能较慢，不能卡住录像。free_bytes 只在测试中替换
    void start(const StorageCleanerConfig &config, FreeBytes free_bytes = diskFreeBytes);
    void finish();
    Stats stats() const;

    static std::int64_t diskFreeBytes(const std::string &folder);

private:
    void run();
    void clean();

    StorageCleanerConfig config_;
    FreeBytes free_bytes_;
    std::string folder_;
    std::string current_stem_;  // 正在录的文件名，不含目录和扩展名
    std::thread thread_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool stopping_ = false;
    Stats stats_;
};

}  // namespace nodes

#endif
