#ifndef RECORD_DEVICE_APP_NODES_PLATE_WATCHLIST_HPP
#define RECORD_DEVICE_APP_NODES_PLATE_WATCHLIST_HPP

#include <cstddef>
#include <string>
#include <unordered_map>

namespace nodes {

// 重点车辆名单。CSV 文件，每行是“车牌号,原因”，UTF-8 编码，第一行可以是标题；空行和 # 开头的行跳过。
class PlateWatchlist {
public:
    // 文件打不开时返回 false。有错的行只提示并跳过，其余照常使用
    bool load(const std::string &path);

    // 车牌号完全一致才算命中，返回原因；没有命中时返回空指针
    const std::string *find(const std::string &plate) const;

    std::size_t size() const { return reasons_.size(); }

private:
    std::unordered_map<std::string, std::string> reasons_;
};

}  // namespace nodes

#endif
