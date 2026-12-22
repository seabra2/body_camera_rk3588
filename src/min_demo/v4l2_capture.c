#include "min_demo/v4l2_capture.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define V4L2_CAPTURE_REQUEST_BUFFERS 4U

static uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((uint64_t)ts.tv_sec * 1000000000ULL) + (uint64_t)ts.tv_nsec;
}

static int xioctl(int fd, unsigned long request, void *arg)
{
    int rc;

    do {
        rc = ioctl(fd, request, arg);
    } while (rc != 0 && errno == EINTR);
    return rc;
}

static int is_mplane(const V4L2Capture *capture)
{
    return capture->buffer_type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
}

/* ---------- 像素格式 ---------- */

uint32_t v4l2_capture_parse_pixfmt(const char *name)
{
    if (!name || strcmp(name, "YUYV") == 0) {
        return V4L2_PIX_FMT_YUYV;
    }
    if (strcmp(name, "NV12") == 0) {
        return V4L2_PIX_FMT_NV12;
    }
    if (strcmp(name, "MJPEG") == 0) {
        return V4L2_PIX_FMT_MJPEG;
    }
    return 0U;
}

const char *v4l2_capture_pixfmt_name(uint32_t pixfmt)
{
    switch (pixfmt) {
    case V4L2_PIX_FMT_YUYV:
        return "YUYV";
    case V4L2_PIX_FMT_NV12:
        return "NV12";
    case V4L2_PIX_FMT_MJPEG:
        return "MJPEG";
    default:
        return "UNKNOWN";
    }
}

/* 一行的最小字节数：YUYV 每像素 2 字节；NV12 的 Y 平面每像素 1 字节；MJPEG 是压缩数据，没有行的概念 */
static uint32_t min_bytesperline(uint32_t width, uint32_t pixfmt)
{
    switch (pixfmt) {
    case V4L2_PIX_FMT_YUYV:
        return width * 2U;
    case V4L2_PIX_FMT_NV12:
        return width;
    default:
        return 0U;
    }
}

static size_t layout_size(uint32_t bytesperline, uint32_t height, uint32_t pixfmt)
{
    const size_t plane = (size_t)bytesperline * (size_t)height;

    /* NV12 的 UV 平面紧跟在 Y 后面，行宽相同，行数是一半 */
    return pixfmt == V4L2_PIX_FMT_NV12 ? plane + (plane / 2U) : plane;
}

size_t v4l2_capture_frame_size(uint32_t width, uint32_t height, uint32_t pixfmt)
{
    return layout_size(min_bytesperline(width, pixfmt), height, pixfmt);
}

/* ---------- 打开设备 ---------- */

static int select_buffer_type(V4L2Capture *capture)
{
    struct v4l2_capability capability;
    uint32_t caps;

    memset(&capability, 0, sizeof(capability));
    if (xioctl(capture->fd, VIDIOC_QUERYCAP, &capability) != 0) {
        perror("v4l2_capture: VIDIOC_QUERYCAP");
        return -1;
    }

    /* capabilities 描述整个物理设备，device_caps 才是当前这个节点的能力 */
    caps = (capability.capabilities & V4L2_CAP_DEVICE_CAPS) ? capability.device_caps : capability.capabilities;

    if (caps & V4L2_CAP_VIDEO_CAPTURE_MPLANE) {
        capture->buffer_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    } else if (caps & V4L2_CAP_VIDEO_CAPTURE) {
        capture->buffer_type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    } else {
        fprintf(stderr, "v4l2_capture: not a video capture device\n");
        errno = ENOTSUP;
        return -1;
    }

    if (!(caps & V4L2_CAP_STREAMING)) {
        fprintf(stderr, "v4l2_capture: device does not support streaming I/O\n");
        errno = ENOTSUP;
        return -1;
    }
    return 0;
}

/* 把单平面和多平面两种格式描述统一读到 capture 中 */
static int load_format(V4L2Capture *capture, const struct v4l2_format *format)
{
    uint32_t min_line;

    if (is_mplane(capture)) {
        const struct v4l2_pix_format_mplane *pix = &format->fmt.pix_mp;

        /* YUYV 和 NV12 都只占一块连续内存，分成多块的是 NV12M，这里不支持 */
        if (pix->num_planes != 1U) {
            fprintf(stderr, "v4l2_capture: unsupported plane count %u\n", pix->num_planes);
            errno = ENOTSUP;
            return -1;
        }
        capture->width = pix->width;
        capture->height = pix->height;
        capture->pixfmt = pix->pixelformat;
        capture->bytesperline = pix->plane_fmt[0].bytesperline;
        capture->sizeimage = pix->plane_fmt[0].sizeimage;
    } else {
        const struct v4l2_pix_format *pix = &format->fmt.pix;

        capture->width = pix->width;
        capture->height = pix->height;
        capture->pixfmt = pix->pixelformat;
        capture->bytesperline = pix->bytesperline;
        capture->sizeimage = pix->sizeimage;
    }

    if (capture->pixfmt == V4L2_PIX_FMT_MJPEG && capture->width != 0U && capture->height != 0U) {
        capture->bytesperline = 0U;
        return 0; /* 每帧大小不同，以取帧时驱动给出的长度为准 */
    }

    min_line = min_bytesperline(capture->width, capture->pixfmt);
    if (min_line == 0U || capture->height == 0U) {
        fprintf(stderr,
                "v4l2_capture: unsupported format %ux%u fourcc=0x%08x\n",
                capture->width,
                capture->height,
                capture->pixfmt);
        errno = ENOTSUP;
        return -1;
    }

    if (capture->bytesperline == 0U) {
        capture->bytesperline = min_line;
    }
    capture->frame_size = layout_size(capture->bytesperline, capture->height, capture->pixfmt);
    if (capture->sizeimage == 0U) {
        capture->sizeimage = capture->frame_size;
    }
    if (capture->bytesperline < min_line || capture->sizeimage < capture->frame_size) {
        fprintf(stderr,
                "v4l2_capture: inconsistent format from driver: bytesperline=%u sizeimage=%zu, need %u and %zu\n",
                capture->bytesperline,
                capture->sizeimage,
                min_line,
                capture->frame_size);
        errno = EINVAL;
        return -1;
    }

    capture->stride_y = capture->bytesperline;
    capture->stride_uv = capture->pixfmt == V4L2_PIX_FMT_NV12 ? capture->bytesperline : 0U;
    return 0;
}

static int negotiate_format(V4L2Capture *capture, uint32_t width, uint32_t height, uint32_t pixfmt)
{
    struct v4l2_format format;

    memset(&format, 0, sizeof(format));
    format.type = capture->buffer_type;
    /* bytesperline 和 sizeimage 留 0，由驱动按硬件对齐要求填写 */
    if (is_mplane(capture)) {
        format.fmt.pix_mp.width = width;
        format.fmt.pix_mp.height = height;
        format.fmt.pix_mp.pixelformat = pixfmt;
        format.fmt.pix_mp.field = V4L2_FIELD_NONE;
        format.fmt.pix_mp.num_planes = 1U;
    } else {
        format.fmt.pix.width = width;
        format.fmt.pix.height = height;
        format.fmt.pix.pixelformat = pixfmt;
        format.fmt.pix.field = V4L2_FIELD_NONE;
    }

    if (xioctl(capture->fd, VIDIOC_S_FMT, &format) == 0) {
        return load_format(capture, &format);
    }
    if (errno != EBUSY) {
        perror("v4l2_capture: VIDIOC_S_FMT");
        return -1;
    }

    /* 设备正被使用、不能改格式时，如果当前格式正好符合要求就直接用 */
    memset(&format, 0, sizeof(format));
    format.type = capture->buffer_type;
    if (xioctl(capture->fd, VIDIOC_G_FMT, &format) != 0) {
        perror("v4l2_capture: VIDIOC_G_FMT");
        return -1;
    }
    if (load_format(capture, &format) != 0) {
        return -1;
    }
    if (capture->width != width || capture->height != height || capture->pixfmt != pixfmt) {
        fprintf(stderr,
                "v4l2_capture: device busy with %ux%u %s, need %ux%u %s\n",
                capture->width,
                capture->height,
                v4l2_capture_pixfmt_name(capture->pixfmt),
                width,
                height,
                v4l2_capture_pixfmt_name(pixfmt));
        errno = EBUSY;
        return -1;
    }
    return 0;
}

/* 设置帧率。很多 ISP 节点不支持，帧率由传感器模式决定，所以失败只提示，不算错误。 */
static void request_fps(V4L2Capture *capture, uint32_t fps)
{
    struct v4l2_streamparm parm;
    const struct v4l2_fract *actual = &parm.parm.capture.timeperframe;

    if (fps == 0U) {
        return;
    }

    memset(&parm, 0, sizeof(parm));
    parm.type = capture->buffer_type;
    parm.parm.capture.timeperframe.numerator = 1U;
    parm.parm.capture.timeperframe.denominator = fps;
    if (xioctl(capture->fd, VIDIOC_S_PARM, &parm) != 0) {
        printf("v4l2_capture: cannot set fps=%u (%s), using sensor default\n", fps, strerror(errno));
        return;
    }
    if (actual->numerator != 0U) {
        printf("v4l2_capture: fps requested=%u accepted=%.2f\n",
               fps,
               (double)actual->denominator / (double)actual->numerator);
    }
}

/* ---------- 缓冲管理 ---------- */

/* 准备 QUERYBUF/QBUF/DQBUF 的参数，多平面设备需要额外挂上 plane 数组 */
static void init_buffer(const V4L2Capture *capture, struct v4l2_buffer *buf, struct v4l2_plane *plane, uint32_t index)
{
    memset(buf, 0, sizeof(*buf));
    memset(plane, 0, sizeof(*plane));
    buf->type = capture->buffer_type;
    buf->memory = V4L2_MEMORY_MMAP;
    buf->index = index;
    if (is_mplane(capture)) {
        buf->m.planes = plane;
        buf->length = 1U;
    }
}

static int queue_buffer(V4L2Capture *capture, uint32_t index)
{
    struct v4l2_buffer buf;
    struct v4l2_plane plane;

    init_buffer(capture, &buf, &plane, index);
    if (xioctl(capture->fd, VIDIOC_QBUF, &buf) != 0) {
        perror("v4l2_capture: VIDIOC_QBUF");
        return -1;
    }
    return 0;
}

static int map_buffer(V4L2Capture *capture, uint32_t index)
{
    struct v4l2_buffer buf;
    struct v4l2_plane plane;
    size_t length;
    off_t offset;
    void *start;

    init_buffer(capture, &buf, &plane, index);
    if (xioctl(capture->fd, VIDIOC_QUERYBUF, &buf) != 0) {
        perror("v4l2_capture: VIDIOC_QUERYBUF");
        return -1;
    }

    length = is_mplane(capture) ? plane.length : buf.length;
    offset = (off_t)(is_mplane(capture) ? plane.m.mem_offset : buf.m.offset);
    if (length < capture->frame_size) {
        fprintf(stderr, "v4l2_capture: buffer too small: %zu < %zu\n", length, capture->frame_size);
        errno = EINVAL;
        return -1;
    }

    start = mmap(NULL, length, PROT_READ, MAP_SHARED, capture->fd, offset);
    if (start == MAP_FAILED) {
        perror("v4l2_capture: mmap");
        return -1;
    }
    capture->buffers[index].start = start;
    capture->buffers[index].length = length;
    return 0;
}

static int start_streaming(V4L2Capture *capture)
{
    struct v4l2_requestbuffers req;
    enum v4l2_buf_type type = capture->buffer_type;
    uint32_t i;

    memset(&req, 0, sizeof(req));
    req.count = V4L2_CAPTURE_REQUEST_BUFFERS;
    req.type = capture->buffer_type;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(capture->fd, VIDIOC_REQBUFS, &req) != 0) {
        perror("v4l2_capture: VIDIOC_REQBUFS");
        return -1;
    }
    /* 驱动可以多给或少给；至少 2 个，才能一个在用、一个在采 */
    if (req.count < 2U) {
        fprintf(stderr, "v4l2_capture: not enough buffers: %u\n", req.count);
        errno = ENOMEM;
        return -1;
    }
    capture->buffer_count = req.count < V4L2_CAPTURE_MAX_BUFFERS ? req.count : V4L2_CAPTURE_MAX_BUFFERS;

    for (i = 0U; i < capture->buffer_count; ++i) {
        if (map_buffer(capture, i) != 0 || queue_buffer(capture, i) != 0) {
            return -1;
        }
    }

    if (xioctl(capture->fd, VIDIOC_STREAMON, &type) != 0) {
        perror("v4l2_capture: VIDIOC_STREAMON");
        return -1;
    }
    capture->streaming = 1;
    return 0;
}

int v4l2_capture_open(V4L2Capture *capture,
                      const char *device,
                      uint32_t width,
                      uint32_t height,
                      uint32_t pixfmt,
                      uint32_t fps)
{
    int saved_errno;

    if (!capture || !device) {
        errno = EINVAL;
        return -1;
    }

    memset(capture, 0, sizeof(*capture));

    /*
     * O_NONBLOCK：等待统一由 poll 负责，DQBUF 不会卡住，超时才可靠。
     * O_CLOEXEC：避免 ffmpeg、arecord 等子进程继承摄像头，导致设备一直被占用。
     */
    capture->fd = open(device, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (capture->fd < 0) {
        fprintf(stderr, "v4l2_capture: open %s: %s\n", device, strerror(errno));
        return -1;
    }

    if (select_buffer_type(capture) != 0 || negotiate_format(capture, width, height, pixfmt) != 0) {
        goto fail;
    }
    request_fps(capture, fps);
    if (start_streaming(capture) != 0) {
        goto fail;
    }

    printf("v4l2_capture: %s %ux%u %s bytesperline=%u sizeimage=%zu buffers=%u %s\n",
           device,
           capture->width,
           capture->height,
           v4l2_capture_pixfmt_name(capture->pixfmt),
           capture->bytesperline,
           capture->sizeimage,
           capture->buffer_count,
           is_mplane(capture) ? "mplane" : "single-plane");
    return 0;

fail:
    saved_errno = errno; /* 关闭过程可能改掉 errno，先保存真正的失败原因 */
    v4l2_capture_close(capture);
    errno = saved_errno;
    return -1;
}

/* ---------- 取帧和还帧 ---------- */

/* 返回 0 表示可以取帧。被信号打断时返回 -1/EINTR，让上层有机会响应 Ctrl+C。 */
static int wait_readable(const V4L2Capture *capture, uint64_t deadline_ns)
{
    struct pollfd pfd = {.fd = capture->fd, .events = POLLIN};
    int timeout_ms = -1;
    int rc;

    if (deadline_ns != 0U) {
        const uint64_t now = now_ns();

        /* 向上取整，避免剩余不足 1 ms 时空转 */
        timeout_ms = now >= deadline_ns ? 0 : (int)((deadline_ns - now + 999999ULL) / 1000000ULL);
    }

    rc = poll(&pfd, 1, timeout_ms);
    if (rc < 0) {
        if (errno != EINTR) {
            perror("v4l2_capture: poll");
        }
        return -1;
    }
    if (rc == 0) {
        fprintf(stderr, "v4l2_capture: timed out waiting for a frame\n");
        errno = ETIMEDOUT;
        return -1;
    }
    if (!(pfd.revents & POLLIN)) {
        fprintf(stderr, "v4l2_capture: device error, revents=0x%x\n", (unsigned)pfd.revents);
        errno = EIO;
        return -1;
    }
    return 0;
}

static void track_sequence(V4L2Capture *capture, uint32_t sequence)
{
    if (capture->has_last_sequence) {
        /* 无符号减法，序号回绕时也正确；间隔过大视为驱动重新计数 */
        const uint32_t gap = sequence - capture->last_sequence;

        if (gap > 1U && gap < 0x80000000U) {
            capture->stats.dropped += gap - 1U;
        }
    }
    capture->last_sequence = sequence;
    capture->has_last_sequence = 1;
}

static uint64_t buffer_timestamp_ns(const struct v4l2_buffer *buf)
{
    const uint64_t ns =
        ((uint64_t)buf->timestamp.tv_sec * 1000000000ULL) + ((uint64_t)buf->timestamp.tv_usec * 1000ULL);

    if ((buf->flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) == V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC && ns != 0U) {
        return ns;
    }
    return now_ns(); /* 驱动没有提供单调时钟的时间戳，用取到帧的时间代替 */
}

int v4l2_capture_dequeue(V4L2Capture *capture, V4L2CaptureFrame *frame, int timeout_ms)
{
    uint64_t deadline_ns;

    if (!capture || capture->fd < 0 || !capture->streaming || !frame) {
        errno = EINVAL;
        return -1;
    }

    /* 用截止时间而不是每次重新计时，连续坏帧也不会让等待超过 timeout_ms */
    deadline_ns = timeout_ms < 0 ? 0U : now_ns() + ((uint64_t)timeout_ms * 1000000ULL);

    for (;;) {
        struct v4l2_buffer buf;
        struct v4l2_plane plane;
        size_t offset;
        size_t used;

        if (wait_readable(capture, deadline_ns) != 0) {
            return -1;
        }

        init_buffer(capture, &buf, &plane, 0U);
        if (xioctl(capture->fd, VIDIOC_DQBUF, &buf) != 0) {
            if (errno == EAGAIN) {
                continue;
            }
            perror("v4l2_capture: VIDIOC_DQBUF");
            return -1;
        }
        if (buf.index >= capture->buffer_count) {
            fprintf(stderr, "v4l2_capture: invalid buffer index %u\n", buf.index);
            errno = EIO;
            return -1;
        }
        track_sequence(capture, buf.sequence);

        /* 多平面设备的 bytesused 包含 data_offset 这段头部 */
        offset = is_mplane(capture) ? plane.data_offset : 0U;
        used = is_mplane(capture) ? plane.bytesused : buf.bytesused;
        if (used == 0U && capture->frame_size != 0U) {
            used = capture->buffers[buf.index].length; /* 有的驱动不填 bytesused */
        }

        if ((buf.flags & V4L2_BUF_FLAG_ERROR) || used > capture->buffers[buf.index].length ||
            used <= offset || used < offset + capture->frame_size) {
            /* 坏帧或残帧：编码出来会花屏，归还后等下一帧 */
            capture->stats.corrupt++;
            if (queue_buffer(capture, buf.index) != 0) {
                return -1;
            }
            continue;
        }

        capture->stats.frames++;
        frame->data = (const uint8_t *)capture->buffers[buf.index].start + offset;
        frame->size = capture->frame_size != 0U ? capture->frame_size : used - offset;
        frame->index = buf.index;
        frame->sequence = buf.sequence;
        frame->timestamp_ns = buffer_timestamp_ns(&buf);
        return 0;
    }
}

int v4l2_capture_requeue(V4L2Capture *capture, const V4L2CaptureFrame *frame)
{
    if (!capture || capture->fd < 0 || !capture->streaming || !frame || frame->index >= capture->buffer_count) {
        errno = EINVAL;
        return -1;
    }
    return queue_buffer(capture, frame->index);
}

void v4l2_capture_close(V4L2Capture *capture)
{
    uint32_t i;

    if (!capture || capture->fd < 0) {
        return;
    }

    if (capture->streaming) {
        enum v4l2_buf_type type = capture->buffer_type;

        if (xioctl(capture->fd, VIDIOC_STREAMOFF, &type) != 0) {
            perror("v4l2_capture: VIDIOC_STREAMOFF");
        }
        capture->streaming = 0;
        printf("v4l2_capture: closed, frames=%llu dropped_by_driver=%llu corrupt=%llu\n",
               (unsigned long long)capture->stats.frames,
               (unsigned long long)capture->stats.dropped,
               (unsigned long long)capture->stats.corrupt);
    }

    for (i = 0U; i < capture->buffer_count; ++i) {
        if (capture->buffers[i].start) {
            munmap(capture->buffers[i].start, capture->buffers[i].length);
            capture->buffers[i].start = NULL;
            capture->buffers[i].length = 0U;
        }
    }
    capture->buffer_count = 0U;

    close(capture->fd);
    capture->fd = -1;
}
