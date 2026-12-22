#ifndef RECORD_DEVICE_APP_MIN_DEMO_RGA_PROCESSOR_H
#define RECORD_DEVICE_APP_MIN_DEMO_RGA_PROCESSOR_H

#include "min_demo/nv12_transform.h"

#include <stdint.h>

/* RGA 要求 NV12 每行的字节数是 16 的倍数 */
#define RGA_STRIDE_ALIGN 16U

/* 用 RK3588 的 RGA 硬件完成裁剪、缩放和旋转。编译时需要 USE_RGA=1。 */
typedef struct RgaProcessor {
    Nv12Transform transform;
    uint32_t output_stride;
    uint8_t *aligned_output;  /* 输出宽度不是 16 的倍数时，RGA 先写到这里再去掉行填充 */
    int checked;
} RgaProcessor;

/* transform 必须已经过 nv12_transform_prepare。RGA 不可用时返回 -1，由调用者改用 CPU。 */
int rga_processor_open(RgaProcessor *processor, const Nv12Transform *transform);
void rga_processor_close(RgaProcessor *processor);

/* 输入的 Y 和 UV 使用相同的行宽 src_stride；输出没有行填充。 */
int rga_processor_run(RgaProcessor *processor, const uint8_t *src, uint32_t src_stride, uint8_t *dst);

#endif
