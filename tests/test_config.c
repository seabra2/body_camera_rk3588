/* 配置文件读取的测试：默认值、只写部分项、写错时的提示，以及仓库自带的配置都能读 */
#include "min_demo/demo_pipeline.h"
#include "utils.h"

#include <glob.h>
#include <linux/videodev2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int checks = 0;
static int failures = 0;

#define CHECK(condition)                                                    \
    do {                                                                    \
        ++checks;                                                           \
        if (!(condition)) {                                                 \
            ++failures;                                                     \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);     \
        }                                                                   \
    } while (0)

static char config_path[] = "/tmp/test_config.XXXXXX";
static DemoPipelineConfig config;
static char message[1024]; /* 上一次读取时打印的错误和警告 */

static int load_file(const char *path)
{
    FILE *capture = tmpfile();
    const int saved_stderr = dup(STDERR_FILENO);
    int rc = 0;

    if (!capture || saved_stderr < 0) {
        abort();
    }
    fflush(stderr);
    dup2(fileno(capture), STDERR_FILENO);
    memset(&config, 0xa5, sizeof(config)); /* 结果不能依赖传入的内容 */
    rc = demo_pipeline_load_config(path, &config);
    fflush(stderr);
    dup2(saved_stderr, STDERR_FILENO);
    close(saved_stderr);

    rewind(capture);
    message[fread(message, 1, sizeof(message) - 1U, capture)] = '\0';
    fclose(capture);
    return rc;
}

static int load(const char *text)
{
    FILE *file = fopen(config_path, "w");

    if (!file || fputs(text, file) < 0 || fclose(file) != 0) {
        abort();
    }
    return load_file(config_path);
}

/* 读取应该失败，并说明是哪一行、什么原因 */
static int fails_with(const char *text, const char *expected)
{
    if (load(text) != -1 || !strstr(message, expected)) {
        printf("input: %.60s\nmessage: %s\n", text, message);
        return 0;
    }
    return 1;
}

static void test_defaults(void)
{
    /* 没有写的项都用默认值，其中的字符串曾经会变成空的 */
    CHECK(load("") == 0 && message[0] == '\0');
    CHECK(strcmp(config.capture_device, "/dev/video20") == 0);
    CHECK(config.width == 640 && config.height == 480 && config.fps == 30 && config.pixfmt == V4L2_PIX_FMT_YUYV);
    CHECK(config.frame_count == 120 && config.capture_timeout_ms == 2000);
    CHECK(config.codec == MPP_ENCODER_CODEC_H264 && config.bitrate == 1000000 && config.gop == 30);
    CHECK(strcmp(config.output_path, "media/test_output/min_demo.h264") == 0);
    CHECK(strcmp(config.mp4_output_path, "media/test_output/min_demo.mp4") == 0);
    CHECK(config.enable_mp4_mux == 1 && config.keep_raw_h264 == 1 && strcmp(config.mp4_mux_tool, "ffmpeg") == 0);
    CHECK(config.preview_enable == 0 && strcmp(config.preview_bind, "127.0.0.1") == 0 && config.preview_port == 8080);
    CHECK(config.preview_jpeg_quality == 80 && config.preview_fps == 10 && config.preview_width == 0);
    CHECK(config.show_fps_overlay == 1 && strcmp(config.fps_overlay_position, "top-left") == 0);
    CHECK(config.fps_overlay_interval_ms == 500 && config.fps_overlay_font_scale == 1);
    CHECK(config.rga_enable == 0 && config.rga_crop_enable == 0 && config.rga_rotate == 0);
    CHECK(config.osd_enable == 0 && config.osd_show_timestamp == 1 && config.osd_show_device_id == 1);
    CHECK(config.osd_show_rec == 1 && strcmp(config.osd_device_id, "RK3588-CAM-001") == 0);
    CHECK(config.osd_pos_x == 16 && config.osd_pos_y == 16 && config.osd_scale == 2);
}

static void test_values(void)
{
    CHECK(load("# 整行注释\n"
               "\n"
               "  DEVICE = /dev/video11  # 行尾注释\r\n"
               "WIDTH=1920\n"
               "PIXEL_FORMAT=NV12\n"
               "CODEC=hevc\n"
               "PREVIEW_ENABLE=yes\n"
               "SHOW_FPS_OVERLAY=OFF\n"
               "RGA_CROP_X=-2\n"
               "OSD_DEVICE_ID=CAM 01\n"
               "FPS=25\n"
               "FPS=60\n"
               "HEIGHT=\n"
               "BITRATE=4294967295") == 0);
    CHECK(message[0] == '\0');
    CHECK(strcmp(config.capture_device, "/dev/video11") == 0 && config.width == 1920);
    CHECK(config.pixfmt == V4L2_PIX_FMT_NV12 && config.codec == MPP_ENCODER_CODEC_H265);
    CHECK(config.preview_enable == 1 && config.show_fps_overlay == 0 && config.rga_crop_x == -2);
    CHECK(strcmp(config.osd_device_id, "CAM 01") == 0);
    CHECK(config.fps == 60);     /* 写了两次时以后一次为准 */
    CHECK(config.height == 480); /* 值为空等于没写 */
    CHECK(config.bitrate == 4294967295U);

    CHECK(load("PIXEL_FORMAT=MJPEG\n") == 0 && config.pixfmt == V4L2_PIX_FMT_MJPEG);
    CHECK(load("CODEC=H264\nPIXEL_FORMAT=YUYV\n") == 0 && config.codec == MPP_ENCODER_CODEC_H264);
    CHECK(load("CODEC=avc\n") == 0 && config.codec == MPP_ENCODER_CODEC_H264);
    CHECK(load("CODEC=h265\n") == 0 && config.codec == MPP_ENCODER_CODEC_H265);

    /* 写错项名不影响录像，但要提醒 */
    CHECK(load("WIDTH=1280\nHIGHT=720\n") == 0 && config.width == 1280);
    CHECK(strstr(message, ":2: warning: unknown key HIGHT") != NULL);
}

static void test_mp4_path(void)
{
    CHECK(load("OUTPUT_PATH=out/a.b/video.h264\n") == 0 && strcmp(config.mp4_output_path, "out/a.b/video.mp4") == 0);
    CHECK(load("OUTPUT_PATH=out.d/video\nMP4_OUTPUT_PATH=\n") == 0 && strcmp(config.mp4_output_path, "out.d/video.mp4") == 0);
    CHECK(load("OUTPUT_PATH=/tmp/.hidden\n") == 0 && strcmp(config.mp4_output_path, "/tmp/.hidden.mp4") == 0);
    CHECK(load("MP4_OUTPUT_PATH=b.mp4\nOUTPUT_PATH=a.h264\n") == 0 && strcmp(config.mp4_output_path, "b.mp4") == 0);
}

static void test_errors(void)
{
    char text[700];

    CHECK(fails_with("\nWIDTH=1920x1080\n", ":2: expected a non-negative integer"));
    CHECK(fails_with("FPS=-1\n", "expected a non-negative integer"));
    CHECK(fails_with("BITRATE=4294967296\n", "expected a non-negative integer"));
    CHECK(fails_with("PREVIEW_PORT=http\n", "expected an integer"));
    CHECK(fails_with("RGA_ROTATE=2147483648\n", "expected an integer"));
    CHECK(fails_with("OSD_ENABLE=2\n", "expected 0 or 1"));
    CHECK(fails_with("CODEC=vp9\n", "unsupported CODEC=vp9"));
    CHECK(fails_with("PIXEL_FORMAT=RGB\n", "unsupported PIXEL_FORMAT=RGB"));
    CHECK(fails_with("WIDTH=1\nWIDTH 1920\n", ":2: expected KEY=VALUE"));

    /* 最长 255 个字符，再长要报错，不能截断成另一个路径 */
    snprintf(text, sizeof(text), "DEVICE=%0255d\n", 0);
    CHECK(load(text) == 0 && strlen(config.capture_device) == 255U);
    snprintf(text, sizeof(text), "DEVICE=%0256d\n", 0);
    CHECK(fails_with(text, "value is too long"));
    snprintf(text, sizeof(text), "OUTPUT_PATH=%0255d\n", 0);
    CHECK(fails_with(text, "cannot derive MP4 path"));
    /* 一行超过缓冲区时，后半截不能当成新的一行 */
    snprintf(text, sizeof(text), "#%0510dWIDTH=1\n", 0);
    CHECK(fails_with(text, ":1: line is too long"));

    CHECK(load_file("/nonexistent/record.conf") == -1 && strstr(message, "/nonexistent/record.conf: No such file"));
    CHECK(load_file("/tmp") == -1 && message[0] != '\0'); /* 目录能打开，但读不出内容 */
    CHECK(load_file(NULL) == -1);
}

/* 仓库自带的配置都能读，没有写错的项 */
static void test_repository_configs(void)
{
    glob_t files;

    CHECK(glob("config/*.conf", 0, NULL, &files) == 0 && files.gl_pathc >= 5U);
    for (size_t i = 0; i < files.gl_pathc; ++i) {
        const char *path = files.gl_pathv[i];
        CHECK(load_file(path) == 0 && message[0] == '\0');
        CHECK(strcmp(config.preview_bind, "127.0.0.1") == 0); /* 预览没有密码，默认只有本机能访问 */
        if (strstr(path, "real_camera")) {
            CHECK(strcmp(config.capture_device, "/dev/video-camera0") == 0 && config.width == 1920 && config.fps == 30);
            CHECK(config.pixfmt == V4L2_PIX_FMT_NV12 && config.rga_enable == (strstr(path, "rga_720p") != NULL));
            CHECK(config.rga_output_width == (config.rga_enable ? 1280U : 0U));
        }
        if (strstr(path, "real_camera") || strstr(path, "usb_camera")) {
            /* 录像默认有时间和设备编号；空闲预览也用这些配置，不能显示 REC。预览的帧率不能盖住水印 */
            CHECK(config.osd_enable == 1 && config.osd_show_timestamp == 1 && config.osd_show_device_id == 1);
            CHECK(config.osd_show_rec == 0 && strcmp(config.osd_device_id, "CAM-001") == 0);
            CHECK(strcmp(config.fps_overlay_position, "top-right") == 0);
        }
    }
    globfree(&files);
}

int main(void)
{
    const int fd = mkstemp(config_path);

    if (fd < 0) {
        perror("mkstemp");
        return 1;
    }
    close(fd);
    test_defaults();
    test_values();
    test_mp4_path();
    test_errors();
    test_repository_configs();
    unlink(config_path);
    printf("test_config: checks=%d failures=%d\nresult=%s\n", checks, failures, failures ? "fail" : "pass");
    return failures ? 1 : 0;
}
