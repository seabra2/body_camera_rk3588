/*
 * 编码器封装的单元测试，链接 fake_mpp.c 代替真实的 MPP 库。
 * 覆盖行填充、分段输出、硬件超时和各步骤失败时的资源释放；画质、码率和性能只能在板子上验证。
 */

#include "fake_mpp.h"
#include "min_demo/mpp_encoder.h"

#include <errno.h>
#include <linux/videodev2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks;
static int failures;

#define CHECK(condition)                                                     \
    do {                                                                     \
        ++checks;                                                            \
        if (!(condition)) {                                                  \
            ++failures;                                                      \
            printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);      \
        }                                                                    \
    } while (0)

typedef struct Output {
    char data[32];
    int packets;
    int eos;
    int reject;
} Output;

static int on_packet(void *opaque, const void *data, size_t size, int eos)
{
    Output *output = opaque;

    if (output->reject || strlen(output->data) + size >= sizeof(output->data)) {
        return -1;
    }
    strncat(output->data, data, size);
    output->packets++;
    output->eos = eos;
    return 0;
}

static MppEncoderConfig make_config(uint32_t width, uint32_t height)
{
    const MppEncoderConfig config = {
        .codec = MPP_ENCODER_CODEC_H264, .width = width, .height = height,
        .fps = 30, .gop = 60, .bitrate = 8000000, .pixfmt = V4L2_PIX_FMT_NV12};
    return config;
}

static int all_released(void)
{
    return fake_mpp.contexts == 0 && fake_mpp.groups == 0 && fake_mpp.buffers == 0 && fake_mpp.packets == 0 &&
           fake_mpp.frames == 0 && fake_mpp.configs == 0 && fake_mpp.buffers_released_before_context == 0;
}

static void reset(void)
{
    memset(&fake_mpp, 0, sizeof(fake_mpp));
}

static void test_encode(uint32_t width, uint32_t height, uint32_t expected_stride)
{
    const MppEncoderConfig config = make_config(width, height);
    const size_t size = (size_t)width * height * 3U / 2U;
    uint8_t *raw = malloc(size);
    MppEncoder encoder;
    Output output = {0};
    size_t i;
    uint32_t row;
    int same = 1;
    int padding_clear = 1;

    reset();
    for (i = 0; i < size; ++i) {
        raw[i] = (uint8_t)((i * 7U) % 250U + 1U);
    }
    CHECK(mpp_encoder_open(&encoder, &config) == 0);
    CHECK(fake_mpp.input_timeout > 0 && fake_mpp.output_timeout > 0);
    CHECK(fake_mpp.bitrate == 8000000 && fake_mpp.bitrate_max == 8500000 && fake_mpp.bitrate_min == 7500000);
    CHECK(fake_mpp.gop == 60 && fake_mpp.fps == 30 && fake_mpp.header_mode == 1 && fake_mpp.h264_options > 0);
    CHECK(mpp_encoder_write_headers(&encoder, on_packet, &output) == 0 && strcmp(output.data, "HEAD") == 0);
    CHECK(mpp_encoder_encode_frame(&encoder, raw, size, 0, 40, on_packet, &output) == 0);
    CHECK(strcmp(output.data, "HEAD0") == 0 && !output.eos && fake_mpp.last_pts == 40);
    CHECK(fake_mpp.hor_stride == expected_stride && fake_mpp.ver_stride == height);

    for (row = 0; row < height * 3U / 2U; ++row) {
        const uint8_t *line = fake_mpp.input + (size_t)row * expected_stride;
        same = same && memcmp(line, raw + (size_t)row * width, width) == 0;
        for (i = width; i < expected_stride; ++i) {
            padding_clear = padding_clear && line[i] == 0;
        }
    }
    for (i = (size_t)expected_stride * height * 3U / 2U; i < fake_mpp.buffer_size; ++i) {
        padding_clear = padding_clear && fake_mpp.input[i] == 0;
    }
    CHECK(same && padding_clear);

    CHECK(mpp_encoder_encode_frame(&encoder, raw, size, 1, 80, on_packet, &output) == 0);
    CHECK(output.eos && fake_mpp.last_eos && fake_mpp.submitted == 2);
    CHECK(mpp_encoder_encode_frame(&encoder, raw, size - 1U, 0, 0, on_packet, &output) == -1 && errno == EINVAL);
    mpp_encoder_close(&encoder);
    mpp_encoder_close(&encoder);
    CHECK(all_released());
    CHECK(mpp_encoder_encode_frame(&encoder, raw, size, 0, 0, on_packet, &output) == -1 && errno == EINVAL);
    free(raw);
}

static void test_partitions(void)
{
    const MppEncoderConfig config = make_config(64, 64);
    static uint8_t raw[64 * 96];
    MppEncoder encoder;
    Output output = {0};

    reset();
    fake_mpp.partitions = 3;
    CHECK(mpp_encoder_open(&encoder, &config) == 0);
    CHECK(mpp_encoder_encode_frame(&encoder, raw, sizeof(raw), 0, 0, on_packet, &output) == 0);
    CHECK(output.packets == 3 && strcmp(output.data, "012") == 0);
    mpp_encoder_close(&encoder);
    CHECK(all_released());
}

static void test_encode_failures(void)
{
    static const char *const steps[] = {"frame", "packet", "meta", "put_frame", "get_packet", "hang", "callback"};
    const MppEncoderConfig config = make_config(64, 64);
    static uint8_t raw[64 * 96];
    size_t i;

    for (i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i) {
        MppEncoder encoder;
        Output output = {0};

        reset();
        CHECK(mpp_encoder_open(&encoder, &config) == 0);
        fake_mpp.fail = steps[i];
        fake_mpp.hang = strcmp(steps[i], "hang") == 0;
        output.reject = strcmp(steps[i], "callback") == 0;
        CHECK(mpp_encoder_encode_frame(&encoder, raw, sizeof(raw), 0, 0, on_packet, &output) == -1);
        CHECK(!fake_mpp.hang || errno == ETIMEDOUT);
        CHECK(output.packets == 0);
        mpp_encoder_close(&encoder);
        CHECK(all_released());
    }
}

static void test_open_failures(void)
{
    static const char *const steps[] = {"support", "create", "init", "cfg_init", "get_cfg", "rc:gop", "h264:level",
                                        "set_cfg", "header_mode", "group", "frame_buffer", "packet_buffer"};
    MppEncoderConfig config = make_config(64, 64);
    MppEncoder encoder;
    size_t i;

    for (i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i) {
        reset();
        fake_mpp.fail = steps[i];
        CHECK(mpp_encoder_open(&encoder, &config) == -1 && errno != 0);
        CHECK(all_released() && encoder.ctx == NULL);
    }

    reset();
    config.width = 63;
    CHECK(mpp_encoder_open(&encoder, &config) == -1 && errno == EINVAL);
    config = make_config(64, 64);
    config.pixfmt = V4L2_PIX_FMT_YUYV;
    CHECK(mpp_encoder_open(&encoder, &config) == -1 && errno == ENOTSUP);
    CHECK(all_released());
}

static void test_other_settings(void)
{
    const struct {
        uint32_t width, height, fps;
        int level;
    } levels[] = {{1920, 1080, 30, 40}, {1920, 1080, 60, 42}, {1280, 720, 30, 40}, {3840, 2160, 30, 51}};
    MppEncoder encoder;
    size_t i;

    for (i = 0; i < sizeof(levels) / sizeof(levels[0]); ++i) {
        MppEncoderConfig config = make_config(levels[i].width, levels[i].height);
        config.fps = levels[i].fps;
        reset();
        CHECK(mpp_encoder_open(&encoder, &config) == 0 && fake_mpp.level == levels[i].level);
        mpp_encoder_close(&encoder);
    }

    /* H.265 不设置 H.264 专有参数；第一种内存分配器不可用时换下一种 */
    {
        MppEncoderConfig config = make_config(64, 64);
        const int h264_coding = fake_mpp.coding;
        config.codec = MPP_ENCODER_CODEC_H265;
        config.fps = 0;
        config.gop = 0;
        reset();
        fake_mpp.first_usable_allocator = 2;
        CHECK(mpp_encoder_open(&encoder, &config) == 0);
        CHECK(fake_mpp.h264_options == 0 && fake_mpp.coding != h264_coding);
        CHECK(fake_mpp.fps == 30 && fake_mpp.gop == 30);
        mpp_encoder_close(&encoder);
        CHECK(all_released());
    }
}

int main(void)
{
    test_encode(1920, 1080, 1920); /* 宽度已对齐，整帧复制 */
    test_encode(1000, 562, 1008);  /* 需要行填充，逐行复制 */
    test_partitions();
    test_encode_failures();
    test_open_failures();
    test_other_settings();
    printf("test_mpp_encoder: checks=%d failures=%d\nresult=%s\n", checks, failures, failures ? "fail" : "pass");
    return failures ? 1 : 0;
}
