#ifndef RECORD_DEVICE_APP_TESTS_FAKE_RGA_H
#define RECORD_DEVICE_APP_TESTS_FAKE_RGA_H

/* 假的 RGA 库：像硬件一样检查行宽对齐，用最近邻方式完成裁剪和缩放，并能模拟失败 */
typedef struct FakeRga {
    int device_missing; /* /dev/rga 不存在 */
    int reject_check;   /* imcheck 不接受这组参数 */
    int fail_next;      /* 接下来几次处理失败，失败时输出里留下垃圾数据 */
    int checks;
    int copies;         /* 各类操作的成功次数 */
    int crops;
    int resizes;
    int rotates;
    int last_src_stride;
} FakeRga;

extern FakeRga g_fake_rga;

#endif
