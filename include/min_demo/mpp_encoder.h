#ifndef RECORD_DEVICE_APP_MIN_DEMO_MPP_ENCODER_H
#define RECORD_DEVICE_APP_MIN_DEMO_MPP_ENCODER_H

#include <stddef.h>
#include <stdint.h>

/*
 * Rockchip MPP 硬件编码封装：送入一帧 NV12，同步取回这一帧的码流。
 * 所有函数失败时返回 -1 并设置 errno，不是线程安全的。
 */

typedef enum MppEncoderCodec {
    MPP_ENCODER_CODEC_H264 = 0,
    MPP_ENCODER_CODEC_H265 = 1,
} MppEncoderCodec;

typedef struct MppEncoderConfig {
    MppEncoderCodec codec;
    uint32_t width;  /* 必须是偶数 */
    uint32_t height; /* 必须是偶数 */
    uint32_t fps;
    uint32_t gop;
    uint32_t bitrate;
    uint32_t pixfmt; /* 只支持 V4L2_PIX_FMT_NV12 */
    int limited_range; /* 亮度是 16～235，0 表示 0～255。写进码流，告诉播放器怎样显示 */
} MppEncoderConfig;

typedef struct MppEncoder {
    MppEncoderConfig config;
    void *ctx;
    void *mpi;
    void *buffer_group;
    void *frame_buffer;   /* 送给硬件的输入图像 */
    void *packet_buffer;  /* 硬件写出的码流 */
    void *pending_packet; /* 已交给编码器、还没取回的输出包 */
    uint32_t hor_stride;  /* 硬件要求的行宽，不小于 width */
    uint32_t ver_stride;
    size_t frame_size;  /* 输入帧大小，没有行填充 */
    size_t buffer_size;     /* 硬件要求的输入缓冲大小，不小于 frame_size */
    uint64_t direct_frames; /* 没有复制、直接编码的帧数 */
} MppEncoder;

/* data 只在回调期间有效。返回非 0 会中止编码。 */
typedef int (*MppEncoderPacketCallback)(void *opaque, const void *data, size_t size, int eos);

const char *mpp_encoder_codec_name(MppEncoderCodec codec);

/* 失败时已释放全部资源 */
int mpp_encoder_open(MppEncoder *encoder, const MppEncoderConfig *config);
/* 取编码参数头（SPS/PPS），在第一帧之前调用 */
int mpp_encoder_write_headers(MppEncoder *encoder, MppEncoderPacketCallback callback, void *opaque);
/* 行宽已经对齐，画面可以不复制就直接编码 */
int mpp_encoder_accepts_direct(const MppEncoder *encoder);
/*
 * raw_frame 是没有行填充的 NV12。硬件长时间没有响应时 errno 为 ETIMEDOUT。
 * raw_buffer 是 raw_frame 所在的 MPP 缓冲（mpp_frame_memory_alloc 的返回值），满足硬件要求时直接编码；
 * 不满足或为 NULL 时先复制。
 */
int mpp_encoder_encode_frame(MppEncoder *encoder,
                             const void *raw_frame,
                             size_t raw_size,
                             void *raw_buffer,
                             int eos,
                             int64_t pts_ms,
                             MppEncoderPacketCallback callback,
                             void *opaque);
void mpp_encoder_close(MppEncoder *encoder);

#endif
