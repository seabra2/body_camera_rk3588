#ifndef RECORD_DEVICE_APP_TESTS_FAKE_MPP_H
#define RECORD_DEVICE_APP_TESTS_FAKE_MPP_H

#include <stddef.h>
#include <stdint.h>

/* 假的 MPP 库：只实现编码器封装用到的函数，记录收到的参数，并能让指定步骤失败 */
typedef struct FakeMpp {
    /* 行为 */
    const char *fail; /* 返回失败的步骤名，NULL 表示都成功 */
    int partitions;   /* 每帧分几段输出，0 表示整帧输出 */
    int hang;         /* 模拟硬件没有响应 */
    int first_usable_allocator;

    /* 记录 */
    int contexts, groups, buffers, packets, frames, configs; /* 尚未释放的对象数 */
    int buffers_released_before_context;
    int frame_memory_buffers; /* 其中带 CPU 缓存、给共用画面使用的缓冲 */
    int unsynced_submits;     /* 送去编码时，CPU 写入的内容还没有同步 */
    int input_timeout, output_timeout;
    int submitted, last_eos;
    int64_t last_pts;
    uint32_t hor_stride, ver_stride;
    size_t buffer_size;
    const uint8_t *input;
    int bitrate, bitrate_max, bitrate_min, gop, fps, level, coding, header_mode, h264_options, range;
} FakeMpp;

extern FakeMpp fake_mpp;

#endif
