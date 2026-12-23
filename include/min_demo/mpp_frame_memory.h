#ifndef RECORD_DEVICE_APP_MIN_DEMO_MPP_FRAME_MEMORY_H
#define RECORD_DEVICE_APP_MIN_DEMO_MPP_FRAME_MEMORY_H

#include <stddef.h>

/*
 * CPU 和编码器都能直接访问的画面内存。画面写在这里，编码时就不用再复制一次。
 * 内存带 CPU 缓存（预览和 AI 要反复读取），所以 CPU 写之前和写完后都要同步，
 * 否则编码器可能读到旧数据。
 * 返回 int 的函数失败时返回 -1。
 */

/* 失败时返回 NULL */
void *mpp_frame_memory_open(void);
/* 必须在所有画面都释放之后调用 */
void mpp_frame_memory_close(void *memory);

/* 申请 size 字节并清零，*data 是 CPU 使用的地址。失败时返回 NULL */
void *mpp_frame_memory_alloc(void *memory, size_t size, void **data);
void mpp_frame_memory_free(void *buffer);

int mpp_frame_memory_begin_write(void *buffer);
int mpp_frame_memory_end_write(void *buffer);

#endif
