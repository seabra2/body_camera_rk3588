#ifndef RECORD_DEVICE_APP_NODES_WALL_CLOCK_HPP
#define RECORD_DEVICE_APP_NODES_WALL_CLOCK_HPP

#include <chrono>
#include <cstdint>
#include <ctime>
#include <string>

namespace nodes {

inline std::int64_t wallNowMs()
{
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

// 例如 2026-12-23T10:00:00+0800
inline std::string isoTime(std::int64_t wall_ms)
{
    const auto seconds = static_cast<std::time_t>(wall_ms / 1000);
    char buffer[64];
    struct tm local_tm {};
    localtime_r(&seconds, &local_tm);
    return std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%S%z", &local_tm) ? buffer : "";
}

}  // namespace nodes

#endif
