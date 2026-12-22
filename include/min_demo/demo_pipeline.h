#ifndef RECORD_DEVICE_APP_MIN_DEMO_DEMO_PIPELINE_H
#define RECORD_DEVICE_APP_MIN_DEMO_DEMO_PIPELINE_H

#include "min_demo/mpp_encoder.h"

#include <stdint.h>

/* 录像程序的配置，各项含义和默认值见 config/ 和 demo_pipeline.c */
typedef struct DemoPipelineConfig {
    /* 采集 */
    char capture_device[256];
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t pixfmt; /* V4L2_PIX_FMT_YUYV 或 V4L2_PIX_FMT_NV12 */
    int capture_timeout_ms;
    uint32_t frame_count; /* 0 表示一直录 */

    /* 编码 */
    MppEncoderCodec codec;
    uint32_t bitrate;
    uint32_t gop;

    /* 输出文件 */
    char output_path[256];
    int enable_mp4_mux;
    char mp4_output_path[256]; /* 没有指定时由 output_path 换扩展名得到 */
    int keep_raw_h264;
    char mp4_mux_tool[64];

    /* 预览，宽高为 0 表示和录像相同 */
    int preview_enable;
    char preview_bind[64];
    int preview_port;
    int preview_jpeg_quality;
    uint32_t preview_fps;
    uint32_t preview_width;
    uint32_t preview_height;
    int show_fps_overlay;
    char fps_overlay_position[16]; /* top-left 或 top-right */
    uint32_t fps_overlay_interval_ms;
    uint32_t fps_overlay_font_scale;

    /* 裁剪、缩放、旋转，输出宽高为 0 表示不缩放 */
    int rga_enable;
    uint32_t rga_output_width;
    uint32_t rga_output_height;
    int rga_crop_enable;
    int rga_crop_x;
    int rga_crop_y;
    int rga_crop_w;
    int rga_crop_h;
    int rga_rotate;

    /* 水印 */
    int osd_enable;
    int osd_show_timestamp;
    int osd_show_device_id;
    int osd_show_rec;
    char osd_device_id[64];
    uint32_t osd_pos_x;
    uint32_t osd_pos_y;
    uint32_t osd_scale;
} DemoPipelineConfig;

/* 读取配置文件，没有写的项使用默认值。失败时打印原因并返回 -1。 */
int demo_pipeline_load_config(const char *path, DemoPipelineConfig *config);

#endif
