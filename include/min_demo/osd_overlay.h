#ifndef RECORD_DEVICE_APP_MIN_DEMO_OSD_OVERLAY_H
#define RECORD_DEVICE_APP_MIN_DEMO_OSD_OVERLAY_H

#include <stdint.h>
#include <time.h>

#define OSD_FONT_WIDTH 5
#define OSD_FONT_HEIGHT 7

typedef struct OsdOverlayConfig {
    int enable;
    int show_timestamp;
    int show_device_id;
    int show_rec;
    char device_id[64];
    uint32_t pos_x;
    uint32_t pos_y;
    uint32_t scale;
} OsdOverlayConfig;

/* 在 NV12 的亮度平面上画水印：时间、设备编号和 REC 标志。enable 为 0 时不画。 */
void osd_overlay_draw(const OsdOverlayConfig *config, uint8_t *y_plane, int width, int height, int stride_y, time_t now);

/* 在亮度平面上画矩形和文字，超出画面的部分不画。文字支持数字、字母和 - _ . : / */
void osd_overlay_fill_rect(uint8_t *y_plane, int width, int height, int stride_y,
                           int x, int y, int rect_w, int rect_h, uint8_t y_value);
void osd_overlay_draw_text(uint8_t *y_plane, int width, int height, int stride_y,
                           int start_x, int start_y, uint32_t scale, const char *text, uint8_t y_value);

#endif
