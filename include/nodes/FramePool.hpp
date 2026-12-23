#ifndef RECORD_DEVICE_APP_NODES_FRAME_POOL_HPP
#define RECORD_DEVICE_APP_NODES_FRAME_POOL_HPP

#include "media/MediaFrame.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace nodes {

// 一帧画面，info.data 指向 storage。写好并送进队列之后就不能再改。
struct PooledFrame {
    media::MediaFrame info;
    bool is_last = false;
    std::vector<std::uint8_t> storage;
};

using FramePtr = std::shared_ptr<const PooledFrame>;

// 采集和预处理直接把画面写到这里，录像、预览、AI 共用同一份，不再各自复制。
// 最后一个使用者放手后，内存自动回到池里重复使用，避免每帧重新申请几 MB 到十几 MB 的内存。
class FramePool {
public:
    // 取一块 size 字节的内存，由调用方写入画面、填写 info。里面可能有上一帧的内容。
    // 失败时返回空指针并设置 errno
    std::shared_ptr<PooledFrame> acquire(std::size_t size);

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
