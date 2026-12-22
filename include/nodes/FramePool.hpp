#ifndef RECORD_DEVICE_APP_NODES_FRAME_POOL_HPP
#define RECORD_DEVICE_APP_NODES_FRAME_POOL_HPP

#include "media/MediaFrame.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace nodes {

// 一帧画面的独立副本。info.data 指向 storage，只读。
struct PooledFrame {
    media::MediaFrame info;
    bool is_last = false;
    std::vector<std::uint8_t> storage;
};

using FramePtr = std::shared_ptr<const PooledFrame>;

// 采集和预处理的缓冲会被下一帧覆盖，所以送进队列前要复制。
// 每帧只复制一次，录像、预览、AI 共用；最后一个使用者放手后，内存自动回到池里重复使用，
// 避免每帧重新申请几 MB 到十几 MB 的内存。
class FramePool {
public:
    // 失败时返回空指针并设置 errno
    FramePtr copy(const media::MediaFrame &frame, bool is_last);

    // 池子一共申请过多少帧
    std::size_t allocated() const;

private:
    struct State {
        std::mutex mutex;
        std::vector<std::unique_ptr<PooledFrame>> free;
        std::size_t allocated = 0;
    };
    // 由池子和借出的帧共同持有，池子先析构也没有问题
    std::shared_ptr<State> state_ = std::make_shared<State>();
};

}  // namespace nodes

#endif
