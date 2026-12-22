#include "min_demo/mjpeg_decoder.h"

#include <errno.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>

#include <jpeglib.h>
#include <jerror.h>

#define MAX_ROWS 16U /* libjpeg 每次最多输出 16 行 */

typedef struct DecodeError {
    struct jpeg_error_mgr base;
    jmp_buf jump;
    int damaged;
} DecodeError;

/* libjpeg 默认在出错时调用 exit() 结束整个程序，这里改成跳回调用处并返回失败 */
static void on_error(j_common_ptr info)
{
    longjmp(((DecodeError *)info->err)->jump, 1);
}

/* 数据不完整时 libjpeg 只给警告，并用灰色填满剩下的画面，这种帧不能要 */
static void on_message(j_common_ptr info, int level)
{
    /* 有的摄像头会在标记前多写几个字节，画面本身没有问题 */
    if (level < 0 && info->err->msg_code != JWRN_EXTRANEOUS_DATA) {
        ((DecodeError *)info->err)->damaged = 1;
    }
}

static uint8_t to_video_luma(uint8_t value)
{
    return (uint8_t)(16U + (value * 219U + 127U) / 255U);
}

/* a、b 是上下两行的色度 */
static uint8_t to_video_chroma(uint8_t a, uint8_t b)
{
    return (uint8_t)(16U + ((uint32_t)(a + b) * 224U + 255U) / 510U);
}

/*
 * 一行色度对应几行亮度：4:2:0 为 2，4:2:2 为 1，其他格式返回 0。
 * 要看比例而不是固定的系数，例如 4:2:2 既可以写成 2x1 和 1x1，也可以写成 2x2 和 1x2。
 */
static uint32_t vertical_ratio(const struct jpeg_decompress_struct *info)
{
    const jpeg_component_info *c = info->comp_info;

    if (info->num_components != 3 || info->jpeg_color_space != JCS_YCbCr || c[0].h_samp_factor != 2 ||
        c[1].h_samp_factor != 1 || c[2].h_samp_factor != 1 || c[0].v_samp_factor > 2 ||
        c[1].v_samp_factor > c[0].v_samp_factor || c[2].v_samp_factor != c[1].v_samp_factor) {
        return 0U;
    }
    return (uint32_t)(c[0].v_samp_factor / c[1].v_samp_factor);
}

int mjpeg_decode_nv12(const uint8_t *data, size_t size, uint32_t width, uint32_t height, uint8_t *dst)
{
    struct jpeg_decompress_struct info = {0};
    DecodeError error = {0};
    JSAMPROW rows[3][MAX_ROWS];
    JSAMPARRAY planes[3] = {rows[0], rows[1], rows[2]};
    uint8_t *volatile buffer = NULL; /* volatile：longjmp 之后还要用它的值 */
    volatile int reason = EIO;

    if (!data || size == 0U || !dst || width == 0U || height == 0U || width % 2U != 0U || height % 2U != 0U) {
        errno = EINVAL;
        return -1;
    }

    info.err = jpeg_std_error(&error.base);
    error.base.error_exit = on_error;
    error.base.emit_message = on_message;
    if (setjmp(error.jump) != 0) {
        goto fail;
    }
    jpeg_create_decompress(&info);
    jpeg_mem_src(&info, data, (unsigned long)size);
    jpeg_read_header(&info, TRUE);
    if (info.image_width != width || info.image_height != height) {
        goto fail;
    }

    {
        const uint32_t ratio = vertical_ratio(&info);
        const uint32_t luma_rows = (uint32_t)info.comp_info[0].v_samp_factor * DCTSIZE;
        const size_t stride = ((size_t)width + 15U) / 16U * 16U; /* libjpeg 按 16 像素对齐输出 */
        uint8_t *uv = dst + (size_t)width * height;
        uint32_t top;
        uint32_t i;
        uint32_t x;

        if (ratio == 0U) {
            reason = ENOTSUP;
            goto fail;
        }
        buffer = malloc(stride * MAX_ROWS * 2U); /* 16 行亮度，加上宽度减半的 16 行 U 和 16 行 V */
        if (!buffer) {
            reason = ENOMEM;
            goto fail;
        }
        for (i = 0U; i < MAX_ROWS; ++i) {
            rows[0][i] = buffer + i * stride;
            rows[1][i] = buffer + (MAX_ROWS + i) * stride;
            rows[2][i] = rows[1][i] + stride / 2U;
        }

        info.raw_data_out = TRUE;
#if JPEG_LIB_VERSION >= 70
        info.do_fancy_upsampling = FALSE;
#endif
        jpeg_start_decompress(&info);
        for (top = 0U; top < height; top += luma_rows) {
            jpeg_read_raw_data(&info, planes, luma_rows);
            for (i = 0U; i < luma_rows && top + i < height; ++i) {
                uint8_t *const y = dst + (size_t)(top + i) * width;
                for (x = 0U; x < width; ++x) {
                    y[x] = to_video_luma(rows[0][i][x]);
                }
            }
            /* NV12 每两行亮度共用一行色度；4:2:2 每行都有，取上下两行的平均 */
            for (i = 0U; i < luma_rows && top + i < height; i += 2U) {
                const uint32_t a = i / ratio;
                const uint32_t b = ratio == 1U ? a + 1U : a;
                for (x = 0U; x < width / 2U; ++x) {
                    uv[x * 2U] = to_video_chroma(rows[1][a][x], rows[1][b][x]);
                    uv[x * 2U + 1U] = to_video_chroma(rows[2][a][x], rows[2][b][x]);
                }
                uv += width;
            }
        }
        jpeg_finish_decompress(&info);
    }
    if (error.damaged) {
        goto fail;
    }

    jpeg_destroy_decompress(&info);
    free(buffer);
    return 0;

fail:
    jpeg_destroy_decompress(&info);
    free(buffer);
    errno = reason;
    return -1;
}
