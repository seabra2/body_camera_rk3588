#include "nodes/DiskSyncer.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <utility>

namespace nodes {

DiskSyncer::~DiskSyncer()
{
    finish();
}

void DiskSyncer::start(PathOf path_of, int interval_ms, SyncFunction sync)
{
    if (thread_.joinable()) {
        return;
    }
    path_of_ = std::move(path_of);
    interval_ms_ = interval_ms;
    sync_ = std::move(sync);
    stopping_ = false;
    thread_ = std::thread(&DiskSyncer::run, this);
}

bool DiskSyncer::finish()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        cv_.notify_all();
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    return stats().errors == 0U;
}

DiskSyncer::Stats DiskSyncer::stats() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void DiskSyncer::run()
{
    bool stopping = false;
    while (!stopping) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            stopping = cv_.wait_for(lock, std::chrono::milliseconds(interval_ms_), [this]() { return stopping_; });
        }
        // 收到停止请求后再完整地写一次
        syncAll();
    }
    current_.reset();
}

// 下一个文件已经出现时切换过去
bool DiskSyncer::openNext()
{
    const std::string path = path_of_(next_index_);
    if (path.empty()) {
        return false;
    }
    UniqueFd next(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (!next.valid()) {
        return false;
    }
    // 出现新文件说明上一个已经写完，最后写一次再换
    if (current_.valid()) {
        syncFd(current_.get());
    }
    current_ = std::move(next);
    ++next_index_;

    // 文件名记录在目录里。目录不写盘，断电后可能找不到新文件
    const std::size_t slash = path.rfind('/');
    const std::string folder = slash == std::string::npos ? "." : slash == 0U ? "/" : path.substr(0, slash);
    const UniqueFd directory(::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (directory.valid() && ::fsync(directory.get()) != 0) {
        std::fprintf(stderr, "disk syncer: fsync %s: %s\n", folder.c_str(), std::strerror(errno));
    }
    std::lock_guard<std::mutex> lock(mutex_);
    stats_.files = next_index_;
    return true;
}

void DiskSyncer::syncAll()
{
    while (openNext()) {
    }
    if (current_.valid()) {
        syncFd(current_.get());
    }
}

void DiskSyncer::syncFd(int fd)
{
    const auto start = std::chrono::steady_clock::now();
    const bool ok = sync_(fd) == 0;
    const int error = errno;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();

    std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.syncs;
    stats_.max_ms = std::max(stats_.max_ms, ms);
    if (!ok && stats_.errors++ == 0U) {  // 只报告第一次，避免日志被刷满
        std::fprintf(stderr, "disk syncer: fdatasync: %s\n", std::strerror(error));
    }
}

}  // namespace nodes
