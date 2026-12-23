#ifndef RECORD_DEVICE_APP_NODES_CLOCK_CHECK_HPP
#define RECORD_DEVICE_APP_NODES_CLOCK_CHECK_HPP

#include <cstdint>
#include <string>

namespace nodes {

// 检查系统时间是否明显不对：早于录像程序文件的修改时间，或早于 folder 中最新录像的修改时间。
// 相差不到 1 分钟不算。返回说明，没有问题时返回空字符串。
//
// 只能发现时间偏早，例如时钟没电后回到出厂时间；偏晚时没有依据可以判断。
std::string clockWarning(const std::string &folder, std::int64_t now_ms, const std::string &program = "/proc/self/exe");

}  // namespace nodes

#endif
