#include "nodes/ProcessNode.hpp"

#include "nodes/UniqueFd.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <sys/wait.h>
#include <thread>

namespace nodes {

namespace {

// 只在 fork 之后、exec 之前的子进程中运行。父进程可能有其他线程正持有锁，
// 所以这里不能分配内存，也不能用 stdio，只能用系统调用。
[[noreturn]] void runChild(char *const *argv, const std::vector<FdMapping> &fds, int *scratch, int null_fd, int error_fd)
{
    // 自成一个进程组：停止脚本或 Ctrl+C 会把信号发给整组，
    // 不能让 ffmpeg 先于录像主程序退出，否则最后一段数据会丢失
    ::setpgid(0, 0);

    // 父进程忽略了 SIGPIPE，忽略状态会被 exec 继承，这里恢复默认
    ::signal(SIGPIPE, SIG_DFL);
    ::signal(SIGINT, SIG_DFL);
    ::signal(SIGTERM, SIG_DFL);

    // 先全部复制到高位，避免 dup2 覆盖还没处理的描述符
    bool ok = true;
    const int high_error_fd = ::fcntl(error_fd, F_DUPFD_CLOEXEC, 64);
    const int high_null_fd = ::fcntl(null_fd, F_DUPFD_CLOEXEC, 64);
    ok = high_error_fd >= 0 && high_null_fd >= 0;
    for (std::size_t i = 0; ok && i < fds.size(); ++i) {
        scratch[i] = ::fcntl(fds[i].parent_fd, F_DUPFD_CLOEXEC, 64);
        ok = scratch[i] >= 0;
    }
    ok = ok && ::dup2(high_null_fd, STDIN_FILENO) >= 0;
    for (std::size_t i = 0; ok && i < fds.size(); ++i) {
        ok = ::dup2(scratch[i], fds[i].child_fd) >= 0;
    }
    if (ok) {
        ::execvp(argv[0], argv);
    }

    const int error = errno;
    const ssize_t ignored = ::write(high_error_fd >= 0 ? high_error_fd : error_fd, &error, sizeof(error));
    (void)ignored;
    ::_exit(127);
}

}  // namespace

ProcessNode::~ProcessNode()
{
    terminate();
}

bool ProcessNode::start(const std::vector<std::string> &args, const std::vector<FdMapping> &fds)
{
    if (args.empty() || args[0].empty() || pid_ > 0) {
        errno = EINVAL;
        return false;
    }

    std::vector<char *> argv;
    argv.reserve(args.size() + 1U);
    for (const std::string &arg : args) {
        argv.push_back(const_cast<char *>(arg.c_str()));
    }
    argv.push_back(nullptr);
    std::vector<int> scratch(fds.size() + 1U, -1);

    // exec 成功时这个管道自动关闭，父进程读到 EOF；失败时子进程把 errno 写回来
    UniqueFd error_read;
    UniqueFd error_write;
    UniqueFd null_fd(::open("/dev/null", O_RDONLY | O_CLOEXEC));
    if (!null_fd.valid() || !createPipe(error_read, error_write)) {
        return false;
    }

    exit_code_ = -1;
    pid_ = ::fork();
    if (pid_ < 0) {
        return false;
    }
    if (pid_ == 0) {
        runChild(argv.data(), fds, scratch.data(), null_fd.get(), error_write.get());
    }

    error_write.reset();
    int child_errno = 0;
    ssize_t count = 0;
    do {
        count = ::read(error_read.get(), &child_errno, sizeof(child_errno));
    } while (count < 0 && errno == EINTR);
    if (count > 0) {
        wait();
        errno = child_errno;
        return false;
    }
    return true;
}

bool ProcessNode::wait(int timeout_ms)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

    while (pid_ > 0) {
        int status = 0;
        const pid_t rc = ::waitpid(pid_, &status, timeout_ms < 0 ? 0 : WNOHANG);
        if (rc == pid_) {
            // 与 shell 的约定一致：被信号结束时为 128 + 信号编号
            exit_code_ = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
            pid_ = -1;
        } else if (rc < 0 && errno != EINTR) {
            pid_ = -1;
        } else if (rc == 0) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    return true;
}

void ProcessNode::sendSignal(int signal_number)
{
    if (pid_ > 0) {
        ::kill(pid_, signal_number);
    }
}

void ProcessNode::terminate(int grace_ms)
{
    if (pid_ <= 0) {
        return;
    }
    sendSignal(SIGTERM);
    if (!wait(grace_ms)) {
        sendSignal(SIGKILL);
        wait();
    }
}

}  // namespace nodes
