#ifndef RECORD_DEVICE_APP_NODES_FRAME_POOL_HPP
#define RECORD_DEVICE_APP_NODES_FRAME_POOL_HPP

#include "media/MediaFrame.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace nodes {

// 硬件也能直接读取的画面内存。handle 是硬件使用的句柄，data 是 CPU 使用的地址。
class FrameMemory {
public:
    struct Block {
        void *handle = nullptr;
        void *data = nullptr;
    };

    virtual ~FrameMemory() = default;
    virtual Block allocate(std::size_t size) = 0;  // 失败时 handle 为空
    virtual void release(const Block &block) = 0;
    // CPU 写画面之前和写完之后调用，保证硬件读到的是最新内容
    virtual bool beginWrite(const Block &block) = 0;
    virtual bool endWrite(const Block &block) = 0;
};

// 一帧画面，info.data 指向 data()。写好、调用 endWrite() 并送进队列之后就不能再改。
class PooledFrame {
public:
    PooledFrame(std::shared_ptr<FrameMemory> memory, std::size_t size);
    ~PooledFrame();

    PooledFrame(const PooledFrame &) = delete;
    PooledFrame &operator=(const PooledFrame &) = delete;

    std::uint8_t *data() { return data_; }
    std::size_t capacity() const { return capacity_; }

    void beginWrite();
    // 写完后调用，info 要先填好。硬件可以直接读取这一帧时，info.buffer 是它的句柄，否则为空
    void endWrite();

    media::MediaFrame info;
    bool is_last = false;

private:
    std::shared_ptr<FrameMemory> memory_;
    FrameMemory::Block block_;
    std::vector<std::uint8_t> storage_;  // 没有硬件内存时使用
    std::uint8_t *data_ = nullptr;
    std::size_t capacity_ = 0;
    bool synced_ = false;
};

using FramePtr = std::shared_ptr<const PooledFrame>;

// 采集和预处理直接把画面写到这里，录像、预览、AI 共用同一份，不再各自复制。
// 最后一个使用者放手后，内存自动回到池里重复使用，避免每帧重新申请几 MB 到十几 MB 的内存。
class FramePool {
public:
    // 之后新申请的画面使用这种内存，申请不到时改用普通内存。为空表示只用普通内存
    void setMemory(std::shared_ptr<FrameMemory> memory) { memory_ = std::move(memory); }

    // 取一块至少 size 字节的内存，由调用方写入画面、填写 info，再调用 endWrite()。
    // 里面可能有上一帧的内容。失败时返回空指针并设置 errno
    std::shared_ptr<PooledFrame> acquire(std::size_t size);

    // 池子一共申请过多少帧
    std::size_t allocated() const;

private:
    struct State {
        std::mutex mutex;
        std::vector<std::unique_ptr<PooledFrame>> free;
        std::size_t allocated = 0;
    };
    std::shared_ptr<FrameMemory> memory_;
    // 由池子和借出的帧共同持有，池子先析构也没有问题
    std::shared_ptr<State> state_ = std::make_shared<State>();
};

}  // namespace nodes

#endif
