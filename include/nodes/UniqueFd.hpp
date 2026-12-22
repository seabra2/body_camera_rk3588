#ifndef RECORD_DEVICE_APP_NODES_UNIQUE_FD_HPP
#define RECORD_DEVICE_APP_NODES_UNIQUE_FD_HPP

#include <fcntl.h>
#include <unistd.h>

namespace nodes {

// 独占一个文件描述符，析构时自动关闭
class UniqueFd {
public:
    UniqueFd() = default;
    explicit UniqueFd(int fd) : fd_(fd) {}
    ~UniqueFd() { reset(); }

    UniqueFd(UniqueFd &&other) noexcept : fd_(other.release()) {}
    UniqueFd &operator=(UniqueFd &&other) noexcept
    {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }
    UniqueFd(const UniqueFd &) = delete;
    UniqueFd &operator=(const UniqueFd &) = delete;

    int get() const { return fd_; }
    bool valid() const { return fd_ >= 0; }

    int release()
    {
        const int fd = fd_;
        fd_ = -1;
        return fd;
    }

    void reset(int fd = -1)
    {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = fd;
    }

private:
    int fd_ = -1;
};

// 两端都带 O_CLOEXEC，只有明确交给子进程的一端才会被继承
inline bool createPipe(UniqueFd &read_end, UniqueFd &write_end)
{
    int fds[2];
    if (::pipe2(fds, O_CLOEXEC) != 0) {
        return false;
    }
    read_end.reset(fds[0]);
    write_end.reset(fds[1]);
    return true;
}

}  // namespace nodes

#endif
