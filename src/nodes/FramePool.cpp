#include "nodes/FramePool.hpp"

#include <cerrno>
#include <cstring>
#include <new>
#include <utility>

namespace nodes {

FramePtr FramePool::copy(const media::MediaFrame &frame, bool is_last)
{
    if (!frame.data || frame.size == 0U) {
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
        item->storage.resize(frame.size);
        std::memcpy(item->storage.data(), frame.data, frame.size);
        item->info = frame;
        item->info.data = item->storage.data();
        item->is_last = is_last;

        const std::shared_ptr<State> state = state_;
        return FramePtr(item.release(), [state](const PooledFrame *used) {
            std::unique_ptr<PooledFrame> owned(const_cast<PooledFrame *>(used));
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
