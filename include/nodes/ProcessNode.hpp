#ifndef RECORD_DEVICE_APP_NODES_PROCESS_NODE_HPP
#define RECORD_DEVICE_APP_NODES_PROCESS_NODE_HPP

#include <string>
#include <sys/types.h>
#include <vector>

namespace nodes {

// 把父进程的一个描述符交给子进程，在子进程中的编号是 child_fd
struct FdMapping {
    int parent_fd = -1;
    int child_fd = -1;
};

// 管理一个外部程序（ffmpeg、arecord）。不是线程安全的，由一个线程使用。
class ProcessNode {
public:
    ProcessNode() = default;
    ~ProcessNode();

    ProcessNode(const ProcessNode &) = delete;
    ProcessNode &operator=(const ProcessNode &) = delete;

    // 程序不存在等启动错误会直接返回 false 并设置 errno。
    // 没有映射标准输入时，子进程的标准输入是 /dev/null。
    bool start(const std::vector<std::string> &args, const std::vector<FdMapping> &fds = {});

    // 等待退出，timeout_ms 为负表示一直等。返回 true 表示进程已经结束。
    bool wait(int timeout_ms = -1);
    bool running() { return pid_ > 0 && !wait(0); }
    bool succeeded() const { return pid_ <= 0 && exit_code_ == 0; }
    int exitCode() const { return exit_code_; }

    void sendSignal(int signal_number);
    // 先发 SIGTERM，超时后用 SIGKILL，返回时进程一定已经结束
    void terminate(int grace_ms = 2000);

private:
    pid_t pid_ = -1;
    int exit_code_ = -1;
};

}  // namespace nodes

#endif
