#include "nodes/StorageCleaner.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>

namespace nodes {

namespace {

const std::string kExtension = ".mp4";
const std::string kPartMark = "_part";

struct Segment {
    std::string stem;  // a_part003.mp4 的 a
    unsigned long index = 0;
    std::string name;
    struct timespec modified {};
    std::uint64_t size = 0;
};

bool endsWith(const std::string &text, const std::string &suffix)
{
    return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// 名字必须是 <stem>_part<至少三位数字>.mp4，与 RecordOutput 的分段文件名一致
bool parseName(const std::string &name, Segment &segment)
{
    if (!endsWith(name, kExtension)) {
        return false;
    }
    const std::string base = name.substr(0, name.size() - kExtension.size());
    const std::size_t mark = base.rfind(kPartMark);
    if (mark == std::string::npos || mark == 0U) {
        return false;
    }
    const std::string digits = base.substr(mark + kPartMark.size());
    if (digits.size() < 3U || digits.size() > 9U || digits.find_first_not_of("0123456789") != std::string::npos) {
        return false;
    }
    segment.stem = base.substr(0, mark);
    segment.index = std::strtoul(digits.c_str(), nullptr, 10);
    segment.name = name;
    return true;
}

std::vector<Segment> listSegments(const std::string &folder)
{
    std::vector<Segment> segments;
    DIR *dir = ::opendir(folder.c_str());
    if (!dir) {
        std::fprintf(stderr, "storage: open %s: %s\n", folder.c_str(), std::strerror(errno));
        return segments;
    }
    while (const dirent *entry = ::readdir(dir)) {
        Segment segment;
        struct stat info {};
        // 用 lstat：符号链接指向别处，不是这里的录像
        if (parseName(entry->d_name, segment) && ::lstat((folder + "/" + segment.name).c_str(), &info) == 0 &&
            S_ISREG(info.st_mode)) {
            segment.modified = info.st_mtim;
            segment.size = static_cast<std::uint64_t>(info.st_size);
            segments.push_back(segment);
        }
    }
    ::closedir(dir);
    return segments;
}

bool exists(const std::string &path)
{
    return ::access(path.c_str(), F_OK) == 0;
}

}  // namespace

StorageCleaner::~StorageCleaner()
{
    finish();
}

std::int64_t StorageCleaner::diskFreeBytes(const std::string &folder)
{
    struct statvfs info {};
    if (::statvfs(folder.c_str(), &info) != 0) {
        return -1;
    }
    return static_cast<std::int64_t>(static_cast<std::uint64_t>(info.f_bavail) * info.f_frsize);
}

void StorageCleaner::start(const StorageCleanerConfig &config, FreeBytes free_bytes)
{
    if (thread_.joinable() || config.min_free_bytes == 0U) {
        return;
    }
    config_ = config;
    free_bytes_ = std::move(free_bytes);

    const std::size_t slash = config.mp4_path.rfind('/');
    folder_ = slash == std::string::npos ? "." : slash == 0U ? "/" : config.mp4_path.substr(0, slash);
    current_stem_ = slash == std::string::npos ? config.mp4_path : config.mp4_path.substr(slash + 1U);
    if (endsWith(current_stem_, kExtension)) {
        current_stem_.resize(current_stem_.size() - kExtension.size());
    }
    stopping_ = false;
    thread_ = std::thread(&StorageCleaner::run, this);
}

void StorageCleaner::finish()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        cv_.notify_all();
    }
    if (thread_.joinable()) {
        thread_.join();
    }
}

StorageCleaner::Stats StorageCleaner::stats() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void StorageCleaner::run()
{
    bool stopping = false;
    while (!stopping) {  // 录像很短时也至少检查一次
        clean();
        std::unique_lock<std::mutex> lock(mutex_);
        stopping = cv_.wait_for(lock, std::chrono::milliseconds(config_.interval_ms), [this]() { return stopping_; });
    }
}

void StorageCleaner::clean()
{
    const auto min_free = static_cast<std::int64_t>(config_.min_free_bytes);
    std::int64_t free = free_bytes_(folder_);
    if (free < 0 || free >= min_free) {  // 查不到剩余空间时不能删除任何东西
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.full = false;
        return;
    }

    std::vector<Segment> segments = listSegments(folder_);
    unsigned long newest = 0;
    for (const Segment &segment : segments) {
        if (segment.stem == current_stem_) {
            newest = std::max(newest, segment.index);
        }
    }
    std::sort(segments.begin(), segments.end(), [](const Segment &a, const Segment &b) {
        return std::tie(a.modified.tv_sec, a.modified.tv_nsec, a.stem, a.index) <
               std::tie(b.modified.tv_sec, b.modified.tv_nsec, b.stem, b.index);
    });

    for (std::size_t i = 0; i < segments.size() && free >= 0 && free < min_free; ++i) {
        const Segment &segment = segments[i];
        const std::string path = folder_ + "/" + segment.name;
        const std::string keep = path.substr(0, path.size() - kExtension.size()) + ".keep";
        // 正在录的分段不能删；前一段可能马上要被标记为重点，也留着
        if ((segment.stem == current_stem_ && segment.index + 1U >= newest) || exists(keep)) {
            continue;
        }
        if (::unlink(path.c_str()) != 0) {
            std::fprintf(stderr, "storage: delete %s: %s\n", path.c_str(), std::strerror(errno));
            continue;
        }
        std::printf("storage: deleted %s, %llu bytes\n", path.c_str(), static_cast<unsigned long long>(segment.size));

        // 整个录像都删完了，说明文件也没有用了
        const bool more = std::any_of(segments.begin(), segments.end(), [&](const Segment &other) {
            return other.stem == segment.stem && exists(folder_ + "/" + other.name);
        });
        if (!more && segment.stem != current_stem_) {
            ::unlink((folder_ + "/" + segment.stem + ".json").c_str());
        }
        free = free_bytes_(folder_);
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.deleted_files;
        stats_.deleted_bytes += segment.size;
    }

    const bool full = free >= 0 && free < min_free;
    std::lock_guard<std::mutex> lock(mutex_);
    if (full && !stats_.full) {  // 只在状态变化时提示
        std::fprintf(stderr, "storage: only %lld bytes free and nothing can be deleted\n", static_cast<long long>(free));
    }
    stats_.full = full;
}

}  // namespace nodes
