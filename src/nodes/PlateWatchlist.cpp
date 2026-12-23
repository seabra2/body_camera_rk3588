#include "nodes/PlateWatchlist.hpp"

#include "nodes/PlateVoter.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace nodes {

namespace {

// 去掉首尾空白，以及表格软件加在整个单元格外面的引号
std::string cell(const std::string &text)
{
    const std::size_t begin = text.find_first_not_of(" \t\r");
    if (begin == std::string::npos) {
        return "";
    }
    std::string value = text.substr(begin, text.find_last_not_of(" \t\r") - begin + 1U);
    if (value.size() >= 2U && value.front() == '"' && value.back() == '"') {
        value = value.substr(1U, value.size() - 2U);
        for (std::size_t pos = 0; (pos = value.find("\"\"", pos)) != std::string::npos; ++pos) {
            value.erase(pos, 1U);
        }
    }
    return value;
}

// 名单可能是别的编码（例如表格软件默认的 GBK），原因要写进 JSON，必须是正确的 UTF-8
bool isUtf8(const std::string &text)
{
    std::size_t rest = 0;
    for (const char ch : text) {
        const auto byte = static_cast<unsigned char>(ch);
        if (rest > 0U) {
            if ((byte & 0xC0U) != 0x80U) {
                return false;
            }
            --rest;
        } else if (byte >= 0x80U) {
            rest = byte >= 0xF0U && byte < 0xF5U ? 3U : byte >= 0xE0U && byte < 0xF0U ? 2U : byte >= 0xC2U && byte < 0xE0U ? 1U : 0U;
            if (rest == 0U) {
                return false;
            }
        }
    }
    return rest == 0U;
}

}  // namespace

bool PlateWatchlist::load(const std::string &path)
{
    reasons_.clear();
    std::ifstream file(path);
    if (!file) {
        std::fprintf(stderr, "plate: cannot open watchlist %s: %s\n", path.c_str(), std::strerror(errno));
        return false;
    }

    std::string line;
    for (unsigned number = 1; std::getline(file, line); ++number) {
        if (number == 1U && line.compare(0, 3, "\xEF\xBB\xBF") == 0) {
            line.erase(0, 3);
        }
        const std::size_t comma = line.find(',');
        const std::string plate = cell(line.substr(0, comma));
        const std::string reason = comma == std::string::npos ? "" : cell(line.substr(comma + 1U));
        if (plate.empty() ? reason.empty() : plate[0] == '#' || (number == 1U && plate == "车牌号")) {
            continue;
        }
        if (!isUtf8(line)) {
            std::fprintf(stderr, "plate: watchlist line %u ignored, not UTF-8\n", number);
        } else if (!isCompletePlate(plate)) {
            std::fprintf(stderr, "plate: watchlist line %u ignored, bad plate: %s\n", number, plate.c_str());
        } else if (!reasons_.emplace(plate, reason).second) {
            std::fprintf(stderr, "plate: watchlist line %u ignored, duplicate plate: %s\n", number, plate.c_str());
        }
    }
    std::printf("plate: watchlist %s, %zu plates\n", path.c_str(), reasons_.size());
    return true;
}

const std::string *PlateWatchlist::find(const std::string &plate) const
{
    const auto found = reasons_.find(plate);
    return found == reasons_.end() ? nullptr : &found->second;
}

}  // namespace nodes
