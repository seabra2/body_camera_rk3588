#ifndef RECORD_DEVICE_APP_MIN_DEMO_NV12_TRANSFORM_H
#define RECORD_DEVICE_APP_MIN_DEMO_NV12_TRANSFORM_H

#include <stdint.h>

/*
 * NV12 的裁剪、缩放和旋转参数，RGA 和 CPU 两种实现共用。
 * 裁剪后会缩放到输出尺寸；旋转（顺时针 90/180/270 度）不能和裁剪、缩放同时使用。
 */
typedef struct Nv12Transform {
    int32_t input_width;
    int32_t input_height;
    int32_t output_width;  /* 0 表示和输入一样（旋转 90/270 度时宽高互换） */
    int32_t output_height;
    int32_t crop_enable;   /* 0 表示使用整个画面，此时由 prepare 填写下面四项 */
    int32_t crop_x;
    int32_t crop_y;
    int32_t crop_width;
    int32_t crop_height;
    int32_t rotate;
} Nv12Transform;

/* 检查参数并补全默认值。不合法时打印原因，返回 -1。 */
int nv12_transform_prepare(Nv12Transform *transform);

/* 输出和输入完全一样，不需要处理 */
int nv12_transform_is_identity(const Nv12Transform *transform);

/* CPU 实现，没有 RGA 时使用。缩放用双线性插值；输出没有行填充，不能和输入重叠。 */
void nv12_transform_run_cpu(const Nv12Transform *transform, const uint8_t *src, uint32_t stride_y, uint32_t stride_uv,
                            uint8_t *dst);

#endif
