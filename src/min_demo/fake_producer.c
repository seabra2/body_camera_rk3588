#include "min_demo/v4l2_capture.h"
#include "utils.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <unistd.h>

typedef struct FakeProducerConfig {
    char device[256];
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t pixfmt;
    uint32_t frame_count; /* 0 表示一直写 */
} FakeProducerConfig;

static volatile sig_atomic_t fake_producer_stop = 0;

static void fake_producer_on_signal(int signo)
{
    (void)signo;
    fake_producer_stop = 1;
}

static int fake_producer_load_config(const char *path, FakeProducerConfig *config)
{
    char pixfmt[16] = "YUYV";

    *config = (FakeProducerConfig){.device = "/dev/video20", .width = 640, .height = 480, .fps = 30};

    const UtilsConfigField fields[] = {
        UTILS_CONFIG_FIELD("DEVICE", UTILS_CONFIG_STRING, config->device),
        UTILS_CONFIG_FIELD("WIDTH", UTILS_CONFIG_UINT, config->width),
        UTILS_CONFIG_FIELD("HEIGHT", UTILS_CONFIG_UINT, config->height),
        UTILS_CONFIG_FIELD("FPS", UTILS_CONFIG_UINT, config->fps),
        UTILS_CONFIG_FIELD("FRAME_COUNT", UTILS_CONFIG_UINT, config->frame_count),
        UTILS_CONFIG_FIELD("PIXEL_FORMAT", UTILS_CONFIG_STRING, pixfmt),
    };
    if (utils_load_config(path, fields, sizeof(fields) / sizeof(fields[0])) != 0) {
        return -1;
    }

    config->pixfmt = v4l2_capture_parse_pixfmt(pixfmt);
    if (config->pixfmt != V4L2_PIX_FMT_YUYV) {
        /* fake_producer_fill_frame 只会生成 YUYV 画面 */
        fprintf(stderr, "%s: unsupported PIXEL_FORMAT=%s\n", path, pixfmt);
        return -1;
    }
    return 0;
}

static int fake_producer_validate_caps(int fd)
{
    struct v4l2_capability capability;

    memset(&capability, 0, sizeof(capability));
    if (ioctl(fd, VIDIOC_QUERYCAP, &capability) != 0) {
        perror("VIDIOC_QUERYCAP");
        return -1;
    }

    if (!(capability.capabilities & V4L2_CAP_VIDEO_OUTPUT)) {
        fprintf(stderr, "device does not expose V4L2 output capability\n");
        errno = ENOTSUP;
        return -1;
    }

    if (!(capability.capabilities & V4L2_CAP_READWRITE)) {
        fprintf(stderr, "device does not support write() output, this demo expects V4L2_CAP_READWRITE\n");
        errno = ENOTSUP;
        return -1;
    }

    return 0;
}

static void fake_producer_fill_frame(uint8_t *frame, const FakeProducerConfig *config, uint32_t frame_id)
{
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t width = config->width;
    uint32_t height = config->height;
    uint8_t moving = (uint8_t)(frame_id % 255U);

    for (y = 0; y < height; ++y) {
        for (x = 0; x < width; x += 2U) {
            size_t index = ((size_t)y * width + x) * 2U;
            uint8_t y0 = (uint8_t)((x + frame_id * 3U) % 255U);
            uint8_t y1 = (uint8_t)((y + frame_id * 5U) % 255U);
            uint8_t u = (uint8_t)(96U + ((y + moving) % 96U));
            uint8_t v = (uint8_t)(128U + ((x + moving) % 96U));

            frame[index + 0] = y0;
            frame[index + 1] = u;
            frame[index + 2] = y1;
            frame[index + 3] = v;
        }
    }
}

static int fake_producer_write_frame(int fd, const void *frame, size_t frame_size)
{
    size_t total = 0;

    while (total < frame_size) {
        ssize_t rc = write(fd, (const char *)frame + total, frame_size - total);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (rc == 0) {
            errno = EPIPE;
            return -1;
        }
        total += (size_t)rc;
    }

    return 0;
}

static int fake_producer_run(const char *config_path)
{
    FakeProducerConfig config;
    struct v4l2_format format;
    uint8_t *frame = NULL;
    size_t frame_size = 0;
    uint32_t frame_id = 0;
    int fd = -1;
    int rc = -1;

    if (fake_producer_load_config(config_path, &config) != 0) {
        return -1;
    }

    fd = open(config.device, O_WRONLY);
    if (fd < 0) {
        perror("open fake camera output");
        return -1;
    }

    if (fake_producer_validate_caps(fd) != 0) {
        close(fd);
        return -1;
    }

    memset(&format, 0, sizeof(format));
    format.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    format.fmt.pix.width = config.width;
    format.fmt.pix.height = config.height;
    format.fmt.pix.pixelformat = config.pixfmt;
    format.fmt.pix.field = V4L2_FIELD_NONE;
    format.fmt.pix.bytesperline = config.width * 2U;
    format.fmt.pix.sizeimage = v4l2_capture_frame_size(config.width, config.height, config.pixfmt);

    if (ioctl(fd, VIDIOC_S_FMT, &format) != 0) {
        perror("VIDIOC_S_FMT output");
        close(fd);
        return -1;
    }

    frame_size = format.fmt.pix.sizeimage;
    frame = malloc(frame_size);
    if (!frame) {
        perror("malloc producer frame");
        close(fd);
        return -1;
    }

    signal(SIGINT, fake_producer_on_signal);
    signal(SIGTERM, fake_producer_on_signal);

    printf("fake_producer: writing %ux%u %s to %s\n",
           format.fmt.pix.width,
           format.fmt.pix.height,
           v4l2_capture_pixfmt_name(format.fmt.pix.pixelformat),
           config.device);

    while (!fake_producer_stop) {
        int write_rc = 0;

        if (config.frame_count != 0U && frame_id >= config.frame_count) {
            break;
        }

        fake_producer_fill_frame(frame, &config, frame_id);
        write_rc = fake_producer_write_frame(fd, frame, frame_size);
        if (write_rc != 0) {
            perror("write fake frame");
            goto cleanup;
        }

        frame_id++;
        utils_sleep_ms(1000U / (config.fps ? config.fps : 30U));
    }

    rc = 0;
    printf("fake_producer: wrote %u frames\n", frame_id);

cleanup:
    free(frame);
    close(fd);
    return rc;
}

int main(int argc, char **argv)
{
    const char *config_path = "config/fake_camera.conf";

    if (argc > 1) {
        if ((strcmp(argv[1], "-c") == 0 || strcmp(argv[1], "--config") == 0) && argc > 2) {
            config_path = argv[2];
        } else {
            fprintf(stderr, "usage: %s [-c config/fake_camera.conf]\n", argv[0]);
            return 1;
        }
    }

    return fake_producer_run(config_path) == 0 ? 0 : 1;
}
