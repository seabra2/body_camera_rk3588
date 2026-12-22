#include "min_demo/demo_pipeline.h"

#include "min_demo/v4l2_capture.h"
#include "utils.h"

#include <errno.h>
#include <linux/videodev2.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

static const DemoPipelineConfig default_config = {
    .capture_device = "/dev/video20",
    .width = 640,
    .height = 480,
    .fps = 30,
    .pixfmt = V4L2_PIX_FMT_YUYV,
    .capture_timeout_ms = 2000,
    .frame_count = 120,

    .codec = MPP_ENCODER_CODEC_H264,
    .bitrate = 1000000,
    .gop = 30,

    .output_path = "media/test_output/min_demo.h264",
    .enable_mp4_mux = 1,
    .keep_raw_h264 = 1,
    .mp4_mux_tool = "ffmpeg",

    .preview_bind = "0.0.0.0",
    .preview_port = 8080,
    .preview_jpeg_quality = 80,
    .preview_fps = 10,
    .show_fps_overlay = 1,
    .fps_overlay_position = "top-left",
    .fps_overlay_interval_ms = 500,
    .fps_overlay_font_scale = 1,

    .osd_show_timestamp = 1,
    .osd_show_device_id = 1,
    .osd_show_rec = 1,
    .osd_device_id = "RK3588-CAM-001",
    .osd_pos_x = 16,
    .osd_pos_y = 16,
    .osd_scale = 2,
};

static int parse_codec(const char *text, MppEncoderCodec *codec)
{
    if (strcasecmp(text, "h264") == 0 || strcasecmp(text, "avc") == 0) {
        *codec = MPP_ENCODER_CODEC_H264;
        return 0;
    }
    if (strcasecmp(text, "h265") == 0 || strcasecmp(text, "hevc") == 0) {
        *codec = MPP_ENCODER_CODEC_H265;
        return 0;
    }
    errno = EINVAL;
    return -1;
}

/* 没有指定 MP4 路径时，把码流文件的扩展名换成 .mp4 */
static int derive_mp4_path(const char *input, char *output, size_t output_size)
{
    const char *slash = strrchr(input, '/');
    const char *name = slash ? slash + 1 : input;
    const char *dot = strrchr(name, '.');
    const size_t prefix = (dot && dot != name) ? (size_t)(dot - input) : strlen(input);

    if (prefix == 0U || prefix + sizeof(".mp4") > output_size) {
        errno = prefix == 0U ? EINVAL : ENAMETOOLONG;
        return -1;
    }
    memcpy(output, input, prefix);
    memcpy(output + prefix, ".mp4", sizeof(".mp4"));
    return 0;
}

int demo_pipeline_load_config(const char *path, DemoPipelineConfig *config)
{
    char codec[16] = "";
    char pixfmt[16] = "";

    if (!path || !config) {
        errno = EINVAL;
        return -1;
    }
    *config = default_config;

    const UtilsConfigField fields[] = {
        UTILS_CONFIG_FIELD("DEVICE", UTILS_CONFIG_STRING, config->capture_device),
        UTILS_CONFIG_FIELD("WIDTH", UTILS_CONFIG_UINT, config->width),
        UTILS_CONFIG_FIELD("HEIGHT", UTILS_CONFIG_UINT, config->height),
        UTILS_CONFIG_FIELD("FPS", UTILS_CONFIG_UINT, config->fps),
        UTILS_CONFIG_FIELD("PIXEL_FORMAT", UTILS_CONFIG_STRING, pixfmt),
        UTILS_CONFIG_FIELD("CAPTURE_TIMEOUT_MS", UTILS_CONFIG_INT, config->capture_timeout_ms),
        UTILS_CONFIG_FIELD("FRAME_COUNT", UTILS_CONFIG_UINT, config->frame_count),

        UTILS_CONFIG_FIELD("CODEC", UTILS_CONFIG_STRING, codec),
        UTILS_CONFIG_FIELD("BITRATE", UTILS_CONFIG_UINT, config->bitrate),
        UTILS_CONFIG_FIELD("GOP", UTILS_CONFIG_UINT, config->gop),

        UTILS_CONFIG_FIELD("OUTPUT_PATH", UTILS_CONFIG_STRING, config->output_path),
        UTILS_CONFIG_FIELD("ENABLE_MP4_MUX", UTILS_CONFIG_BOOL, config->enable_mp4_mux),
        UTILS_CONFIG_FIELD("MP4_OUTPUT_PATH", UTILS_CONFIG_STRING, config->mp4_output_path),
        UTILS_CONFIG_FIELD("KEEP_RAW_H264", UTILS_CONFIG_BOOL, config->keep_raw_h264),
        UTILS_CONFIG_FIELD("MP4_MUX_TOOL", UTILS_CONFIG_STRING, config->mp4_mux_tool),

        UTILS_CONFIG_FIELD("PREVIEW_ENABLE", UTILS_CONFIG_BOOL, config->preview_enable),
        UTILS_CONFIG_FIELD("PREVIEW_BIND", UTILS_CONFIG_STRING, config->preview_bind),
        UTILS_CONFIG_FIELD("PREVIEW_PORT", UTILS_CONFIG_INT, config->preview_port),
        UTILS_CONFIG_FIELD("PREVIEW_JPEG_QUALITY", UTILS_CONFIG_INT, config->preview_jpeg_quality),
        UTILS_CONFIG_FIELD("PREVIEW_FPS", UTILS_CONFIG_UINT, config->preview_fps),
        UTILS_CONFIG_FIELD("PREVIEW_WIDTH", UTILS_CONFIG_UINT, config->preview_width),
        UTILS_CONFIG_FIELD("PREVIEW_HEIGHT", UTILS_CONFIG_UINT, config->preview_height),
        UTILS_CONFIG_FIELD("SHOW_FPS_OVERLAY", UTILS_CONFIG_BOOL, config->show_fps_overlay),
        UTILS_CONFIG_FIELD("FPS_OVERLAY_POSITION", UTILS_CONFIG_STRING, config->fps_overlay_position),
        UTILS_CONFIG_FIELD("FPS_OVERLAY_INTERVAL_MS", UTILS_CONFIG_UINT, config->fps_overlay_interval_ms),
        UTILS_CONFIG_FIELD("FPS_OVERLAY_FONT_SCALE", UTILS_CONFIG_UINT, config->fps_overlay_font_scale),

        UTILS_CONFIG_FIELD("RGA_ENABLE", UTILS_CONFIG_BOOL, config->rga_enable),
        UTILS_CONFIG_FIELD("RGA_OUTPUT_WIDTH", UTILS_CONFIG_UINT, config->rga_output_width),
        UTILS_CONFIG_FIELD("RGA_OUTPUT_HEIGHT", UTILS_CONFIG_UINT, config->rga_output_height),
        UTILS_CONFIG_FIELD("RGA_CROP_ENABLE", UTILS_CONFIG_BOOL, config->rga_crop_enable),
        UTILS_CONFIG_FIELD("RGA_CROP_X", UTILS_CONFIG_INT, config->rga_crop_x),
        UTILS_CONFIG_FIELD("RGA_CROP_Y", UTILS_CONFIG_INT, config->rga_crop_y),
        UTILS_CONFIG_FIELD("RGA_CROP_W", UTILS_CONFIG_INT, config->rga_crop_w),
        UTILS_CONFIG_FIELD("RGA_CROP_H", UTILS_CONFIG_INT, config->rga_crop_h),
        UTILS_CONFIG_FIELD("RGA_ROTATE", UTILS_CONFIG_INT, config->rga_rotate),

        UTILS_CONFIG_FIELD("OSD_ENABLE", UTILS_CONFIG_BOOL, config->osd_enable),
        UTILS_CONFIG_FIELD("OSD_SHOW_TIMESTAMP", UTILS_CONFIG_BOOL, config->osd_show_timestamp),
        UTILS_CONFIG_FIELD("OSD_SHOW_DEVICE_ID", UTILS_CONFIG_BOOL, config->osd_show_device_id),
        UTILS_CONFIG_FIELD("OSD_SHOW_REC", UTILS_CONFIG_BOOL, config->osd_show_rec),
        UTILS_CONFIG_FIELD("OSD_DEVICE_ID", UTILS_CONFIG_STRING, config->osd_device_id),
        UTILS_CONFIG_FIELD("OSD_POS_X", UTILS_CONFIG_UINT, config->osd_pos_x),
        UTILS_CONFIG_FIELD("OSD_POS_Y", UTILS_CONFIG_UINT, config->osd_pos_y),
        UTILS_CONFIG_FIELD("OSD_SCALE", UTILS_CONFIG_UINT, config->osd_scale),
    };
    if (utils_load_config(path, fields, sizeof(fields) / sizeof(fields[0])) != 0) {
        return -1;
    }

    if (codec[0] && parse_codec(codec, &config->codec) != 0) {
        fprintf(stderr, "%s: unsupported CODEC=%s\n", path, codec);
        return -1;
    }
    if (pixfmt[0]) {
        config->pixfmt = v4l2_capture_parse_pixfmt(pixfmt);
        if (config->pixfmt == 0U) {
            fprintf(stderr, "%s: unsupported PIXEL_FORMAT=%s\n", path, pixfmt);
            errno = EINVAL;
            return -1;
        }
    }
    if (!config->mp4_output_path[0] &&
        derive_mp4_path(config->output_path, config->mp4_output_path, sizeof(config->mp4_output_path)) != 0) {
        fprintf(stderr, "%s: cannot derive MP4 path from OUTPUT_PATH=%s\n", path, config->output_path);
        return -1;
    }
    return 0;
}
