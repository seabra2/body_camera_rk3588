#ifndef RECORD_DEVICE_APP_MIN_DEMO_V4L2_CAPTURE_H
#define RECORD_DEVICE_APP_MIN_DEMO_V4L2_CAPTURE_H

#include <linux/videodev2.h>
#include <stddef.h>
#include <stdint.h>

/*
 * V4L2 摄像头采集，使用 MMAP 流式 I/O，支持单平面和多平面（RKISP）设备。
 *
 * 用法：open -> 循环 { dequeue -> 使用画面 -> requeue } -> close
 *
 * 所有函数失败时返回 -1 并设置 errno，不是线程安全的。
 */

#define V4L2_CAPTURE_MAX_BUFFERS 8U

typedef struct V4L2CaptureBuffer {
    void *start;
    size_t length;
} V4L2CaptureBuffer;

typedef struct V4L2CaptureStats {
    uint64_t frames;  /* 成功取到的帧数 */
    uint64_t dropped; /* 驱动丢掉的帧数，由帧序号的间隔算出 */
    uint64_t corrupt; /* 被跳过的坏帧和残帧数 */
} V4L2CaptureStats;

typedef struct V4L2Capture {
    int fd; /* 未打开时为 -1 */
    enum v4l2_buf_type buffer_type;

    /* 驱动最终接受的格式，可能与请求的不同 */
    uint32_t width;
    uint32_t height;
    uint32_t pixfmt;
    uint32_t bytesperline;
    uint32_t stride_y;
    uint32_t stride_uv;
    size_t sizeimage;  /* 驱动给出的缓冲大小，末尾可能有填充 */
    size_t frame_size; /* 一帧有效数据的大小，包含行填充，不含末尾填充。MJPEG 每帧不同，这里为 0 */

    V4L2CaptureBuffer buffers[V4L2_CAPTURE_MAX_BUFFERS];
    uint32_t buffer_count;
    int streaming;

    V4L2CaptureStats stats;
    uint32_t last_sequence;
    int has_last_sequence;
} V4L2Capture;

/* 从驱动借出的一帧，data 在 requeue 或 close 之后失效 */
typedef struct V4L2CaptureFrame {
    const void *data;
    size_t size;
    uint32_t index;
    uint32_t sequence;
    uint64_t timestamp_ns; /* CLOCK_MONOTONIC */
} V4L2CaptureFrame;

uint32_t v4l2_capture_parse_pixfmt(const char *name);
const char *v4l2_capture_pixfmt_name(uint32_t pixfmt);
/* 没有行填充时一帧的大小，MJPEG 和不支持的格式返回 0 */
size_t v4l2_capture_frame_size(uint32_t width, uint32_t height, uint32_t pixfmt);

/* 打开设备、协商格式并开始采集。失败时已释放全部资源。 */
int v4l2_capture_open(V4L2Capture *capture,
                      const char *device,
                      uint32_t width,
                      uint32_t height,
                      uint32_t pixfmt,
                      uint32_t fps);

/*
 * 等待并借出一帧，坏帧会自动归还并继续等下一帧。timeout_ms 为负表示一直等。
 * 超时 errno 为 ETIMEDOUT；被信号打断为 EINTR，由调用方决定是否退出。
 */
int v4l2_capture_dequeue(V4L2Capture *capture, V4L2CaptureFrame *frame, int timeout_ms);

/* 把借出的帧还给驱动。不归还会让驱动没有缓冲可用。 */
int v4l2_capture_requeue(V4L2Capture *capture, const V4L2CaptureFrame *frame);

/* 停止采集并释放资源，可以重复调用。 */
void v4l2_capture_close(V4L2Capture *capture);

#endif
