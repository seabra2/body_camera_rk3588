#ifndef RECORD_DEVICE_APP_MIN_DEMO_PREVIEW_IMAGE_H
#define RECORD_DEVICE_APP_MIN_DEMO_PREVIEW_IMAGE_H

#include <stddef.h>
#include <stdint.h>

/*
 * 预览图：把 NV12 画面缩小并压缩成 JPEG。
 *
 * JPEG 内部本来就是 YUV 4:2:0，与 NV12 相同，所以不经过 RGB：缩放时顺便把 U、V 分开，
 * 并把亮度、色度从视频的 16~235 / 16~240 拉伸到 JPEG 的 0~255，然后直接交给 libjpeg。
 */
typedef struct PreviewImage {
    uint32_t src_width;
    uint32_t src_height;
    uint32_t width;
    uint32_t height;
    uint32_t stride;        /* 亮度平面每行字节数，按 16 对齐；色度平面是它的一半 */
    uint32_t padded_height; /* 按 16 对齐 */
    uint8_t *y;             /* 三个平面在同一块内存里，y 是起始地址 */
    uint8_t *u;
    uint8_t *v;
    uint32_t *columns;      /* 每个目标列对应的源列，先亮度后色度 */
    uint8_t *jpeg;
    size_t jpeg_capacity;
    uint8_t luma_table[256];
    uint8_t chroma_table[256];
} PreviewImage;

/* 宽高必须是偶数。失败返回 -1 并设置 errno。 */
int preview_image_open(PreviewImage *image, uint32_t src_width, uint32_t src_height, uint32_t width, uint32_t height);
void preview_image_close(PreviewImage *image);

/* 缩放一帧 NV12，之后可以在 image->y 上叠加文字 */
int preview_image_load_nv12(PreviewImage *image, const uint8_t *data, size_t size, uint32_t stride_y, uint32_t stride_uv);

/* 压缩成 JPEG。数据归 image 所有，下次调用前有效。 */
int preview_image_compress(PreviewImage *image, int quality, const uint8_t **data, size_t *size);

#endif
