#include "nodes/FramePool.hpp"

#include <cerrno>
#include <new>
#include <utility>

namespace nodes {

PooledFrame::PooledFrame(std::shared_ptr<FrameMemory> memory, std::size_t size) : memory_(std::move(memory)), capacity_(size)
{
    if (memory_) {
        block_ = memory_->allocate(size);
    }
    if (block_.handle) {
        data_ = static_cast<std::uint8_t *>(block_.data);
    } else {
        storage_.resize(size);
        data_ = storage_.data();
    }
}

PooledFrame::~PooledFrame()
{
    if (block_.handle) {
        memory_->release(block_);
    }
}

void PooledFrame::beginWrite()
{
    info = {};
    info.data = data_;
    info.size = capacity_;
    is_last = false;
    synced_ = block_.handle && memory_->beginWrite(block_);
}

void PooledFrame::endWrite()
{
    // 同步失败时 CPU 看到的内容仍然是对的，只是不能让硬件直接读
    const bool ended = block_.handle && memory_->endWrite(block_);
    info.buffer = synced_ && ended && info.data == data_ ? block_.handle : nullptr;
}

std::shared_ptr<PooledFrame> FramePool::acquire(std::size_t size)
{
    if (size == 0U) {
        errno = EINVAL;
        return nullptr;
    }

    std::unique_ptr<PooledFrame> item;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (!state_->free.empty()) {
            item = std::move(state_->free.back());
            state_->free.pop_back();
        } else {
            ++state_->allocated;
        }
    }

    try {
        if (!item || item->capacity() < size) {
            item.reset();  // 先释放旧的，再申请大的
            item = std::make_unique<PooledFrame>(memory_, size);
        }
        item->beginWrite();

        const std::shared_ptr<State> state = state_;
        return std::shared_ptr<PooledFrame>(item.release(), [state](PooledFrame *used) {
            std::unique_ptr<PooledFrame> owned(used);
            std::lock_guard<std::mutex> lock(state->mutex);
            state->free.push_back(std::move(owned));
        });
    } catch (const std::bad_alloc &) {
        errno = ENOMEM;
        return nullptr;
    }
}

std::size_t FramePool::allocated() const
{
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->allocated;
}

}  // namespace nodes
