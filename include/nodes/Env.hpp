#ifndef RECORD_DEVICE_APP_NODES_ENV_HPP
#define RECORD_DEVICE_APP_NODES_ENV_HPP

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>

namespace nodes {

// 读取运行脚本传来的环境变量。没有设置、为空或格式不对时使用默认值。

inline std::string envString(const char *name, const std::string &fallback = "")
{
    const char *value = std::getenv(name);
    return value && value[0] ? value : fallback;
}

inline bool envEnabled(const char *name)
{
    const std::string value = envString(name);
    return !value.empty() && value != "0";
}

inline std::uint32_t envUint(const char *name, std::uint32_t fallback)
{
    const std::string value = envString(name);
    char *end = nullptr;
    errno = 0;
    const unsigned long long parsed = std::strtoull(value.c_str(), &end, 10);
    if (value.empty() || value[0] == '-' || *end != '\0' || errno != 0 ||
        parsed > std::numeric_limits<std::uint32_t>::max()) {
        return fallback;
    }
    return static_cast<std::uint32_t>(parsed);
}

}  // namespace nodes

#endif
