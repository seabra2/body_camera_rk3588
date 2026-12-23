#include "fake_mpp.h"

#include <stdlib.h>
#include <string.h>

#include <rockchip/mpp_buffer.h>
#include <rockchip/mpp_frame.h>
#include <rockchip/mpp_meta.h>
#include <rockchip/mpp_packet.h>
#include <rockchip/rk_mpi.h>
#include <rockchip/rk_venc_cfg.h>
#include <rockchip/rk_venc_cmd.h>

FakeMpp fake_mpp;

typedef struct Group {
    int cachable;
} Group;

typedef struct Buffer {
    size_t size;
    uint8_t *data;
    int refs;
    int cachable;
    int writing; /* 已经 sync_begin，还没有 sync_end */
} Buffer;

typedef struct Packet {
    Buffer *buffer;
    size_t length;
    int partition, eoi, eos;
} Packet;

typedef struct Frame {
    Buffer *buffer;
    Packet *output;
    RK_U32 eos;
} Frame;

static Packet *waiting; /* 已提交、等待取回的输出包 */
static int parts_sent;

static MPP_RET result(const char *step)
{
    return fake_mpp.fail && strcmp(fake_mpp.fail, step) == 0 ? MPP_NOK : MPP_OK;
}

/* ---------- 编码器 ---------- */

static MPP_RET fake_control(MppCtx ctx, MpiCmd cmd, MppParam param)
{
    (void)ctx;
    switch (cmd) {
    case MPP_SET_INPUT_TIMEOUT:
        fake_mpp.input_timeout = *(int *)param;
        return MPP_OK;
    case MPP_SET_OUTPUT_TIMEOUT:
        fake_mpp.output_timeout = *(int *)param;
        return MPP_OK;
    case MPP_ENC_GET_CFG:
        return result("get_cfg");
    case MPP_ENC_SET_CFG:
        return result("set_cfg");
    case MPP_ENC_SET_HEADER_MODE:
        fake_mpp.header_mode = *(int *)param;
        return result("header_mode");
    case MPP_ENC_SET_SEI_CFG:
        return MPP_OK;
    case MPP_ENC_GET_HDR_SYNC:
        memcpy(((Packet *)param)->buffer->data, "HEAD", 4);
        ((Packet *)param)->length = 4;
        return result("get_header");
    default:
        return MPP_NOK;
    }
}

static MPP_RET fake_put_frame(MppCtx ctx, MppFrame handle)
{
    Frame *frame = handle;

    (void)ctx;
    if (result("put_frame") != MPP_OK) {
        return MPP_NOK;
    }
    fake_mpp.submitted++;
    fake_mpp.last_eos = (int)frame->eos;
    fake_mpp.input = frame->buffer->data;
    fake_mpp.unsynced_submits += frame->buffer->writing;
    waiting = frame->output;
    waiting->eos = (int)frame->eos;
    parts_sent = 0;
    return MPP_OK;
}

static MPP_RET fake_get_packet(MppCtx ctx, MppPacket *handle)
{
    Packet *packet = waiting;

    (void)ctx;
    *handle = NULL;
    if (result("get_packet") != MPP_OK) {
        return MPP_NOK;
    }
    if (fake_mpp.hang || !packet) {
        return MPP_OK;
    }
    if (parts_sent > 0) { /* 后续分段是新的包 */
        packet = calloc(1, sizeof(*packet));
        packet->buffer = waiting->buffer;
        fake_mpp.packets++;
    }
    packet->partition = fake_mpp.partitions > 0;
    packet->buffer->data[0] = (uint8_t)('0' + parts_sent);
    packet->length = 1;
    parts_sent++;
    packet->eoi = parts_sent == fake_mpp.partitions;
    if (parts_sent == 1 && fake_mpp.partitions > 1) {
        /* 第一个包会被调用方释放，留一份给后续分段使用 */
        static Packet shadow;
        shadow = *packet;
        packet->eos = 0;
        waiting = &shadow;
    }
    *handle = packet;
    return MPP_OK;
}

static MppApi fake_api = {.control = fake_control, .encode_put_frame = fake_put_frame, .encode_get_packet = fake_get_packet};

MPP_RET mpp_check_support_format(MppCtxType type, MppCodingType coding)
{
    (void)type;
    fake_mpp.coding = (int)coding;
    return result("support");
}

MPP_RET mpp_create(MppCtx *ctx, MppApi **mpi)
{
    if (result("create") != MPP_OK) {
        return MPP_NOK;
    }
    fake_mpp.contexts++;
    *ctx = malloc(1);
    *mpi = &fake_api;
    return MPP_OK;
}

MPP_RET mpp_init(MppCtx ctx, MppCtxType type, MppCodingType coding)
{
    (void)ctx;
    (void)type;
    (void)coding;
    return result("init");
}

MPP_RET mpp_destroy(MppCtx ctx)
{
    fake_mpp.contexts--;
    waiting = NULL;
    free(ctx);
    return MPP_OK;
}

/* ---------- 编码参数 ---------- */

MPP_RET mpp_enc_cfg_init(MppEncCfg *cfg)
{
    if (result("cfg_init") != MPP_OK) {
        return MPP_NOK;
    }
    fake_mpp.configs++;
    *cfg = malloc(1);
    return MPP_OK;
}

MPP_RET mpp_enc_cfg_deinit(MppEncCfg cfg)
{
    fake_mpp.configs--;
    free(cfg);
    return MPP_OK;
}

MPP_RET mpp_enc_cfg_set_s32(MppEncCfg cfg, const char *name, RK_S32 value)
{
    const struct {
        const char *name;
        int *target;
    } watched[] = {
        {"rc:bps_target", &fake_mpp.bitrate}, {"rc:bps_max", &fake_mpp.bitrate_max},
        {"rc:bps_min", &fake_mpp.bitrate_min}, {"rc:gop", &fake_mpp.gop},
        {"rc:fps_out_num", &fake_mpp.fps}, {"h264:level", &fake_mpp.level},
        {"prep:range", &fake_mpp.range},
    };
    size_t i;

    (void)cfg;
    for (i = 0; i < sizeof(watched) / sizeof(watched[0]); ++i) {
        if (strcmp(name, watched[i].name) == 0) {
            *watched[i].target = value;
        }
    }
    fake_mpp.h264_options += strncmp(name, "h264:", 5) == 0;
    return result(name);
}

/* ---------- 缓冲 ---------- */

MPP_RET mpp_buffer_group_get(MppBufferGroup *group, MppBufferType type, MppBufferMode mode, const char *tag, const char *caller)
{
    static int attempts;

    Group *created;

    (void)mode;
    (void)tag;
    (void)caller;
    if (result("group") != MPP_OK || attempts++ < fake_mpp.first_usable_allocator) {
        return MPP_NOK;
    }
    attempts = 0;
    fake_mpp.groups++;
    created = calloc(1, sizeof(*created));
    created->cachable = ((unsigned)type & MPP_BUFFER_FLAGS_CACHABLE) != 0U;
    *group = created;
    return MPP_OK;
}

MPP_RET mpp_buffer_group_put(MppBufferGroup group)
{
    fake_mpp.groups--;
    free(group);
    return MPP_OK;
}

MPP_RET mpp_buffer_get_with_tag(MppBufferGroup group, MppBuffer *handle, size_t size, const char *tag, const char *caller)
{
    const int cachable = ((Group *)group)->cachable;
    Buffer *buffer;

    (void)tag;
    (void)caller;
    if (result(cachable ? "memory_buffer" : fake_mpp.buffers == 0 ? "frame_buffer" : "packet_buffer") != MPP_OK) {
        return MPP_NOK;
    }
    buffer = calloc(1, sizeof(*buffer));
    buffer->size = size;
    buffer->refs = 1;
    buffer->cachable = cachable;
    fake_mpp.frame_memory_buffers += cachable;
    buffer->data = malloc(size);
    memset(buffer->data, 0xEE, size);
    fake_mpp.buffers++;
    fake_mpp.buffer_size = size;
    *handle = buffer;
    return MPP_OK;
}

MPP_RET mpp_buffer_put_with_caller(MppBuffer handle, const char *caller)
{
    Buffer *buffer = handle;

    (void)caller;
    if (--buffer->refs > 0) {
        return MPP_OK;
    }
    fake_mpp.buffers--;
    fake_mpp.frame_memory_buffers -= buffer->cachable;
    /* 共用画面随时可以释放，编码器自己的缓冲要等编码器销毁之后 */
    fake_mpp.buffers_released_before_context += fake_mpp.contexts > 0 && !buffer->cachable;
    free(buffer->data);
    free(buffer);
    return MPP_OK;
}

void *mpp_buffer_get_ptr_with_caller(MppBuffer buffer, const char *caller)
{
    (void)caller;
    return ((Buffer *)buffer)->data;
}

size_t mpp_buffer_get_size_with_caller(MppBuffer buffer, const char *caller)
{
    (void)caller;
    return ((Buffer *)buffer)->size;
}

MPP_RET mpp_buffer_sync_begin_f(MppBuffer buffer, RK_S32 ro, const char *caller)
{
    (void)ro;
    (void)caller;
    ((Buffer *)buffer)->writing = 1;
    return result("sync_begin");
}

MPP_RET mpp_buffer_sync_end_f(MppBuffer buffer, RK_S32 ro, const char *caller)
{
    (void)ro;
    (void)caller;
    if (!((Buffer *)buffer)->writing || result("sync_end") != MPP_OK) {
        return MPP_NOK;
    }
    ((Buffer *)buffer)->writing = 0;
    return MPP_OK;
}

/* ---------- 包 ---------- */

MPP_RET mpp_packet_init_with_buffer(MppPacket *handle, MppBuffer buffer)
{
    Packet *packet;

    if (result("packet") != MPP_OK) {
        return MPP_NOK;
    }
    packet = calloc(1, sizeof(*packet));
    packet->buffer = buffer;
    packet->length = 12345; /* 调用方必须清零 */
    fake_mpp.packets++;
    *handle = packet;
    return MPP_OK;
}

MPP_RET mpp_packet_deinit(MppPacket *packet)
{
    fake_mpp.packets--;
    free(*packet);
    *packet = NULL;
    return MPP_OK;
}

void *mpp_packet_get_pos(const MppPacket packet) { return ((Packet *)packet)->buffer->data; }
size_t mpp_packet_get_length(const MppPacket packet) { return ((Packet *)packet)->length; }
void mpp_packet_set_length(MppPacket packet, size_t size) { ((Packet *)packet)->length = size; }
RK_U32 mpp_packet_get_eos(MppPacket packet) { return (RK_U32)((Packet *)packet)->eos; }
RK_U32 mpp_packet_is_partition(const MppPacket packet) { return (RK_U32)((Packet *)packet)->partition; }
RK_U32 mpp_packet_is_eoi(const MppPacket packet) { return (RK_U32)((Packet *)packet)->eoi; }

/* ---------- 帧 ---------- */

MPP_RET mpp_frame_init(MppFrame *frame)
{
    if (result("frame") != MPP_OK) {
        return MPP_NOK;
    }
    fake_mpp.frames++;
    *frame = calloc(1, sizeof(Frame));
    return MPP_OK;
}

MPP_RET mpp_frame_deinit(MppFrame *frame)
{
    if (((Frame *)*frame)->buffer) {
        mpp_buffer_put_with_caller(((Frame *)*frame)->buffer, __func__);
    }
    fake_mpp.frames--;
    free(*frame);
    *frame = NULL;
    return MPP_OK;
}

void mpp_frame_set_width(MppFrame frame, RK_U32 value) { (void)frame; (void)value; }
void mpp_frame_set_height(MppFrame frame, RK_U32 value) { (void)frame; (void)value; }
void mpp_frame_set_hor_stride(MppFrame frame, RK_U32 value) { (void)frame; fake_mpp.hor_stride = value; }
void mpp_frame_set_ver_stride(MppFrame frame, RK_U32 value) { (void)frame; fake_mpp.ver_stride = value; }
void mpp_frame_set_fmt(MppFrame frame, MppFrameFormat fmt) { (void)frame; (void)fmt; }
void mpp_frame_set_pts(MppFrame frame, RK_S64 pts) { (void)frame; fake_mpp.last_pts = pts; }
void mpp_frame_set_eos(MppFrame frame, RK_U32 eos) { ((Frame *)frame)->eos = eos; }
/* 和真实的库一样，帧会增加缓冲的引用 */
void mpp_frame_set_buffer(MppFrame frame, MppBuffer buffer)
{
    ((Buffer *)buffer)->refs++;
    ((Frame *)frame)->buffer = buffer;
}
void mpp_frame_set_buf_size(MppFrame frame, size_t size) { (void)frame; (void)size; }
MppMeta mpp_frame_get_meta(MppFrame frame) { return frame; }

MPP_RET mpp_meta_set_packet(MppMeta meta, MppMetaKey key, MppPacket packet)
{
    if (key != KEY_OUTPUT_PACKET || ((Packet *)packet)->length != 0U) {
        return MPP_NOK;
    }
    ((Frame *)meta)->output = packet;
    return result("meta");
}
