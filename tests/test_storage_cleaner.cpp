// 循环覆盖的单元测试：删除的顺序和数量，以及哪些文件绝对不能删。还有根据录像目录检查系统时间。
// 剩余空间用临时目录中文件的总大小模拟，不会真的占满磁盘。

#include "nodes/ClockCheck.hpp"
#include "nodes/StorageCleaner.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <dirent.h>
#include <fstream>
#include <functional>
#include <set>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utime.h>

namespace {

using nodes::StorageCleaner;
using nodes::StorageCleanerConfig;
using Clock = std::chrono::steady_clock;
using Names = std::set<std::string>;

int g_checks = 0;
int g_failures = 0;

#define CHECK(condition)                                                     \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(condition)) {                                                  \
            ++g_failures;                                                    \
            std::printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition); \
        }                                                                    \
    } while (0)

constexpr int kFileSize = 100;

// 假的录像目录，总容量固定
class Folder {
public:
    explicit Folder(int capacity_files) : capacity_(capacity_files * kFileSize)
    {
        char path[] = "/tmp/test_storage.XXXXXX";
        if (!::mkdtemp(path)) {
            std::perror("mkdtemp");
            std::exit(1);
        }
        path_ = path;
    }
    ~Folder()
    {
        const std::string command = "rm -rf '" + path_ + "'";
        if (std::system(command.c_str()) != 0) {
            std::printf("cleanup failed: %s\n", path_.c_str());
        }
    }
    Folder(const Folder &) = delete;
    Folder &operator=(const Folder &) = delete;

    std::string path(const std::string &name) const { return path_ + "/" + name; }

    // age 越大越旧
    void add(const std::string &name, int age, int size = kFileSize) const
    {
        std::ofstream(path(name)) << std::string(static_cast<std::size_t>(size), 'x');
        const struct utimbuf times = {1700000000 - age, 1700000000 - age};
        CHECK(::utime(path(name).c_str(), &times) == 0);
    }

    Names names() const
    {
        Names result;
        DIR *dir = ::opendir(path_.c_str());
        while (const dirent *entry = dir ? ::readdir(dir) : nullptr) {
            if (entry->d_name[0] != '.') {
                result.insert(entry->d_name);
            }
        }
        if (dir) {
            ::closedir(dir);
        }
        return result;
    }

    // 只计算录像文件，其他文件视为不占空间
    std::int64_t freeBytes() const
    {
        std::int64_t used = 0;
        for (const std::string &name : names()) {
            struct stat info {};
            if (name.find(".mp4") != std::string::npos && ::lstat(path(name).c_str(), &info) == 0 && S_ISREG(info.st_mode)) {
                used += info.st_size;
            }
        }
        return capacity_ - used;
    }

private:
    std::string path_;
    std::int64_t capacity_;
};

// 启动后等第一次检查完成，返回统计
StorageCleaner::Stats cleanOnce(const Folder &folder, int min_free_files, const std::string &current = "now.mp4")
{
    StorageCleanerConfig config;
    config.mp4_path = folder.path(current);
    config.min_free_bytes = static_cast<std::uint64_t>(min_free_files) * kFileSize;
    config.interval_ms = 60000;
    StorageCleaner cleaner;
    cleaner.start(config, [&](const std::string &) { return folder.freeBytes(); });
    cleaner.finish();  // 等正在进行的检查做完
    return cleaner.stats();
}

void testDeletesOldestFirst()
{
    const Folder folder(10);
    folder.add("b_part000.mp4", 50);  // 按时间排序，不是按名字
    folder.add("a_part000.mp4", 40);
    folder.add("a_part001.mp4", 30);
    for (int i = 0; i < 6; ++i) {
        folder.add("c_part00" + std::to_string(i) + ".mp4", 20 - i);
    }
    folder.add("a.json", 0);
    folder.add("b.json", 0);

    // 已用 9，剩 1，要求剩 3：删最旧的两个就停
    const StorageCleaner::Stats stats = cleanOnce(folder, 3);
    CHECK(stats.deleted_files == 2 && stats.deleted_bytes == 2 * kFileSize && !stats.full);
    const Names names = folder.names();
    CHECK(names.count("b_part000.mp4") == 0 && names.count("a_part000.mp4") == 0);
    CHECK(names.count("a_part001.mp4") == 1 && names.count("c_part000.mp4") == 1);
    // 录像全部删完时才删说明文件
    CHECK(names.count("b.json") == 0 && names.count("a.json") == 1);

    CHECK(cleanOnce(folder, 3).deleted_files == 0);  // 空间够用时不删
}

void testProtectedFiles()
{
    const Folder folder(50);
    const Names kept = {"now_part007.mp4", "now_part008.mp4",              // 正在录的和前一段
                        "old_part000.mp4", "old_part000.keep",             // 重点
                        "old.mp4", "holiday_part1.mp4", "x_part000_copy.mp4", "_part000.mp4",
                        "x_part00a.mp4", "x_part000.mp4.bak", "x_part000.mov"};
    int age = 1000;
    for (const std::string &name : kept) {
        folder.add(name, age--);
    }
    folder.add("outside.txt", 0);
    CHECK(::symlink(folder.path("outside.txt").c_str(), folder.path("link_part000.mp4").c_str()) == 0);
    CHECK(::mkdir(folder.path("dir_part000.mp4").c_str(), 0755) == 0);
    folder.add("now_part006.mp4", 1);  // 当前录像更早的分段可以删
    folder.add("y_part000.mp4", 2);

    const StorageCleaner::Stats stats = cleanOnce(folder, 100);  // 不可能满足，会删掉所有能删的
    CHECK(stats.deleted_files == 2 && stats.full);
    Names expected = kept;
    expected.insert({"outside.txt", "link_part000.mp4", "dir_part000.mp4"});
    CHECK(folder.names() == expected);
}

void testUnknownFreeSpace()
{
    const Folder folder(10);
    folder.add("a_part000.mp4", 10);
    StorageCleanerConfig config;
    config.mp4_path = folder.path("now.mp4");
    config.min_free_bytes = 1000000;
    {
        StorageCleaner cleaner;
        cleaner.start(config, [](const std::string &) { return std::int64_t{-1}; });
        cleaner.finish();
    }
    {
        config.min_free_bytes = 0;  // 默认关闭
        StorageCleaner cleaner;
        cleaner.start(config, [](const std::string &) { return std::int64_t{0}; });
        cleaner.finish();
    }
    CHECK(folder.names() == Names{"a_part000.mp4"});
    CHECK(StorageCleaner::diskFreeBytes(folder.path("")) > 0 && StorageCleaner::diskFreeBytes("/no/such/folder") < 0);
}

// 模拟长时间录像：不断产生新分段，空间始终够用，留下的总是最新的几段
void testKeepsRecording()
{
    const Folder folder(10);
    StorageCleanerConfig config;
    config.mp4_path = folder.path("now.mp4");
    config.min_free_bytes = 3 * kFileSize;
    config.interval_ms = 5;
    StorageCleaner cleaner;
    cleaner.start(config, [&](const std::string &) { return folder.freeBytes(); });
    folder.add("marked_part000.mp4", 1000);
    folder.add("marked_part000.keep", 1000);
    for (int i = 0; i < 40; ++i) {
        char name[32];
        std::snprintf(name, sizeof(name), "now_part%03d.mp4", i);
        folder.add(name, 500 - i);
        const Clock::time_point start = Clock::now();
        while (folder.freeBytes() < 3 * kFileSize && Clock::now() - start < std::chrono::seconds(2)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        CHECK(folder.freeBytes() >= 3 * kFileSize);
    }
    cleaner.finish();
    const Names names = folder.names();
    CHECK(names.count("marked_part000.mp4") == 1 && names.count("now_part039.mp4") == 1);
    CHECK(names.count("now_part034.mp4") == 1 && names.count("now_part033.mp4") == 0);
    CHECK(cleaner.stats().deleted_files == 34 && !cleaner.stats().full);
}

// 系统时间早于最新的录像或录像程序时要提示，几秒的误差不提示
void testClockWarning()
{
    Folder folder(100);
    // 现在是 folder.add 的基准时间之前 age 秒
    const auto at = [&](int age, const std::string &program) {
        return nodes::clockWarning(folder.path(""), std::int64_t{1700000000 - age} * 1000, program);
    };
    CHECK(at(900000, "/nonexistent").empty());  // 没有录像，也查不到程序
    folder.add("a_part000.mp4", 300000);
    folder.add("b.mp4", 200000);
    folder.add("notes.txt", 0);  // 不是录像
    folder.add("program", 100000);
    const std::string program = folder.path("program");
    CHECK(at(200000, "/nonexistent").empty() && at(200055, "/nonexistent").empty() && at(100000, program).empty());
    CHECK(at(200065, "/nonexistent").find("早于已有录像") != std::string::npos);
    CHECK(at(150000, program).find("早于录像程序") != std::string::npos);
    CHECK(nodes::clockWarning("/nonexistent", (1700000000 - 150000) * 1000LL, program).find("早于录像程序") != std::string::npos);
    CHECK(nodes::clockWarning(folder.path(""), std::int64_t{std::time(nullptr)} * 1000).empty());  // 本机现在的时间
}

}  // namespace

int main()
{
    testDeletesOldestFirst();
    testProtectedFiles();
    testUnknownFreeSpace();
    testKeepsRecording();
    testClockWarning();
    std::printf("test_storage_cleaner: checks=%d failures=%d\nresult=%s\n", g_checks, g_failures,
                g_failures ? "fail" : "pass");
    return g_failures ? 1 : 0;
}
