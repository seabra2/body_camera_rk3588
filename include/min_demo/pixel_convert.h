#ifndef RECORD_DEVICE_APP_MIN_DEMO_PIXEL_CONVERT_H
#define RECORD_DEVICE_APP_MIN_DEMO_PIXEL_CONVERT_H

#include <stdint.h>

/* YUYV 转成紧凑的 NV12（没有行填充）。宽高必须是偶数，每两行的色度取平均。 */
int yuyv_to_nv12(const uint8_t *src, uint32_t src_stride, uint32_t width, uint32_t height, uint8_t *dst);

/* 原地去掉 NV12 的行填充，之后每行正好 width 字节，UV 紧跟在 Y 后面。 */
int nv12_pack(uint8_t *data, uint32_t width, uint32_t height, uint32_t stride_y, uint32_t stride_uv);

#endif
