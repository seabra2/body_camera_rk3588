#include "fake_rga.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <rga/im2d.h>

FakeRga g_fake_rga;

int __real_access(const char *path, int mode);
int __wrap_access(const char *path, int mode);

int __wrap_access(const char *path, int mode)
{
    if (strcmp(path, "/dev/rga") != 0) {
        return __real_access(path, mode);
    }
    errno = ENOENT;
    return g_fake_rga.device_missing ? -1 : 0;
}

rga_buffer_t wrapbuffer_virtualaddr_t(void *vir_addr, int width, int height, int wstride, int hstride, int format)
{
    rga_buffer_t buffer;
    memset(&buffer, 0, sizeof(buffer));
    buffer.vir_addr = vir_addr;
    buffer.width = width;
    buffer.height = height;
    buffer.wstride = wstride;
    buffer.hstride = hstride;
    buffer.format = format;
    return buffer;
}

const char *imStrError_t(IM_STATUS status)
{
    return status > IM_STATUS_FAILED ? "ok" : "simulated failure";
}

static int is_supported(const rga_buffer_t *buffer)
{
    return buffer->format == RK_FORMAT_YCbCr_420_SP && buffer->wstride % 16 == 0 && buffer->wstride >= buffer->width &&
           buffer->hstride == buffer->height;
}

IM_STATUS imcheck_t(const rga_buffer_t src, const rga_buffer_t dst, const rga_buffer_t pat, const im_rect src_rect,
                    const im_rect dst_rect, const im_rect pat_rect, const int mode_usage)
{
    (void)pat;
    (void)pat_rect;
    (void)mode_usage;
    ++g_fake_rga.checks;
    if (g_fake_rga.reject_check || !is_supported(&src) || !is_supported(&dst) ||
        src_rect.x + src_rect.width > src.width || src_rect.y + src_rect.height > src.height ||
        dst_rect.width != dst.width || dst_rect.height != dst.height) {
        return IM_STATUS_INVALID_PARAM;
    }
    return IM_STATUS_NOERROR;
}

static IM_STATUS run(const rga_buffer_t *src, const rga_buffer_t *dst, im_rect rect, int rotation, int *counter)
{
    const uint8_t *in = src->vir_addr;
    uint8_t *out = dst->vir_addr;
    int plane;
    int x;
    int y;

    g_fake_rga.last_src_stride = src->wstride;
    if (!is_supported(src) || !is_supported(dst)) {
        return IM_STATUS_INVALID_PARAM;
    }
    memset(out, 0xEE, (size_t)dst->wstride * (size_t)dst->height * 3U / 2U);
    if (g_fake_rga.fail_next > 0) {
        --g_fake_rga.fail_next;
        return IM_STATUS_FAILED;
    }

    for (plane = 0; plane < 2; ++plane) {
        const int shift = plane; /* UV 平面的宽高都是一半，每个单元 2 字节 */
        const int bytes = plane + 1;
        const int width = dst->width >> shift;
        const int height = dst->height >> shift;
        for (y = 0; y < height; ++y) {
            for (x = 0; x < width; ++x) {
                int sx = (rect.x >> shift) + x * (rect.width >> shift) / width;
                int sy = (rect.y >> shift) + y * (rect.height >> shift) / height;
                if (rotation == IM_HAL_TRANSFORM_ROT_90) {
                    sx = y;
                    sy = (src->height >> shift) - 1 - x;
                } else if (rotation == IM_HAL_TRANSFORM_ROT_180) {
                    sx = width - 1 - x;
                    sy = height - 1 - y;
                } else if (rotation == IM_HAL_TRANSFORM_ROT_270) {
                    sx = (src->width >> shift) - 1 - y;
                    sy = x;
                }
                memcpy(out + y * dst->wstride + x * bytes, in + sy * src->wstride + sx * bytes, (size_t)bytes);
            }
        }
        in += src->wstride * src->hstride;
        out += dst->wstride * dst->hstride;
    }
    ++*counter;
    return IM_STATUS_SUCCESS;
}

static im_rect whole(const rga_buffer_t *buffer)
{
    const im_rect rect = {0, 0, buffer->width, buffer->height};
    return rect;
}

IM_STATUS imcopy_t(const rga_buffer_t src, rga_buffer_t dst, int sync)
{
    (void)sync;
    return run(&src, &dst, whole(&src), 0, &g_fake_rga.copies);
}

IM_STATUS imresize_t(const rga_buffer_t src, rga_buffer_t dst, double fx, double fy, int interpolation, int sync)
{
    (void)fx;
    (void)fy;
    (void)interpolation;
    (void)sync;
    return run(&src, &dst, whole(&src), 0, &g_fake_rga.resizes);
}

IM_STATUS imcrop_t(const rga_buffer_t src, rga_buffer_t dst, im_rect rect, int sync)
{
    (void)sync;
    return run(&src, &dst, rect, 0, &g_fake_rga.crops);
}

IM_STATUS imrotate_t(const rga_buffer_t src, rga_buffer_t dst, int rotation, int sync)
{
    (void)sync;
    return run(&src, &dst, whole(&src), rotation, &g_fake_rga.rotates);
}
