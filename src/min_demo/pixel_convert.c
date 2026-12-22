#include "min_demo/pixel_convert.h"

#include <errno.h>
#include <stddef.h>
#include <string.h>

static int is_valid_size(uint32_t width, uint32_t height)
{
    return width > 0U && height > 0U && width % 2U == 0U && height % 2U == 0U;
}

int yuyv_to_nv12(const uint8_t *src, uint32_t src_stride, uint32_t width, uint32_t height, uint8_t *dst)
{
    uint8_t *uv;
    uint32_t row;
    uint32_t x;

    if (!src || !dst || !is_valid_size(width, height) || src_stride / 2U < width) {
        errno = EINVAL;
        return -1;
    }

    uv = dst + (size_t)width * height;
    /* YUYV 每 4 字节是 Y0 U Y1 V，两个像素共用一组色度；NV12 再让上下两行共用 */
    for (row = 0U; row < height; row += 2U) {
        const uint8_t *top = src + (size_t)row * src_stride;
        const uint8_t *bottom = top + src_stride;
        uint8_t *y_top = dst + (size_t)row * width;
        uint8_t *y_bottom = y_top + width;

        for (x = 0U; x < width; x += 2U) {
            const uint8_t *a = top + (size_t)x * 2U;
            const uint8_t *b = bottom + (size_t)x * 2U;
            y_top[x] = a[0];
            y_top[x + 1U] = a[2];
            y_bottom[x] = b[0];
            y_bottom[x + 1U] = b[2];
            uv[x] = (uint8_t)((a[1] + b[1]) / 2);
            uv[x + 1U] = (uint8_t)((a[3] + b[3]) / 2);
        }
        uv += width;
    }
    return 0;
}

int nv12_pack(uint8_t *data, uint32_t width, uint32_t height, uint32_t stride_y, uint32_t stride_uv)
{
    const uint8_t *src_uv;
    uint8_t *dst = data;
    uint32_t row;

    if (!data || !is_valid_size(width, height) || stride_y < width || stride_uv < width) {
        errno = EINVAL;
        return -1;
    }
    if (stride_y == width && stride_uv == width) {
        return 0;
    }

    src_uv = data + (size_t)stride_y * height;
    /* 目标位置总是不超过来源位置，从前往后移动不会覆盖还没处理的行 */
    for (row = 0U; row < height; ++row, dst += width) {
        memmove(dst, data + (size_t)row * stride_y, width);
    }
    for (row = 0U; row < height / 2U; ++row, dst += width) {
        memmove(dst, src_uv + (size_t)row * stride_uv, width);
    }
    return 0;
}
