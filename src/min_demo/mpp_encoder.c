#include "min_demo/mpp_encoder.h"

#include "min_demo/v4l2_capture.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <rockchip/mpp_buffer.h>
#include <rockchip/mpp_frame.h>
#include <rockchip/mpp_meta.h>
#include <rockchip/mpp_packet.h>
#include <rockchip/rk_mpi.h>
#include <rockchip/rk_venc_cfg.h>
#include <rockchip/rk_venc_cmd.h>

/* 单帧编码的最长等待时间。正常只要几十毫秒，超过说明硬件或驱动卡住了。 */
#define ENCODE_TIMEOUT_MS 2000

static uint32_t align_up(uint32_t value, uint32_t align)
{
    return (value + align - 1U) & ~(align - 1U);
}

const char *mpp_encoder_codec_name(MppEncoderCodec codec)
{
    return codec == MPP_ENCODER_CODEC_H265 ? "h265" : "h264";
}

/* ---------- 编码参数 ---------- */

/* H.264 level 限定了解码器需要支持的分辨率和帧率，标低了播放器可能拒绝播放 */
static int h264_level(uint32_t width, uint32_t height, uint32_t fps)
{
    const uint64_t pixels_per_sec = (uint64_t)width * height * fps;

    if (width >= 3840U || height >= 2160U || pixels_per_sec > 1920ULL * 1080ULL * 60ULL) {
        return 51;
    }
    return pixels_per_sec > 1920ULL * 1080ULL * 30ULL ? 42 : 40;
}

typedef struct EncoderOption {
    const char *key;
    RK_S32 value;
} EncoderOption;

static int set_options(MppEncCfg cfg, const EncoderOption *options, size_t count)
{
    size_t i;

    for (i = 0U; i < count; ++i) {
        if (mpp_enc_cfg_set_s32(cfg, options[i].key, options[i].value) != MPP_OK) {
            fprintf(stderr, "mpp_encoder: cannot set %s=%d\n", options[i].key, options[i].value);
            return -1;
        }
    }
    return 0;
}

static int apply_config(MppEncoder *encoder, MppCodingType coding)
{
    const MppEncoderConfig *config = &encoder->config;
    MppApi *mpi = encoder->mpi;
    MppEncHeaderMode header_mode = MPP_ENC_HEADER_MODE_EACH_IDR;
    MppEncSeiMode sei_mode = MPP_ENC_SEI_MODE_DISABLE;
    MppEncCfg cfg = NULL;
    int rc = -1;
    const EncoderOption common[] = {
        {"codec:type", (RK_S32)coding},
        {"prep:width", (RK_S32)config->width},
        {"prep:height", (RK_S32)config->height},
        {"prep:hor_stride", (RK_S32)encoder->hor_stride},
        {"prep:ver_stride", (RK_S32)encoder->ver_stride},
        {"prep:format", MPP_FMT_YUV420SP},
        {"prep:range", MPP_FRAME_RANGE_JPEG},
        /* 恒定码率，允许在目标值上下 1/16 内浮动 */
        {"rc:mode", MPP_ENC_RC_MODE_CBR},
        {"rc:bps_target", (RK_S32)config->bitrate},
        {"rc:bps_max", (RK_S32)(config->bitrate / 16U * 17U)},
        {"rc:bps_min", (RK_S32)(config->bitrate / 16U * 15U)},
        {"rc:fps_in_flex", 0},
        {"rc:fps_in_num", (RK_S32)config->fps},
        {"rc:fps_in_denorm", 1},
        {"rc:fps_out_flex", 0},
        {"rc:fps_out_num", (RK_S32)config->fps},
        {"rc:fps_out_denorm", 1},
        {"rc:gop", (RK_S32)config->gop},
        {"rc:qp_init", -1},
        {"rc:qp_max", 51},
        {"rc:qp_min", 10},
        {"rc:qp_max_i", 51},
        {"rc:qp_min_i", 10},
        {"rc:qp_ip", 2},
    };
    const EncoderOption h264[] = {
        {"h264:profile", 100}, /* High */
        {"h264:level", h264_level(config->width, config->height, config->fps)},
        {"h264:stream_type", 0},
        {"h264:cabac_en", 1},
        {"h264:cabac_idc", 0},
        {"h264:trans8x8", 1},
    };

    if (mpp_enc_cfg_init(&cfg) != MPP_OK) {
        fprintf(stderr, "mpp_encoder: mpp_enc_cfg_init failed\n");
        return -1;
    }
    if (mpi->control(encoder->ctx, MPP_ENC_GET_CFG, cfg) != MPP_OK) {
        fprintf(stderr, "mpp_encoder: MPP_ENC_GET_CFG failed\n");
    } else if (set_options(cfg, common, sizeof(common) / sizeof(common[0])) == 0 &&
               (coding != MPP_VIDEO_CodingAVC || set_options(cfg, h264, sizeof(h264) / sizeof(h264[0])) == 0)) {
        /* 每个关键帧都带参数头，推流的观看者中途加入或断线重连后才能解码 */
        if (mpi->control(encoder->ctx, MPP_ENC_SET_CFG, cfg) != MPP_OK ||
            mpi->control(encoder->ctx, MPP_ENC_SET_HEADER_MODE, &header_mode) != MPP_OK ||
            mpi->control(encoder->ctx, MPP_ENC_SET_SEI_CFG, &sei_mode) != MPP_OK) {
            fprintf(stderr, "mpp_encoder: encoder rejected the configuration\n");
        } else {
            rc = 0;
        }
    }
    mpp_enc_cfg_deinit(cfg);
    return rc;
}

/* ---------- 打开和关闭 ---------- */

static int allocate_buffers(MppEncoder *encoder)
{
    static const MppBufferType types[] = {
        MPP_BUFFER_TYPE_DRM, MPP_BUFFER_TYPE_DMA_HEAP, MPP_BUFFER_TYPE_ION, MPP_BUFFER_TYPE_NORMAL};
    MppBufferGroup group = NULL;
    MppBuffer frame = NULL;
    MppBuffer packet = NULL;
    void *pixels;
    size_t i;

    /* 不同内核提供的物理内存分配器不同，依次尝试 */
    for (i = 0U; i < sizeof(types) / sizeof(types[0]) && !group; ++i) {
        if (mpp_buffer_group_get_internal(&group, types[i]) != MPP_OK) {
            group = NULL;
        }
    }
    encoder->buffer_group = group;
    if (!group) {
        fprintf(stderr, "mpp_encoder: no usable buffer allocator\n");
        return -1;
    }
    if (mpp_buffer_get(group, &frame, encoder->buffer_size) != MPP_OK) {
        frame = NULL;
    }
    if (mpp_buffer_get(group, &packet, encoder->buffer_size) != MPP_OK) {
        packet = NULL;
    }
    encoder->frame_buffer = frame;
    encoder->packet_buffer = packet;
    pixels = frame ? mpp_buffer_get_ptr(frame) : NULL;
    if (!packet || !pixels) {
        fprintf(stderr, "mpp_encoder: cannot allocate %zu byte buffers\n", encoder->buffer_size);
        return -1;
    }
    /* 对齐产生的填充区每帧都一样，在这里清零一次即可 */
    memset(pixels, 0, encoder->buffer_size);
    return 0;
}

int mpp_encoder_open(MppEncoder *encoder, const MppEncoderConfig *config)
{
    MppPollType timeout = (MppPollType)ENCODE_TIMEOUT_MS;
    MppCodingType coding;
    MppCtx ctx = NULL;
    MppApi *mpi = NULL;

    if (!encoder || !config) {
        errno = EINVAL;
        return -1;
    }

    memset(encoder, 0, sizeof(*encoder));
    if (config->pixfmt != V4L2_PIX_FMT_NV12) {
        fprintf(stderr, "mpp_encoder: only NV12 input is supported\n");
        errno = ENOTSUP;
        return -1;
    }
    if (config->width == 0U || config->height == 0U || (config->width % 2U) != 0U || (config->height % 2U) != 0U) {
        fprintf(stderr, "mpp_encoder: invalid size %ux%u\n", config->width, config->height);
        errno = EINVAL;
        return -1;
    }

    encoder->config = *config;
    encoder->config.fps = config->fps ? config->fps : 30U;
    encoder->config.gop = config->gop ? config->gop : encoder->config.fps;
    encoder->config.bitrate = config->bitrate ? config->bitrate : 1000000U;
    encoder->hor_stride = align_up(config->width, 16U);
    encoder->ver_stride = config->height;
    encoder->frame_size = v4l2_capture_frame_size(config->width, config->height, config->pixfmt);
    encoder->buffer_size = v4l2_capture_frame_size(
        align_up(config->width, 64U), align_up(config->height, 64U), config->pixfmt);

    coding = config->codec == MPP_ENCODER_CODEC_H265 ? MPP_VIDEO_CodingHEVC : MPP_VIDEO_CodingAVC;
    if (mpp_check_support_format(MPP_CTX_ENC, coding) != MPP_OK) {
        fprintf(stderr, "mpp_encoder: %s is not supported on this platform\n", mpp_encoder_codec_name(config->codec));
        errno = ENOTSUP;
        return -1;
    }
    if (mpp_create(&ctx, &mpi) != MPP_OK) {
        fprintf(stderr, "mpp_encoder: mpp_create failed\n");
        errno = EIO;
        return -1;
    }
    encoder->ctx = ctx;
    encoder->mpi = mpi;

    /* 有限等待：硬件卡死时返回错误，而不是让录像线程永远停住 */
    if (mpi->control(ctx, MPP_SET_INPUT_TIMEOUT, &timeout) != MPP_OK ||
        mpi->control(ctx, MPP_SET_OUTPUT_TIMEOUT, &timeout) != MPP_OK ||
        mpp_init(ctx, MPP_CTX_ENC, coding) != MPP_OK) {
        fprintf(stderr, "mpp_encoder: encoder initialization failed\n");
        goto fail;
    }
    if (apply_config(encoder, coding) != 0 || allocate_buffers(encoder) != 0) {
        goto fail;
    }

    printf("mpp_encoder: %s %ux%u@%u stride=%ux%u bitrate=%u gop=%u\n",
           mpp_encoder_codec_name(config->codec),
           config->width,
           config->height,
           encoder->config.fps,
           encoder->hor_stride,
           encoder->ver_stride,
           encoder->config.bitrate,
           encoder->config.gop);
    return 0;

fail:
    mpp_encoder_close(encoder);
    errno = EIO;
    return -1;
}

void mpp_encoder_close(MppEncoder *encoder)
{
    if (!encoder) {
        return;
    }

    /* 先销毁编码器，确保硬件不再访问缓冲，之后才能释放 */
    if (encoder->ctx) {
        mpp_destroy(encoder->ctx);
    }
    if (encoder->pending_packet) {
        mpp_packet_deinit(&encoder->pending_packet);
    }
    if (encoder->frame_buffer) {
        mpp_buffer_put(encoder->frame_buffer);
    }
    if (encoder->packet_buffer) {
        mpp_buffer_put(encoder->packet_buffer);
    }
    if (encoder->buffer_group) {
        mpp_buffer_group_put(encoder->buffer_group);
    }
    memset(encoder, 0, sizeof(*encoder));
}

/* ---------- 编码 ---------- */

static int emit_packet(MppPacket packet, MppEncoderPacketCallback callback, void *opaque)
{
    return callback(opaque, mpp_packet_get_pos(packet), mpp_packet_get_length(packet), (int)mpp_packet_get_eos(packet));
}

int mpp_encoder_write_headers(MppEncoder *encoder, MppEncoderPacketCallback callback, void *opaque)
{
    MppPacket packet = NULL;
    int rc = 0;

    if (!encoder || !encoder->ctx || !callback) {
        errno = EINVAL;
        return -1;
    }

    if (mpp_packet_init_with_buffer(&packet, encoder->packet_buffer) != MPP_OK) {
        errno = ENOMEM;
        return -1;
    }
    /* 长度清零表示这是一个等待填写的输出包 */
    mpp_packet_set_length(packet, 0U);
    if (((MppApi *)encoder->mpi)->control(encoder->ctx, MPP_ENC_GET_HDR_SYNC, packet) != MPP_OK) {
        fprintf(stderr, "mpp_encoder: cannot get stream headers\n");
        errno = EIO;
        rc = -1;
    } else if (mpp_packet_get_length(packet) > 0U && emit_packet(packet, callback, opaque) != 0) {
        rc = -1;
    }
    mpp_packet_deinit(&packet);
    return rc;
}

/* 把紧密排列的 NV12 复制到硬件缓冲，按硬件要求的行宽摆放 */
static void copy_input(const MppEncoder *encoder, const uint8_t *src)
{
    const uint32_t width = encoder->config.width;
    const uint32_t height = encoder->config.height;
    uint8_t *dst = mpp_buffer_get_ptr(encoder->frame_buffer);
    uint32_t row;

    if (encoder->hor_stride == width) {
        memcpy(dst, src, encoder->frame_size);
        return;
    }
    /* Y 有 height 行，UV 有 height/2 行，行宽相同且紧跟在 Y 之后 */
    for (row = 0U; row < height + (height / 2U); ++row) {
        memcpy(dst + ((size_t)row * encoder->hor_stride), src + ((size_t)row * width), width);
    }
}

int mpp_encoder_accepts_direct(const MppEncoder *encoder)
{
    return encoder && encoder->ctx && encoder->hor_stride == encoder->config.width;
}

static int can_encode_directly(const MppEncoder *encoder, const void *raw_frame, MppBuffer buffer)
{
    return buffer && mpp_encoder_accepts_direct(encoder) && mpp_buffer_get_ptr(buffer) == raw_frame &&
           mpp_buffer_get_size(buffer) >= encoder->buffer_size;
}

static int submit_frame(MppEncoder *encoder, MppBuffer input, int eos, int64_t pts_ms)
{
    MppFrame frame = NULL;
    MppPacket packet = NULL;
    int rc = -1;

    if (mpp_frame_init(&frame) != MPP_OK) {
        errno = ENOMEM;
        return -1;
    }
    mpp_frame_set_width(frame, encoder->config.width);
    mpp_frame_set_height(frame, encoder->config.height);
    mpp_frame_set_hor_stride(frame, encoder->hor_stride);
    mpp_frame_set_ver_stride(frame, encoder->ver_stride);
    mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
    mpp_frame_set_pts(frame, pts_ms);
    mpp_frame_set_eos(frame, eos ? 1U : 0U);
    mpp_frame_set_buffer(frame, input);
    mpp_frame_set_buf_size(frame, encoder->buffer_size);

    /* 指定输出写到自己的缓冲，省去编码器内部再分配 */
    if (mpp_packet_init_with_buffer(&packet, encoder->packet_buffer) != MPP_OK) {
        fprintf(stderr, "mpp_encoder: cannot create output packet\n");
    } else {
        mpp_packet_set_length(packet, 0U);
        encoder->pending_packet = packet;
        if (mpp_meta_set_packet(mpp_frame_get_meta(frame), KEY_OUTPUT_PACKET, packet) != MPP_OK ||
            ((MppApi *)encoder->mpi)->encode_put_frame(encoder->ctx, frame) != MPP_OK) {
            fprintf(stderr, "mpp_encoder: cannot submit frame\n");
        } else {
            rc = 0;
        }
    }
    mpp_frame_deinit(&frame);
    if (rc != 0) {
        errno = EIO;
    }
    return rc;
}

static int receive_packets(MppEncoder *encoder, MppEncoderPacketCallback callback, void *opaque)
{
    int last = 0;

    while (!last) {
        MppPacket packet = NULL;
        int rc;

        if (((MppApi *)encoder->mpi)->encode_get_packet(encoder->ctx, &packet) != MPP_OK) {
            fprintf(stderr, "mpp_encoder: cannot get encoded packet\n");
            errno = EIO;
            return -1;
        }
        if (!packet) {
            /* 等待超时也返回 MPP_OK，只是没有数据 */
            fprintf(stderr, "mpp_encoder: hardware did not respond in %d ms\n", ENCODE_TIMEOUT_MS);
            errno = ETIMEDOUT;
            return -1;
        }
        /* 取回的就是提交时交出去的那个包，所有权回到这里 */
        encoder->pending_packet = NULL;

        /* 一帧可能分成几段输出，取到最后一段为止 */
        last = !mpp_packet_is_partition(packet) || mpp_packet_is_eoi(packet) || mpp_packet_get_eos(packet);
        rc = emit_packet(packet, callback, opaque);
        mpp_packet_deinit(&packet);
        if (rc != 0) {
            return -1;
        }
    }
    return 0;
}

int mpp_encoder_encode_frame(MppEncoder *encoder,
                             const void *raw_frame,
                             size_t raw_size,
                             void *raw_buffer,
                             int eos,
                             int64_t pts_ms,
                             MppEncoderPacketCallback callback,
                             void *opaque)
{
    MppBuffer input;

    if (!encoder || !encoder->ctx || encoder->pending_packet || !raw_frame || raw_size < encoder->frame_size ||
        !callback) {
        errno = EINVAL;
        return -1;
    }

    if (can_encode_directly(encoder, raw_frame, raw_buffer)) {
        input = raw_buffer;
        encoder->direct_frames++;
    } else {
        copy_input(encoder, raw_frame);
        input = encoder->frame_buffer;
    }
    if (submit_frame(encoder, input, eos, pts_ms) != 0) {
        return -1;
    }
    return receive_packets(encoder, callback, opaque);
}
