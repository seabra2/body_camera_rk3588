#include "min_demo/nv12_transform.h"

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define MAX_SIZE 16384

static int invalid(const char *reason)
{
    fprintf(stderr, "nv12_transform: %s\n", reason);
    errno = EINVAL;
    return -1;
}

/* NV12 每 2x2 个像素共用一组色度，尺寸必须是偶数 */
static int is_valid_size(int32_t width, int32_t height)
{
    return width > 0 && height > 0 && width <= MAX_SIZE && height <= MAX_SIZE && width % 2 == 0 && height % 2 == 0;
}

int nv12_transform_prepare(Nv12Transform *transform)
{
    Nv12Transform *t = transform;
    int swap;

    if (!t || !is_valid_size(t->input_width, t->input_height)) {
        return invalid("input size must be even and positive");
    }
    if (t->rotate != 0 && t->rotate != 90 && t->rotate != 180 && t->rotate != 270) {
        return invalid("rotate must be 0, 90, 180 or 270");
    }

    swap = t->rotate == 90 || t->rotate == 270;
    if (t->output_width == 0) {
        t->output_width = swap ? t->input_height : t->input_width;
    }
    if (t->output_height == 0) {
        t->output_height = swap ? t->input_width : t->input_height;
    }
    if (!is_valid_size(t->output_width, t->output_height)) {
        return invalid("output size must be even and positive");
    }
    if (t->rotate != 0 && (t->crop_enable || t->output_width != (swap ? t->input_height : t->input_width) ||
                           t->output_height != (swap ? t->input_width : t->input_height))) {
        return invalid("rotate cannot be combined with crop or resize");
    }

    if (!t->crop_enable) {
        t->crop_x = 0;
        t->crop_y = 0;
        t->crop_width = t->input_width;
        t->crop_height = t->input_height;
    }
    if (!is_valid_size(t->crop_width, t->crop_height) || t->crop_x < 0 || t->crop_y < 0 || t->crop_x % 2 != 0 ||
        t->crop_y % 2 != 0 || t->crop_x > t->input_width - t->crop_width ||
        t->crop_y > t->input_height - t->crop_height) {
        return invalid("crop must be even and inside the input");
    }
    return 0;
}

int nv12_transform_is_identity(const Nv12Transform *transform)
{
    return transform->rotate == 0 && transform->crop_width == transform->input_width &&
           transform->crop_height == transform->input_height && transform->output_width == transform->input_width &&
           transform->output_height == transform->input_height;
}

/* ---------- 缩放 ---------- */

typedef struct Sample {
    uint32_t index;   /* 左边（上边）的像素 */
    uint32_t next;    /* 右边（下边）的像素；到边缘时和 index 相同，不会越界 */
    uint32_t weight;  /* next 的权重，0 到 255 */
} Sample;

/* 输出的第 i 个像素对应输入的什么位置。两边按像素中心对齐，否则画面会偏移。 */
static inline Sample sample_at(int32_t i, int32_t step, int32_t src_size)
{
    const int32_t last = (src_size - 1) * 65536;
    const int32_t position = i * step + step / 2 - 32768;
    const uint32_t clamped = (uint32_t)(position < 0 ? 0 : position > last ? last : position);
    Sample sample;

    sample.index = clamped >> 16;
    sample.weight = (clamped >> 8) & 255U;
    sample.next = sample.index + (sample.weight != 0U);
    return sample;
}

/* 先把一行水平缩放到输出宽度，结果放大 256 倍以保留精度。channels：Y 平面为 1，UV 交错平面为 2。 */
static inline void scale_row(const uint8_t *src, int32_t src_width, uint16_t *dst, int32_t dst_width, uint32_t channels)
{
    const int32_t step = (int32_t)((int64_t)src_width * 65536 / dst_width);
    uint32_t c;
    int32_t x;

    for (x = 0; x < dst_width; ++x) {
        const Sample h = sample_at(x, step, src_width);
        for (c = 0U; c < channels; ++c) {
            *dst++ = (uint16_t)(src[h.index * channels + c] * (256U - h.weight) + src[h.next * channels + c] * h.weight);
        }
    }
}

/* 宽度按像素（或 UV 对）计 */
static void scale_plane(const uint8_t *src, uint32_t stride, int32_t src_width, int32_t src_height, uint8_t *dst,
                        int32_t dst_width, int32_t dst_height, uint32_t channels)
{
    const int32_t step = (int32_t)((int64_t)src_height * 65536 / dst_height);
    const uint32_t row_size = (uint32_t)dst_width * channels;
    uint16_t buffers[2][MAX_SIZE];
    uint16_t *top = buffers[0];
    uint16_t *bottom = buffers[1];
    const uint16_t *lower;
    uint32_t top_row = UINT32_MAX;  /* 两个缓冲里目前是输入的哪一行 */
    uint32_t bottom_row = UINT32_MAX;
    int32_t row;
    uint32_t i;

    for (row = 0; row < dst_height; ++row) {
        const Sample v = sample_at(row, step, src_height);

        /* 放大时相邻输出行常用到同一输入行，已经算过的不再算 */
        if (v.index == bottom_row) {
            uint16_t *const swap = top;
            top = bottom;
            bottom = swap;
            bottom_row = top_row;
            top_row = v.index;
        }
        if (v.index != top_row) {
            /* 常数参数让编译器分别为两种平面生成代码 */
            channels == 1U ? scale_row(src + (size_t)v.index * stride, src_width, top, dst_width, 1U)
                           : scale_row(src + (size_t)v.index * stride, src_width, top, dst_width, 2U);
            top_row = v.index;
        }
        if (v.next != v.index && v.next != bottom_row) {
            channels == 1U ? scale_row(src + (size_t)v.next * stride, src_width, bottom, dst_width, 1U)
                           : scale_row(src + (size_t)v.next * stride, src_width, bottom, dst_width, 2U);
            bottom_row = v.next;
        }
        lower = v.next == v.index ? top : bottom;
        for (i = 0U; i < row_size; ++i) {
            dst[i] = (uint8_t)((top[i] * (256U - v.weight) + lower[i] * v.weight + 32768U) >> 16);
        }
        dst += row_size;
    }
}

/* ---------- 旋转 ---------- */

static void rotate_plane(const uint8_t *src, uint32_t stride, int32_t width, int32_t height, uint8_t *dst, int32_t degrees,
                         int32_t channels)
{
    const int32_t dst_width = degrees == 180 ? width : height;
    int32_t x;
    int32_t y;

    for (y = 0; y < height; ++y) {
        for (x = 0; x < width; ++x) {
            const int32_t dst_x = degrees == 90 ? height - 1 - y : degrees == 180 ? width - 1 - x : y;
            const int32_t dst_y = degrees == 90 ? x : degrees == 180 ? height - 1 - y : width - 1 - x;
            memcpy(dst + ((size_t)dst_y * (size_t)dst_width + (size_t)dst_x) * (size_t)channels,
                   src + (size_t)y * stride + (size_t)x * (size_t)channels, (size_t)channels);
        }
    }
}

void nv12_transform_run_cpu(const Nv12Transform *transform, const uint8_t *src, uint32_t stride_y, uint32_t stride_uv,
                            uint8_t *dst)
{
    const Nv12Transform *t = transform;
    const uint8_t *src_uv = src + (size_t)stride_y * (size_t)t->input_height;
    uint8_t *dst_uv = dst + (size_t)t->output_width * (size_t)t->output_height;

    if (t->rotate != 0) {
        rotate_plane(src, stride_y, t->input_width, t->input_height, dst, t->rotate, 1);
        rotate_plane(src_uv, stride_uv, t->input_width / 2, t->input_height / 2, dst_uv, t->rotate, 2);
        return;
    }
    scale_plane(src + (size_t)t->crop_y * stride_y + t->crop_x, stride_y, t->crop_width, t->crop_height, dst,
                t->output_width, t->output_height, 1);
    scale_plane(src_uv + (size_t)(t->crop_y / 2) * stride_uv + t->crop_x, stride_uv, t->crop_width / 2,
                t->crop_height / 2, dst_uv, t->output_width / 2, t->output_height / 2, 2);
}
