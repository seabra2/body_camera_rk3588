#ifndef RECORD_DEVICE_APP_NODES_ADTS_SPLITTER_HPP
#define RECORD_DEVICE_APP_NODES_ADTS_SPLITTER_HPP

#include <cstddef>
#include <cstdint>
#include <vector>

namespace nodes {

// 把连续的 AAC（ADTS 封装）字节流切成完整的帧。
// 管道读到的数据在哪里断开是不确定的，而新连接的推流必须从帧边界开始。
class AdtsSplitter {
public:
    template <typename Callback>
    void feed(const std::uint8_t *data, std::size_t size, Callback &&on_frame)
    {
        pending_.insert(pending_.end(), data, data + size);
        std::size_t pos = 0;
        while (pending_.size() - pos >= kHeaderSize) {
            const std::uint8_t *head = pending_.data() + pos;
            const std::size_t length = frameLength(head);
            if (length < kHeaderSize) {
                ++pos;  // 不是帧头，逐字节寻找下一个同步字
                continue;
            }
            if (pending_.size() - pos < length) {
                break;
            }
            on_frame(head, length);
            pos += length;
        }
        pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(pos));
    }

private:
    static constexpr std::size_t kHeaderSize = 7;

    // 帧长占 13 位，跨第 3～5 字节，包含帧头。不是合法帧头时返回 0。
    static std::size_t frameLength(const std::uint8_t *head)
    {
        if (head[0] != 0xFFU || (head[1] & 0xF6U) != 0xF0U) {
            return 0;
        }
        return (static_cast<std::size_t>(head[3] & 0x03U) << 11U) | (static_cast<std::size_t>(head[4]) << 3U) |
               (static_cast<std::size_t>(head[5]) >> 5U);
    }

    std::vector<std::uint8_t> pending_;
};

}  // namespace nodes

#endif
