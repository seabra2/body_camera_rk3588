#include "nodes/ClockCheck.hpp"

#include "nodes/WallClock.hpp"

#include <algorithm>
#include <dirent.h>
#include <sys/stat.h>

namespace nodes {

namespace {

constexpr std::int64_t kToleranceMs = 60 * 1000;

// 普通文件的修改时间，查不到时返回 0
std::int64_t modifiedMs(const std::string &path)
{
    struct stat info {};
    if (::stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) {
        return 0;
    }
    return static_cast<std::int64_t>(info.st_mtim.tv_sec) * 1000 + info.st_mtim.tv_nsec / 1000000;
}

std::int64_t newestRecordingMs(const std::string &folder)
{
    static const std::string kExtension = ".mp4";
    std::int64_t newest = 0;
    DIR *dir = ::opendir(folder.c_str());
    if (!dir) {
        return 0;
    }
    while (const dirent *entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (name.size() > kExtension.size() &&
            name.compare(name.size() - kExtension.size(), kExtension.size(), kExtension) == 0) {
            newest = std::max(newest, modifiedMs(folder + "/" + name));
        }
    }
    ::closedir(dir);
    return newest;
}

// 例如 2026-12-23 10:00:00
std::string timeText(std::int64_t wall_ms)
{
    std::string text = isoTime(wall_ms).substr(0, 19);
    std::replace(text.begin(), text.end(), 'T', ' ');
    return text;
}

}  // namespace

std::string clockWarning(const std::string &folder, std::int64_t now_ms, const std::string &program)
{
    const std::int64_t recording_ms = newestRecordingMs(folder);
    const std::int64_t program_ms = modifiedMs(program);
    const std::int64_t latest_ms = std::max(recording_ms, program_ms);

    if (now_ms + kToleranceMs >= latest_ms) {
        return "";
    }
    return "开始录像时是 " + timeText(now_ms) + "，早于" +
           (recording_ms >= program_ms ? "已有录像" : "录像程序") + "的修改时间 " + timeText(latest_ms);
}

}  // namespace nodes
