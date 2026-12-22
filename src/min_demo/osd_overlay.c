#include "min_demo/osd_overlay.h"

#include <stdio.h>
#include <string.h>

#define OSD_MAX_SCALE 16
#define OSD_WHITE 235U
#define OSD_DARK 48U

typedef struct OsdGlyph {
    char ch;
    uint8_t rows[OSD_FONT_HEIGHT];
} OsdGlyph;

static const OsdGlyph g_osd_glyphs[] = {
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
    {'-', {0x00, 0x00, 0x00, 0x1f, 0x00, 0x00, 0x00}},
    {'_', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1f}},
    {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x0c}},
    {':', {0x00, 0x04, 0x00, 0x00, 0x00, 0x04, 0x00}},
    {'/', {0x01, 0x02, 0x04, 0x08, 0x10, 0x00, 0x00}},
    {'0', {0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e}},
    {'1', {0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e}},
    {'2', {0x0e, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1f}},
    {'3', {0x1e, 0x01, 0x01, 0x06, 0x01, 0x01, 0x1e}},
    {'4', {0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02}},
    {'5', {0x1f, 0x10, 0x10, 0x1e, 0x01, 0x01, 0x1e}},
    {'6', {0x06, 0x08, 0x10, 0x1e, 0x11, 0x11, 0x0e}},
    {'7', {0x1f, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e}},
    {'9', {0x0e, 0x11, 0x11, 0x0f, 0x01, 0x02, 0x0c}},
    {'A', {0x0e, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11}},
    {'B', {0x1e, 0x11, 0x11, 0x1e, 0x11, 0x11, 0x1e}},
    {'C', {0x0e, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0e}},
    {'D', {0x1c, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1c}},
    {'E', {0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x1f}},
    {'F', {0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x10}},
    {'G', {0x0e, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0f}},
    {'H', {0x11, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11}},
    {'I', {0x0e, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e}},
    {'J', {0x01, 0x01, 0x01, 0x01, 0x11, 0x11, 0x0e}},
    {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f}},
    {'M', {0x11, 0x1b, 0x15, 0x15, 0x11, 0x11, 0x11}},
    {'N', {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11}},
    {'O', {0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e}},
    {'P', {0x1e, 0x11, 0x11, 0x1e, 0x10, 0x10, 0x10}},
    {'Q', {0x0e, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0d}},
    {'R', {0x1e, 0x11, 0x11, 0x1e, 0x14, 0x12, 0x11}},
    {'S', {0x0f, 0x10, 0x10, 0x0e, 0x01, 0x01, 0x1e}},
    {'T', {0x1f, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
    {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e}},
    {'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0a, 0x04}},
    {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0a}},
    {'X', {0x11, 0x11, 0x0a, 0x04, 0x0a, 0x11, 0x11}},
    {'Y', {0x11, 0x11, 0x0a, 0x04, 0x04, 0x04, 0x04}},
    {'Z', {0x1f, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1f}},
};

static const OsdGlyph *osd_overlay_find_glyph(char ch)
{
    size_t i = 0U;

    if (ch >= 'a' && ch <= 'z') {
        ch = (char)(ch - 'a' + 'A');
    }

    for (i = 0U; i < (sizeof(g_osd_glyphs) / sizeof(g_osd_glyphs[0])); ++i) {
        if (g_osd_glyphs[i].ch == ch) {
            return &g_osd_glyphs[i];
        }
    }

    return &g_osd_glyphs[0];
}

void osd_overlay_fill_rect(uint8_t *y_plane, int width, int height, int stride_y,
                           int x, int y, int rect_w, int rect_h, uint8_t y_value)
{
    const int left = x < 0 ? 0 : x;
    const int right = x + rect_w > width ? width : x + rect_w;
    const int bottom = y + rect_h > height ? height : y + rect_h;
    int row;

    if (!y_plane || stride_y < width || left >= right) {
        return;
    }
    for (row = y < 0 ? 0 : y; row < bottom; ++row) {
        memset(y_plane + (size_t)row * (size_t)stride_y + left, y_value, (size_t)(right - left));
    }
}

void osd_overlay_draw_text(uint8_t *y_plane,
                           int width,
                           int height,
                           int stride_y,
                           int start_x,
                           int start_y,
                           uint32_t scale,
                           const char *text,
                           uint8_t y_value)
{
    size_t idx = 0U;
    int x = start_x;
    uint32_t draw_scale = scale ? scale : 1U;

    if (!y_plane || !text || stride_y < width) {
        return;
    }

    for (idx = 0U; text[idx] != '\0'; ++idx) {
        const OsdGlyph *glyph = osd_overlay_find_glyph(text[idx]);
        int glyph_y = 0;

        for (glyph_y = 0; glyph_y < OSD_FONT_HEIGHT; ++glyph_y) {
            int glyph_x = 0;

            for (glyph_x = 0; glyph_x < OSD_FONT_WIDTH; ++glyph_x) {
                if ((glyph->rows[glyph_y] & (uint8_t)(1U << (OSD_FONT_WIDTH - 1 - glyph_x))) == 0U) {
                    continue;
                }

                osd_overlay_fill_rect(y_plane,
                                      width,
                                      height,
                                      stride_y,
                                      x + (glyph_x * (int)draw_scale),
                                      start_y + (glyph_y * (int)draw_scale),
                                      (int)draw_scale,
                                      (int)draw_scale,
                                      y_value);
            }
        }

        x += (int)((OSD_FONT_WIDTH + 1U) * draw_scale);
    }
}

void osd_overlay_draw(const OsdOverlayConfig *config, uint8_t *y_plane, int width, int height, int stride_y, time_t now)
{
    const int scale = config->scale < 1U ? 1 : config->scale > OSD_MAX_SCALE ? OSD_MAX_SCALE : (int)config->scale;
    const int line_height = OSD_FONT_HEIGHT * scale + scale + 4;
    /* 配置的位置超出画面时按画面边缘处理，后面的加法不会溢出 */
    const int x = config->pos_x > (uint32_t)width ? width : (int)config->pos_x;
    int y = config->pos_y > (uint32_t)height ? height : (int)config->pos_y;
    struct tm local_tm;
    char text[80];

    if (!config->enable) {
        return;
    }
    if (config->show_timestamp && localtime_r(&now, &local_tm) &&
        strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &local_tm) > 0U) {
        osd_overlay_draw_text(y_plane, width, height, stride_y, x, y, (uint32_t)scale, text, OSD_WHITE);
        y += line_height;
    }
    if (config->show_device_id) {
        snprintf(text, sizeof(text), "ID: %s", config->device_id);
        osd_overlay_draw_text(y_plane, width, height, stride_y, x, y, (uint32_t)scale, text, OSD_WHITE);
        y += line_height;
    }
    if (config->show_rec) {
        const int text_width = 3 * (OSD_FONT_WIDTH + 1) * scale;
        osd_overlay_fill_rect(y_plane, width, height, stride_y, x - 2, y - 2, text_width + 4,
                              OSD_FONT_HEIGHT * scale + 4, OSD_DARK);
        osd_overlay_draw_text(y_plane, width, height, stride_y, x, y, (uint32_t)scale, "REC", OSD_WHITE);
    }
}
