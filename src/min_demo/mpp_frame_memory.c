#include "min_demo/mpp_frame_memory.h"

#include <string.h>

#include <rockchip/mpp_buffer.h>

void *mpp_frame_memory_open(void)
{
    /* 普通内存（MPP_BUFFER_TYPE_NORMAL）编码器不能直接读取，不在这里尝试 */
    static const RK_U32 types[] = {MPP_BUFFER_TYPE_DRM, MPP_BUFFER_TYPE_DMA_HEAP, MPP_BUFFER_TYPE_ION};
    size_t i;

    for (i = 0U; i < sizeof(types) / sizeof(types[0]); ++i) {
        MppBufferGroup group = NULL;

        if (mpp_buffer_group_get_internal(&group, (MppBufferType)(types[i] | MPP_BUFFER_FLAGS_CACHABLE)) == MPP_OK) {
            return group;
        }
    }
    return NULL;
}

void mpp_frame_memory_close(void *memory)
{
    if (memory) {
        mpp_buffer_group_put(memory);
    }
}

void *mpp_frame_memory_alloc(void *memory, size_t size, void **data)
{
    MppBuffer buffer = NULL;

    *data = NULL;
    if (!memory || mpp_buffer_get(memory, &buffer, size) != MPP_OK || !buffer) {
        return NULL;
    }
    *data = mpp_buffer_get_ptr(buffer);
    /* 画面后面的对齐填充区以后不会再写，在这里清零一次 */
    if (*data && mpp_frame_memory_begin_write(buffer) == 0) {
        memset(*data, 0, size);
        if (mpp_frame_memory_end_write(buffer) == 0) {
            return buffer;
        }
    }
    mpp_buffer_put(buffer);
    *data = NULL;
    return NULL;
}

void mpp_frame_memory_free(void *buffer)
{
    if (buffer) {
        mpp_buffer_put(buffer);
    }
}

int mpp_frame_memory_begin_write(void *buffer)
{
    return mpp_buffer_sync_begin(buffer) == MPP_OK ? 0 : -1;
}

int mpp_frame_memory_end_write(void *buffer)
{
    return mpp_buffer_sync_end(buffer) == MPP_OK ? 0 : -1;
}
