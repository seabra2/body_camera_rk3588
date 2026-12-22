#include "min_demo/rga_processor.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef HAVE_RGA

#include "min_demo/pixel_convert.h"

#include <unistd.h>

#include <rga/im2d.h>

static size_t nv12_size(uint32_t stride, int32_t height)
{
    return (size_t)stride * (size_t)height * 3U / 2U;
}

int rga_processor_open(RgaProcessor *processor, const Nv12Transform *transform)
{
    memset(processor, 0, sizeof(*processor));
    if (access("/dev/rga", R_OK | W_OK) != 0) {
        perror("rga_processor: /dev/rga");
        return -1;
    }

    processor->transform = *transform;
    processor->output_stride = ((uint32_t)transform->output_width + RGA_STRIDE_ALIGN - 1U) & ~(RGA_STRIDE_ALIGN - 1U);
    if (processor->output_stride != (uint32_t)transform->output_width) {
        processor->aligned_output = malloc(nv12_size(processor->output_stride, transform->output_height));
        if (!processor->aligned_output) {
            return -1;
        }
    }
    return 0;
}

void rga_processor_close(RgaProcessor *processor)
{
    free(processor->aligned_output);
    memset(processor, 0, sizeof(*processor));
}

static int check_status(const char *step, IM_STATUS status)
{
    if (status > IM_STATUS_FAILED) {
        return 0;
    }
    fprintf(stderr, "rga_processor: %s failed: %s\n", step, imStrError(status));
    errno = EIO;
    return -1;
}

int rga_processor_run(RgaProcessor *processor, const uint8_t *src, uint32_t src_stride, uint8_t *dst)
{
    const Nv12Transform *t = &processor->transform;
    uint8_t *output = processor->aligned_output ? processor->aligned_output : dst;
    const im_rect src_rect = {t->crop_x, t->crop_y, t->crop_width, t->crop_height};
    const im_rect dst_rect = {0, 0, t->output_width, t->output_height};
    const rga_buffer_t src_buffer = wrapbuffer_virtualaddr((void *)(uintptr_t)src, t->input_width, t->input_height,
                                                           RK_FORMAT_YCbCr_420_SP, (int)src_stride, t->input_height);
    const rga_buffer_t dst_buffer = wrapbuffer_virtualaddr(output, t->output_width, t->output_height, RK_FORMAT_YCbCr_420_SP,
                                                           (int)processor->output_stride, t->output_height);
    IM_STATUS status;

    /* 尺寸和格式每帧都一样，检查一次即可 */
    if (!processor->checked && t->rotate == 0) {
        if (check_status("imcheck", imcheck(src_buffer, dst_buffer, src_rect, dst_rect)) != 0) {
            return -1;
        }
    }
    processor->checked = 1;

    if (t->rotate != 0) {
        status = imrotate(src_buffer, dst_buffer,
                          t->rotate == 90    ? IM_HAL_TRANSFORM_ROT_90
                          : t->rotate == 180 ? IM_HAL_TRANSFORM_ROT_180
                                             : IM_HAL_TRANSFORM_ROT_270);
    } else if (t->crop_enable) {
        status = imcrop(src_buffer, dst_buffer, src_rect);
    } else {
        status = imresize(src_buffer, dst_buffer);
    }
    if (check_status("transform", status) != 0) {
        return -1;
    }

    if (processor->aligned_output) {
        if (nv12_pack(output, (uint32_t)t->output_width, (uint32_t)t->output_height, processor->output_stride,
                      processor->output_stride) != 0) {
            return -1;
        }
        memcpy(dst, output, nv12_size((uint32_t)t->output_width, t->output_height));
    }
    return 0;
}

#else

int rga_processor_open(RgaProcessor *processor, const Nv12Transform *transform)
{
    (void)transform;
    memset(processor, 0, sizeof(*processor));
    fprintf(stderr, "rga_processor: built without USE_RGA=1\n");
    errno = ENOTSUP;
    return -1;
}

void rga_processor_close(RgaProcessor *processor)
{
    memset(processor, 0, sizeof(*processor));
}

int rga_processor_run(RgaProcessor *processor, const uint8_t *src, uint32_t src_stride, uint8_t *dst)
{
    (void)processor;
    (void)src;
    (void)src_stride;
    (void)dst;
    errno = ENOTSUP;
    return -1;
}

#endif
