#include "min_demo/preview_image.h"

#include <errno.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <jpeglib.h>

#define MCU_SIZE 16U /* 4:2:0 时 libjpeg 每次处理 16 行亮度和 8 行色度 */

static uint32_t align_up(uint32_t value)
{
    return (value + MCU_SIZE - 1U) & ~(MCU_SIZE - 1U);
}

static uint8_t clamp_to_byte(double value)
{
    if (value <= 0.0) {
        return 0U;
    }
    return value >= 255.0 ? 255U : (uint8_t)(value + 0.5);
}

int preview_image_open(PreviewImage *image, uint32_t src_width, uint32_t src_height, uint32_t width, uint32_t height)
{
    size_t luma_size;
    uint32_t i;

    memset(image, 0, sizeof(*image));
    if (src_width == 0U || src_height == 0U || width == 0U || height == 0U ||
        ((src_width | src_height | width | height) & 1U) != 0U || width > 8192U || height > 8192U) {
        errno = EINVAL;
        return -1;
    }

    image->src_width = src_width;
    image->src_height = src_height;
    image->width = width;
    image->height = height;
    image->stride = align_up(width);
    image->padded_height = align_up(height);

    luma_size = (size_t)image->stride * image->padded_height;
    image->jpeg_capacity = luma_size * 3U + 4096U; /* 足够容纳质量 100 的最坏情况 */
    image->y = malloc(luma_size * 3U / 2U);
    image->columns = malloc((size_t)width * 3U / 2U * sizeof(*image->columns));
    image->jpeg = malloc(image->jpeg_capacity);
    if (!image->y || !image->columns || !image->jpeg) {
        preview_image_close(image);
        errno = ENOMEM;
        return -1;
    }
    image->u = image->y + luma_size;
    image->v = image->u + luma_size / 4U;

    for (i = 0U; i < width; ++i) {
        image->columns[i] = (uint32_t)((uint64_t)i * src_width / width);
    }
    for (i = 0U; i < width / 2U; ++i) {
        image->columns[width + i] = (uint32_t)((uint64_t)i * src_width / width) * 2U;
    }
    for (i = 0U; i < 256U; ++i) {
        image->luma_table[i] = clamp_to_byte(((double)i - 16.0) * 255.0 / 219.0);
        image->chroma_table[i] = clamp_to_byte(((double)i - 128.0) * 255.0 / 224.0 + 128.0);
    }
    return 0;
}

void preview_image_close(PreviewImage *image)
{
    free(image->y);
    free(image->columns);
    free(image->jpeg);
    memset(image, 0, sizeof(*image));
}

int preview_image_load_nv12(PreviewImage *image, const uint8_t *data, size_t size, uint32_t stride_y, uint32_t stride_uv)
{
    const uint32_t chroma_width = image->width / 2U;
    const uint32_t chroma_height = image->height / 2U;
    const uint32_t chroma_stride = image->stride / 2U;
    const uint32_t *chroma_columns = image->columns + image->width;
    const uint8_t *src_uv = data + (size_t)stride_y * image->src_height;
    uint32_t row;
    uint32_t x;

    if (!image->y || !data || stride_y < image->src_width || stride_uv < image->src_width ||
        size < (size_t)stride_y * image->src_height + (size_t)stride_uv * (image->src_height / 2U)) {
        errno = EINVAL;
        return -1;
    }

    for (row = 0U; row < image->height; ++row) {
        const uint8_t *src = data + (size_t)((uint64_t)row * image->src_height / image->height) * stride_y;
        uint8_t *dst = image->y + (size_t)row * image->stride;
        for (x = 0U; x < image->width; ++x) {
            dst[x] = image->luma_table[src[image->columns[x]]];
        }
        /* 右侧和底部的补齐部分重复边缘像素，避免边缘出现杂色 */
        memset(dst + image->width, dst[image->width - 1U], image->stride - image->width);
    }
    for (; row < image->padded_height; ++row) {
        memcpy(image->y + (size_t)row * image->stride, image->y + (size_t)(image->height - 1U) * image->stride, image->stride);
    }

    for (row = 0U; row < chroma_height; ++row) {
        const uint8_t *src = src_uv + (size_t)((uint64_t)row * image->src_height / image->height) * stride_uv;
        uint8_t *dst_u = image->u + (size_t)row * chroma_stride;
        uint8_t *dst_v = image->v + (size_t)row * chroma_stride;
        for (x = 0U; x < chroma_width; ++x) {
            dst_u[x] = image->chroma_table[src[chroma_columns[x]]];
            dst_v[x] = image->chroma_table[src[chroma_columns[x] + 1U]];
        }
        memset(dst_u + chroma_width, dst_u[chroma_width - 1U], chroma_stride - chroma_width);
        memset(dst_v + chroma_width, dst_v[chroma_width - 1U], chroma_stride - chroma_width);
    }
    for (; row < image->padded_height / 2U; ++row) {
        memcpy(image->u + (size_t)row * chroma_stride, image->u + (size_t)(chroma_height - 1U) * chroma_stride, chroma_stride);
        memcpy(image->v + (size_t)row * chroma_stride, image->v + (size_t)(chroma_height - 1U) * chroma_stride, chroma_stride);
    }
    return 0;
}

/* libjpeg 默认在出错时调用 exit() 结束整个程序，这里改成跳回调用处并返回失败 */
typedef struct JpegErrorHandler {
    struct jpeg_error_mgr base;
    jmp_buf jump;
} JpegErrorHandler;

static void on_jpeg_error(j_common_ptr info)
{
    JpegErrorHandler *handler = (JpegErrorHandler *)info->err;
    info->err->output_message(info);
    longjmp(handler->jump, 1);
}

/* 输出到固定大小的缓冲 */
static void init_destination(j_compress_ptr info)
{
    (void)info;
}

static boolean on_buffer_full(j_compress_ptr info)
{
    on_jpeg_error((j_common_ptr)info);
    return FALSE;
}

static void term_destination(j_compress_ptr info)
{
    (void)info;
}

int preview_image_compress(PreviewImage *image, int quality, const uint8_t **data, size_t *size)
{
    const uint32_t chroma_stride = image->stride / 2U;
    struct jpeg_compress_struct info;
    struct jpeg_destination_mgr destination;
    JpegErrorHandler error;
    JSAMPROW y_rows[MCU_SIZE];
    JSAMPROW u_rows[MCU_SIZE / 2U];
    JSAMPROW v_rows[MCU_SIZE / 2U];
    JSAMPARRAY planes[3] = {y_rows, u_rows, v_rows};

    if (!image->y) {
        errno = EINVAL;
        return -1;
    }

    memset(&info, 0, sizeof(info));
    info.err = jpeg_std_error(&error.base);
    error.base.error_exit = on_jpeg_error;
    if (setjmp(error.jump) != 0) {
        jpeg_destroy_compress(&info);
        errno = EIO;
        return -1;
    }

    jpeg_create_compress(&info);
    memset(&destination, 0, sizeof(destination));
    destination.next_output_byte = image->jpeg;
    destination.free_in_buffer = image->jpeg_capacity;
    destination.init_destination = init_destination;
    destination.empty_output_buffer = on_buffer_full;
    destination.term_destination = term_destination;
    info.dest = &destination;

    info.image_width = image->width;
    info.image_height = image->height;
    info.input_components = 3;
    info.in_color_space = JCS_YCbCr;
    jpeg_set_defaults(&info); /* 默认就是 4:2:0 */
    jpeg_set_quality(&info, quality, TRUE);
    info.raw_data_in = TRUE;
#if JPEG_LIB_VERSION >= 70
    info.do_fancy_downsampling = FALSE;
#endif

    jpeg_start_compress(&info, TRUE);
    while (info.next_scanline < info.image_height) {
        const uint32_t top = info.next_scanline;
        uint32_t i;
        for (i = 0U; i < MCU_SIZE; ++i) {
            y_rows[i] = image->y + (size_t)(top + i) * image->stride;
        }
        for (i = 0U; i < MCU_SIZE / 2U; ++i) {
            u_rows[i] = image->u + (size_t)(top / 2U + i) * chroma_stride;
            v_rows[i] = image->v + (size_t)(top / 2U + i) * chroma_stride;
        }
        jpeg_write_raw_data(&info, planes, MCU_SIZE);
    }
    jpeg_finish_compress(&info);
    jpeg_destroy_compress(&info);

    *data = image->jpeg;
    *size = image->jpeg_capacity - destination.free_in_buffer;
    return 0;
}
