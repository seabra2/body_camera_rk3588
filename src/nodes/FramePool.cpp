#include "nodes/FramePool.hpp"

#include <cerrno>
#include <new>
#include <utility>

namespace nodes {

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
        if (!item) {
            item = std::make_unique<PooledFrame>();
        }
        item->storage.resize(size);
        item->info = {};
        item->info.data = item->storage.data();
        item->info.size = size;
        item->is_last = false;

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
