#include "nodes/PacketWriter.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <sys/ioctl.h>
#include <utility>

namespace nodes {

namespace {

using Clock = std::chrono::steady_clock;

double elapsedMs(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

}  // namespace

PacketWriter::PacketWriter(std::size_t max_queued_bytes, int stall_timeout_ms)
    : max_queued_bytes_(max_queued_bytes), stall_timeout_ms_(stall_timeout_ms)
{
}

PacketWriter::~PacketWriter()
{
    abort();
}

bool PacketWriter::start(UniqueFd fd)
{
    // 非阻塞写配合 poll，对端不读时写线程仍能响应 abort() 和停滞超时
    const int flags = fd.valid() ? ::fcntl(fd.get(), F_GETFL) : -1;
    if (thread_.joinable() || flags < 0 || ::fcntl(fd.get(), F_SETFL, flags | O_NONBLOCK) != 0) {
        errno = errno ? errno : EINVAL;
        failed_ = true;
        cv_.notify_all();
        return false;
    }
    fd_ = std::move(fd);
    thread_ = std::thread(&PacketWriter::run, this);
    return true;
}

bool PacketWriter::push(PacketBuffer packet, int timeout_ms)
{
    if (!packet || packet->empty()) {
        return !failed_;
    }

    std::unique_lock<std::mutex> lock(mutex_);
    // 队列为空时总是接收，否则单个超过上限的包会永远进不来
    const auto has_room = [&]() {
        return failed_ || aborting_ || finishing_ || queue_.empty() ||
               queued_bytes_ + packet->size() <= max_queued_bytes_;
    };
    if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), has_room)) {
        errno = ETIMEDOUT;
        return false;
    }
    if (failed_ || aborting_ || finishing_) {
        errno = EPIPE;
        return false;
    }
    queued_bytes_ += packet->size();
    stats_.max_queued_bytes = std::max(stats_.max_queued_bytes, queued_bytes_);
    queue_.push_back(std::move(packet));
    cv_.notify_all();
    return true;
}

void PacketWriter::requestFinish()
{
    std::lock_guard<std::mutex> lock(mutex_);
    finishing_ = true;
    cv_.notify_all();
}

bool PacketWriter::finish()
{
    requestFinish();
    join();
    std::lock_guard<std::mutex> lock(mutex_);
    return !failed_ && !aborting_ && queue_.empty();
}

void PacketWriter::abort()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        aborting_ = true;
        cv_.notify_all();
    }
    join();
}

PacketWriter::Stats PacketWriter::stats() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

std::size_t PacketWriter::unreadBytes() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    int in_pipe = 0;
    if (!fd_.valid() || ::ioctl(fd_.get(), FIONREAD, &in_pipe) != 0) {
        in_pipe = 0;
    }
    return queued_bytes_ + static_cast<std::size_t>(in_pipe);
}

void PacketWriter::join()
{
    if (thread_.joinable()) {
        thread_.join();
    }
}

void PacketWriter::run()
{
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        cv_.wait(lock, [this]() { return aborting_ || finishing_ || !queue_.empty(); });
        if (aborting_ || queue_.empty()) {
            break;
        }

        // 写完再出队，正在写的数据也计入队列占用
        const PacketBuffer packet = queue_.front();
        lock.unlock();
        const Clock::time_point start = Clock::now();
        const bool ok = writeAll(*packet);
        const double ms = elapsedMs(start);
        lock.lock();

        if (!ok) {
            failed_ = !aborting_;
            break;
        }
        queue_.pop_front();
        queued_bytes_ -= packet->size();
        ++stats_.packets;
        stats_.bytes += packet->size();
        stats_.write_total_ms += ms;
        stats_.write_max_ms = std::max(stats_.write_max_ms, ms);
        stats_.write_over_100ms += ms > 100.0 ? 1U : 0U;
        cv_.notify_all();
    }
    // 关闭描述符，对端（ffmpeg）读到 EOF 后开始收尾
    fd_.reset();
    cv_.notify_all();
}

bool PacketWriter::writeAll(const std::vector<std::uint8_t> &data)
{
    std::size_t written = 0;
    Clock::time_point last_progress = Clock::now();

    while (written < data.size()) {
        const ssize_t count = ::write(fd_.get(), data.data() + written, data.size() - written);
        if (count > 0) {
            written += static_cast<std::size_t>(count);
            last_progress = Clock::now();
            continue;
        }
        if (count < 0 && errno != EAGAIN && errno != EINTR) {
            std::fprintf(stderr, "packet writer: write: %s\n", std::strerror(errno));
            return false;
        }
        if (aborting_) {
            return false;
        }
        if (elapsedMs(last_progress) > stall_timeout_ms_) {
            std::fprintf(stderr, "packet writer: output stalled for %d ms\n", stall_timeout_ms_);
            return false;
        }
        struct pollfd pfd = {fd_.get(), POLLOUT, 0};
        ::poll(&pfd, 1, 100);
    }
    return true;
}

}  // namespace nodes
