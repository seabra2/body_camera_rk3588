// 预处理的单元测试：格式转换、去行填充、裁剪缩放旋转、水印，
// 重点是 RGA 打不开或中途失败时改用 CPU，输出尺寸不变、画面正确。

#include "nodes/VideoPreprocessNode.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <linux/videodev2.h>
#include <vector>

extern "C" {
#include "fake_rga.h"
#include "min_demo/pixel_convert.h"
}

namespace {

using Bytes = std::vector<std::uint8_t>;
using nodes::PreprocessConfig;
using nodes::VideoPreprocessNode;

int g_checks = 0;
int g_failures = 0;

#define CHECK(condition)                                                     \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(condition)) {                                                  \
            ++g_failures;                                                    \
            std::printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition); \
        }                                                                    \
    } while (0)

// ---------- 测试图 ----------

// 四块不同颜色：左上 0、右上 1、左下 2、右下 3
std::uint8_t blockY(unsigned block) { return static_cast<std::uint8_t>(40U + block * 50U); }
std::uint8_t blockU(unsigned block) { return static_cast<std::uint8_t>(60U + block * 30U); }
std::uint8_t blockV(unsigned block) { return static_cast<std::uint8_t>(220U - block * 30U); }

unsigned blockAt(unsigned x, unsigned y, unsigned width, unsigned height)
{
    return (y >= height / 2U ? 2U : 0U) + (x >= width / 2U ? 1U : 0U);
}

// 行填充里是 0xAA，不应该出现在输出里
Bytes makeNv12(unsigned width, unsigned height, unsigned stride_y, unsigned stride_uv)
{
    Bytes data(static_cast<std::size_t>(stride_y) * height + static_cast<std::size_t>(stride_uv) * (height / 2U), 0xAA);
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            data[static_cast<std::size_t>(y) * stride_y + x] = blockY(blockAt(x, y, width, height));
        }
    }
    for (unsigned y = 0; y < height; y += 2U) {
        for (unsigned x = 0; x < width; x += 2U) {
            const std::size_t offset = static_cast<std::size_t>(stride_y) * height + static_cast<std::size_t>(y / 2U) * stride_uv + x;
            data[offset] = blockU(blockAt(x, y, width, height));
            data[offset + 1U] = blockV(blockAt(x, y, width, height));
        }
    }
    return data;
}

media::MediaFrame describe(Bytes &data, unsigned width, unsigned height, unsigned stride_y, unsigned stride_uv,
                           std::uint32_t format = V4L2_PIX_FMT_NV12)
{
    media::MediaFrame frame;
    frame.data = data.data();
    frame.size = data.size();
    frame.width = width;
    frame.height = height;
    frame.stride_y = stride_y;
    frame.stride_uv = stride_uv;
    frame.format = format;
    frame.pts_ms = 1234;
    frame.time_us = 5678;
    frame.seq = 56;
    return frame;
}

// 紧凑 NV12 输出中 (x, y) 处的颜色是不是第 block 块
bool isBlock(const media::MediaFrame &frame, unsigned x, unsigned y, unsigned block)
{
    const auto *data = static_cast<const std::uint8_t *>(frame.data);
    const std::uint8_t *uv = data + static_cast<std::size_t>(frame.width) * frame.height +
                             static_cast<std::size_t>(y / 2U) * frame.width + x / 2U * 2U;
    return data[static_cast<std::size_t>(y) * frame.width + x] == blockY(block) && uv[0] == blockU(block) && uv[1] == blockV(block);
}

// 四个角和靠近四个角的位置依次应该是哪一块
bool cornersAre(const media::MediaFrame &frame, unsigned a, unsigned b, unsigned c, unsigned d)
{
    const unsigned right = frame.width - 1U;
    const unsigned bottom = frame.height - 1U;
    const unsigned dx = frame.width / 4U;
    const unsigned dy = frame.height / 4U;
    return isBlock(frame, 0, 0, a) && isBlock(frame, right, 0, b) && isBlock(frame, 0, bottom, c) &&
           isBlock(frame, right, bottom, d) && isBlock(frame, dx, dy, a) && isBlock(frame, right - dx, dy, b) &&
           isBlock(frame, dx, bottom - dy, c) && isBlock(frame, right - dx, bottom - dy, d);
}

// ---------- 格式转换 ----------

void testYuyv()
{
    const unsigned width = 6;
    const unsigned height = 4;
    for (const unsigned stride : {12U, 20U}) {
        Bytes src(stride * height, 0xAA);
        for (unsigned y = 0; y < height; ++y) {
            for (unsigned i = 0; i < width * 2U; ++i) {
                src[y * stride + i] = static_cast<std::uint8_t>(y * 40U + i * 3U);
            }
        }
        Bytes dst(width * height * 3U / 2U + 1U, 0x55);
        CHECK(yuyv_to_nv12(src.data(), stride, width, height, dst.data()) == 0);
        bool same = dst.back() == 0x55;  // 没有写越界
        for (unsigned y = 0; y < height; ++y) {
            for (unsigned x = 0; x < width; ++x) {
                const unsigned chroma = x / 2U * 4U + (x % 2U ? 3U : 1U);
                const unsigned top = y / 2U * 2U * stride + chroma;
                same = same && dst[y * width + x] == src[y * stride + x * 2U];
                same = same && dst[(height + y / 2U) * width + x] == (src[top] + src[top + stride]) / 2;
            }
        }
        CHECK(same);
    }
    std::uint8_t byte = 0;
    CHECK(yuyv_to_nv12(&byte, 10, 6, 4, &byte) == -1 && errno == EINVAL);
    CHECK(yuyv_to_nv12(&byte, 12, 5, 4, &byte) == -1 && yuyv_to_nv12(&byte, 12, 6, 3, &byte) == -1);
}

void testPack()
{
    const Bytes tight = makeNv12(34, 18, 34, 34);
    const unsigned strides[][2] = {{34, 34}, {48, 48}, {64, 40}, {34, 60}};
    for (const auto &stride : strides) {
        Bytes data = makeNv12(34, 18, stride[0], stride[1]);
        CHECK(nv12_pack(data.data(), 34, 18, stride[0], stride[1]) == 0);
        CHECK(std::memcmp(data.data(), tight.data(), tight.size()) == 0);
    }
    Bytes data = tight;
    CHECK(nv12_pack(data.data(), 34, 18, 32, 34) == -1 && errno == EINVAL);
}

// ---------- 缩放的精度 ----------

void testScaleQuality()
{
    // 缩小一半：正好是相邻两个像素的平均
    Nv12Transform half{};
    half.input_width = 64;
    half.input_height = 4;
    half.output_width = 32;
    CHECK(nv12_transform_prepare(&half) == 0 && half.output_height == 4 && !nv12_transform_is_identity(&half));
    Bytes src(64U * 4U * 3U / 2U, 128);
    for (unsigned i = 0; i < 64U * 4U; ++i) {
        src[i] = static_cast<std::uint8_t>(i % 64U * 4U);
    }
    Bytes dst(32U * 4U * 3U / 2U + 1U, 0x55);
    nv12_transform_run_cpu(&half, src.data(), 64, 64, dst.data());
    bool exact = dst.back() == 0x55;
    for (unsigned x = 0; x < 32U; ++x) {
        exact = exact && dst[x] == x * 8U + 2U;
    }
    CHECK(exact && dst[32U * 4U] == 128);

    // 放大：渐变保持单调，和理想值相差不超过 1，两端不越界
    Nv12Transform up{};
    up.input_width = 64;
    up.input_height = 4;
    up.output_width = 150;
    up.output_height = 6;
    CHECK(nv12_transform_prepare(&up) == 0);
    dst.assign(150U * 6U * 3U / 2U, 0);
    nv12_transform_run_cpu(&up, src.data(), 64, 64, dst.data());
    bool smooth = dst[0] == 0 && dst[149] == 252;
    for (unsigned x = 1; x < 150U; ++x) {
        const double ideal = std::min(std::max((x + 0.5) * 64.0 / 150.0 - 0.5, 0.0), 63.0) * 4.0;
        smooth = smooth && dst[x] >= dst[x - 1U] && std::abs(dst[x] - ideal) <= 1.0;
    }
    CHECK(smooth);

    // 随机画面，裁剪后放大和缩小，和直接用浮点公式算出的结果基本一致
    Bytes noise(96U * 70U * 3U / 2U);
    std::srand(1);
    std::generate(noise.begin(), noise.end(), [] { return static_cast<std::uint8_t>(std::rand()); });
    const int sizes[][2] = {{40, 30}, {62, 140}, {200, 22}, {62, 44}};
    for (const auto &size : sizes) {
        Nv12Transform t{};
        t.input_width = 80;
        t.input_height = 70;
        t.output_width = size[0];
        t.output_height = size[1];
        t.crop_enable = 1;
        t.crop_x = 10;
        t.crop_y = 6;
        t.crop_width = 62;
        t.crop_height = 44;
        CHECK(nv12_transform_prepare(&t) == 0);
        dst.assign(static_cast<std::size_t>(size[0]) * size[1] * 3U / 2U, 0);
        nv12_transform_run_cpu(&t, noise.data(), 96, 96, dst.data());
        const auto expected = [&](const std::uint8_t *plane, int channels, int w, int h, int x, int y, int c) {
            const double px = std::min(std::max((x + 0.5) * w / (size[0] / channels) - 0.5, 0.0), w - 1.0);
            const double py = std::min(std::max((y + 0.5) * h / (size[1] / channels) - 0.5, 0.0), h - 1.0);
            const int ix = static_cast<int>(px);
            const int iy = static_cast<int>(py);
            const auto at = [&](int ax, int ay) {
                return static_cast<double>(plane[std::min(ay, h - 1) * 96 + std::min(ax, w - 1) * channels + c]);
            };
            return (at(ix, iy) * (ix + 1 - px) + at(ix + 1, iy) * (px - ix)) * (iy + 1 - py) +
                   (at(ix, iy + 1) * (ix + 1 - px) + at(ix + 1, iy + 1) * (px - ix)) * (py - iy);
        };
        double worst = 0.0;
        const std::uint8_t *out = dst.data();
        for (const int channels : {1, 2}) {
            const std::uint8_t *plane = channels == 1 ? &noise[6 * 96 + 10] : &noise[70 * 96 + 3 * 96 + 10];
            for (int y = 0; y < size[1] / channels; ++y) {
                for (int i = 0; i < size[0]; ++i) {
                    const double ideal = expected(plane, channels, 62 / channels, 44 / channels, i / channels, y, i % channels);
                    worst = std::max(worst, std::abs(*out++ - ideal));
                }
            }
        }
        CHECK(worst <= 2.5);
    }
}

// ---------- 参数检查 ----------

void testInvalidTransforms()
{
    const struct {
        Nv12Transform transform;
        const char *what;
    } cases[] = {
        {{0, 0, 641, 0, 0, 0, 0, 0, 0, 0}, "输出宽度为奇数"},
        {{0, 0, -2, 0, 0, 0, 0, 0, 0, 0}, "输出宽度为负数"},
        {{0, 0, 0, 100000, 0, 0, 0, 0, 0, 0}, "输出过大"},
        {{0, 0, 0, 0, 1, 0, 0, 0, 0, 0}, "裁剪尺寸为 0"},
        {{0, 0, 0, 0, 1, 1, 0, 64, 64, 0}, "裁剪起点为奇数"},
        {{0, 0, 0, 0, 1, -2, 0, 64, 64, 0}, "裁剪起点为负数"},
        {{0, 0, 0, 0, 1, 0, 420, 64, 64, 0}, "裁剪超出画面"},
        {{0, 0, 0, 0, 1, 2147483646, 0, 64, 64, 0}, "裁剪起点溢出"},
        {{0, 0, 0, 0, 0, 0, 0, 0, 0, 45}, "旋转角度"},
        {{0, 0, 0, 0, 1, 0, 0, 64, 64, 90}, "旋转加裁剪"},
        {{0, 0, 640, 480, 0, 0, 0, 0, 0, 90}, "旋转加缩放"},
    };
    Bytes data = makeNv12(640, 480, 640, 640);
    const media::MediaFrame input = describe(data, 640, 480, 640, 640);
    for (const auto &c : cases) {
        PreprocessConfig config;
        config.transform_enable = true;
        config.transform = c.transform;
        VideoPreprocessNode node;
        const bool rejected = !node.open(config, input) && errno == EINVAL;
        CHECK(rejected);
        if (!rejected) {
            std::printf("  没有拒绝：%s\n", c.what);
        }
        config.transform_enable = false;  // 没有启用时忽略这些参数
        CHECK(node.open(config, input) && node.format().width == 640);
    }

    VideoPreprocessNode node;
    media::MediaFrame output;
    CHECK(!node.process(input, output));
    CHECK(!node.open({}, describe(data, 639, 480, 640, 640)));
    CHECK(!node.open({}, describe(data, 640, 480, 640, 640, V4L2_PIX_FMT_RGB24)) && errno == ENOTSUP);
    CHECK(node.open({}, input));
    media::MediaFrame bad = input;
    bad.size -= 1U;
    CHECK(!node.process(bad, output) && errno == EINVAL);
    bad = input;
    bad.width = 320;
    CHECK(!node.process(bad, output));
    bad = input;
    bad.stride_uv = 320;
    CHECK(!node.process(bad, output));
}

// ---------- 节点 ----------

void testNoTransform()
{
    g_fake_rga = {};
    const Bytes tight = makeNv12(64, 32, 64, 64);
    for (const unsigned stride : {64U, 80U}) {
        Bytes data = makeNv12(64, 32, stride, stride);
        const media::MediaFrame input = describe(data, 64, 32, stride, stride);
        PreprocessConfig config;
        config.transform_enable = true;  // 启用但输出和输入一样，不需要 RGA
        VideoPreprocessNode node;
        media::MediaFrame output;
        CHECK(node.open(config, input) && std::strcmp(node.scaler(), "none") == 0);
        CHECK(node.process(input, output));
        CHECK(node.inPlace() && output.data == input.data);  // 原地处理，没有拷贝整帧
        std::uint8_t unused = 7;
        CHECK(stride != 64U || (node.process(input, output, &unused) && output.data == input.data && unused == 7));
        CHECK(output.size == tight.size() && std::memcmp(output.data, tight.data(), tight.size()) == 0);
        CHECK(output.stride_y == 64 && output.stride_uv == 64 && output.pts_ms == 1234 && output.time_us == 5678 && output.seq == 56);
    }
    CHECK(g_fake_rga.checks == 0);

    Bytes yuyv(64U * 32U * 2U, 100);
    media::MediaFrame output;
    VideoPreprocessNode node;
    const media::MediaFrame input = describe(yuyv, 64, 32, 128, 0, V4L2_PIX_FMT_YUYV);
    CHECK(node.open({}, input) && node.format().format == V4L2_PIX_FMT_NV12);
    CHECK(node.process(input, output) && output.format == V4L2_PIX_FMT_NV12 && output.size == 64U * 32U * 3U / 2U);
    CHECK(*std::max_element(static_cast<std::uint8_t *>(output.data), static_cast<std::uint8_t *>(output.data) + output.size) == 100);

    // 预处理不改变亮度范围，要原样传给编码器
    media::MediaFrame limited = input;
    limited.limited_range = true;
    CHECK(!output.limited_range && !node.format().limited_range);
    CHECK(node.open({}, limited) && node.format().limited_range);
    CHECK(node.process(limited, output) && output.limited_range);

    // 直接转换到调用方的内存，不写越界
    Bytes target(output.size + 1U, 0x55);
    CHECK(!node.inPlace() && node.process(input, output, target.data()) && output.data == target.data());
    CHECK(target[0] == 100 && target[output.size - 1U] == 100 && target.back() == 0x55);
}

// 同一组参数分别用 RGA 和 CPU 处理，结果的尺寸和内容都应该正确
void testTransforms()
{
    const struct {
        Nv12Transform transform;
        unsigned stride_y, stride_uv;
        unsigned width, height;
        unsigned corners[4];
        int src_stride;  // 交给 RGA 的行宽
    } cases[] = {
        {{0, 0, 1280, 720, 0, 0, 0, 0, 0, 0}, 1920, 1920, 1280, 720, {0, 1, 2, 3}, 1920},
        {{0, 0, 1280, 720, 0, 0, 0, 0, 0, 0}, 2048, 2048, 1280, 720, {0, 1, 2, 3}, 2048},  // 行填充直接交给 RGA
        {{0, 0, 1280, 720, 0, 0, 0, 0, 0, 0}, 1922, 1922, 1280, 720, {0, 1, 2, 3}, 1920},  // 行宽没对齐，先去掉填充
        {{0, 0, 1280, 720, 0, 0, 0, 0, 0, 0}, 2048, 1920, 1280, 720, {0, 1, 2, 3}, 1920},  // 两个平面行宽不同
        {{0, 0, 854, 480, 0, 0, 0, 0, 0, 0}, 1920, 1920, 854, 480, {0, 1, 2, 3}, 1920},    // 输出宽度没对齐
        {{0, 0, 640, 360, 1, 960, 0, 960, 540, 0}, 1920, 1920, 640, 360, {1, 1, 1, 1}, 1920},
        {{0, 0, 480, 270 * 2, 1, 480, 270, 960, 540, 0}, 2048, 2048, 480, 540, {0, 1, 2, 3}, 2048},
        {{0, 0, 0, 0, 0, 0, 0, 0, 0, 90}, 1920, 1920, 1080, 1920, {2, 0, 3, 1}, 1920},
        {{0, 0, 0, 0, 0, 0, 0, 0, 0, 180}, 2048, 2048, 1920, 1080, {3, 2, 1, 0}, 2048},
        {{0, 0, 0, 0, 0, 0, 0, 0, 0, 270}, 1920, 1920, 1080, 1920, {1, 3, 0, 2}, 1920},
    };
    for (const auto &c : cases) {
        for (const bool rga : {true, false}) {
            g_fake_rga = {};
            g_fake_rga.device_missing = !rga;
            Bytes data = makeNv12(1920, 1080, c.stride_y, c.stride_uv);
            const media::MediaFrame input = describe(data, 1920, 1080, c.stride_y, c.stride_uv);
            PreprocessConfig config;
            config.transform_enable = true;
            config.transform = c.transform;
            VideoPreprocessNode node;
            media::MediaFrame output;
            CHECK(node.open(config, input) && std::strcmp(node.scaler(), rga ? "rga" : "cpu") == 0);
            Bytes target(node.format().size + 1U, 0x55);
            CHECK(!node.inPlace() && node.process(input, output, target.data()));
            CHECK(output.data == target.data() && target.back() == 0x55);
            CHECK(output.width == c.width && output.height == c.height && output.stride_y == c.width &&
                  output.size == static_cast<std::size_t>(c.width) * c.height * 3U / 2U);
            CHECK(cornersAre(output, c.corners[0], c.corners[1], c.corners[2], c.corners[3]));
            const int runs = g_fake_rga.crops + g_fake_rga.resizes + g_fake_rga.rotates;
            CHECK(runs == (rga ? 1 : 0) && (!rga || g_fake_rga.last_src_stride == c.src_stride));
        }
    }
}

void testRgaFailures()
{
    g_fake_rga = {};
    PreprocessConfig config;
    config.transform_enable = true;
    config.transform.output_width = 640;
    config.transform.output_height = 360;
    Bytes data = makeNv12(1280, 720, 1280, 1280);
    const media::MediaFrame input = describe(data, 1280, 720, 1280, 1280);
    VideoPreprocessNode node;
    media::MediaFrame output;
    CHECK(node.open(config, input));
    const auto processOk = [&] { return node.process(input, output) && output.width == 640 && cornersAre(output, 0, 1, 2, 3); };

    // 偶尔失败：这一帧由 CPU 完成，之后继续用 RGA
    for (int i = 0; i < 4; ++i) {
        g_fake_rga.fail_next = 2;
        CHECK(processOk() && processOk() && processOk() && std::strcmp(node.scaler(), "rga") == 0);
    }
    CHECK(g_fake_rga.resizes == 4 && g_fake_rga.checks == 1);  // 参数只检查一次

    // 连续失败 3 次：不再尝试 RGA，录像继续
    g_fake_rga.fail_next = 100;
    for (int i = 0; i < 6; ++i) {
        CHECK(processOk());
    }
    CHECK(g_fake_rga.fail_next == 97 && std::strcmp(node.scaler(), "cpu") == 0);

    // RGA 不支持这组参数
    g_fake_rga = {};
    g_fake_rga.reject_check = 1;
    CHECK(node.open(config, input) && std::strcmp(node.scaler(), "rga") == 0);
    for (int i = 0; i < 5; ++i) {
        CHECK(processOk());
    }
    CHECK(g_fake_rga.checks == 3 && g_fake_rga.resizes == 0 && std::strcmp(node.scaler(), "cpu") == 0);
}

// ---------- 水印 ----------

void testOsd()
{
    const int width = 320;
    const int height = 120;
    const int stride = 330;
    OsdOverlayConfig config{};
    std::snprintf(config.device_id, sizeof(config.device_id), "CAM-1");
    config.show_timestamp = 1;
    config.show_device_id = 1;
    config.show_rec = 1;
    config.pos_x = 16;
    config.pos_y = 10;
    config.scale = 2;

    const auto draw = [&](std::time_t now) {
        Bytes plane(static_cast<std::size_t>(stride) * height, 100);
        osd_overlay_draw(&config, plane.data(), width, height, stride, now);
        return plane;
    };
    const auto changedRows = [&](const Bytes &plane, int from, int to) {
        return std::any_of(plane.begin() + from * stride, plane.begin() + to * stride, [](std::uint8_t v) { return v != 100; });
    };

    CHECK(!changedRows(draw(0), 0, height));  // 没有启用
    config.enable = 1;
    const Bytes plane = draw(0);
    CHECK(!changedRows(plane, 0, 10) && changedRows(plane, 10, 24) && changedRows(plane, 30, 44) && changedRows(plane, 50, 64));
    CHECK(plane[48U * stride + 14U] == 48 && plane[50U * stride + 16U] == 235);  // REC 的深色底和文字
    CHECK(draw(0) != draw(1) && draw(5) == draw(5));  // 时间每秒变化

    config.pos_x = 260;  // 文字超出右边时截断，不画到行填充里
    const Bytes clipped = draw(0);
    bool clean = changedRows(clipped, 10, 24);
    for (int y = 0; y < height; ++y) {
        clean = clean && std::all_of(clipped.begin() + y * stride + width, clipped.begin() + (y + 1) * stride,
                                     [](std::uint8_t v) { return v == 100; });
    }
    CHECK(clean);

    // 不合理的位置和大小不能越界或卡住
    for (const std::uint32_t pos : {0U, 310U, 4294967280U}) {
        for (const std::uint32_t scale : {0U, 16U, 4294967295U}) {
            config.pos_x = pos;
            config.pos_y = pos;
            config.scale = scale;
            draw(0);
        }
    }
    CHECK(true);

    // 缩放后的画面上也有水印，时间和输入帧信息不变
    g_fake_rga = {};
    PreprocessConfig preprocess;
    preprocess.transform_enable = true;
    preprocess.transform.output_width = 640;
    preprocess.transform.output_height = 360;
    preprocess.osd = config;
    preprocess.osd.pos_x = 16;
    preprocess.osd.pos_y = 16;
    preprocess.osd.scale = 2;
    Bytes data = makeNv12(1280, 720, 1280, 1280);
    const media::MediaFrame input = describe(data, 1280, 720, 1280, 1280);
    VideoPreprocessNode node;
    media::MediaFrame output;
    CHECK(node.open(preprocess, input) && node.process(input, output));
    CHECK(std::count(static_cast<std::uint8_t *>(output.data), static_cast<std::uint8_t *>(output.data) + 640 * 80, 235) > 100);
}

}  // namespace

int main()
{
    testYuyv();
    testPack();
    testScaleQuality();
    testInvalidTransforms();
    testNoTransform();
    testTransforms();
    testRgaFailures();
    testOsd();
    std::printf("test_preprocess: checks=%d failures=%d\nresult=%s\n", g_checks, g_failures, g_failures ? "fail" : "pass");
    return g_failures ? 1 : 0;
}
