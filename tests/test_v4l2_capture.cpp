// 采集模块单元测试：用 -Wl,--wrap 把系统调用换成一个假的摄像头驱动，
// 在普通 Linux 上就能覆盖正常取帧、坏帧、丢帧、超时和各步骤失败的情况。
// 不能代替板端测试：真实驱动的格式对齐、时序和性能仍需在开发板上验证。

#include "nodes/VideoSourceNode.hpp"

extern "C" {
#include "min_demo/mjpeg_decoder.h"
}

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <poll.h>
#include <set>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <vector>

#include <jpeglib.h>

namespace {

constexpr int kFakeFd = 1000;

struct Event {
    enum Kind { Frame, Timeout, Interrupted, DeviceError, SpuriousWakeup } kind = Frame;
    std::uint32_t sequence = 0;
    std::uint32_t flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
    std::int64_t bytesused = -1;  // -1 表示一整帧
    std::uint32_t data_offset = 0;
    std::uint64_t timestamp_us = 1000000;
    std::vector<unsigned char> data;  // 不为空时作为这一帧的内容，用于 MJPEG
};

struct FakeDriver {
    // 可配置的行为
    std::uint32_t caps = V4L2_CAP_VIDEO_CAPTURE_MPLANE | V4L2_CAP_STREAMING;
    std::uint32_t stride = 0;      // 0 表示没有行填充
    std::uint32_t tail_padding = 0;
    std::uint32_t planes = 1;
    std::uint32_t buffers = 4;
    std::uint32_t extra_length = 0;
    bool busy = false;             // S_FMT 返回 EBUSY
    std::uint32_t active_width = 1920;
    unsigned long fail_request = 0;  // 指定的 ioctl 返回 EIO
    int fail_after = 0;              // 先成功几次再失败
    int fail_mmap_at = -1;
    std::deque<Event> events;

    // 运行状态
    bool opened = false;
    int open_flags = 0;
    bool streaming = false;
    std::uint32_t width = 0, height = 0, pixfmt = 0, sizeimage = 0;
    std::vector<std::vector<unsigned char>> memory;
    std::deque<std::uint32_t> queued;
    std::set<void *> mapped;
    int mmap_calls = 0;
    int polls = 0;
    int last_poll_timeout = 0;

    bool mplane() const { return (caps & V4L2_CAP_VIDEO_CAPTURE_MPLANE) != 0U; }
};

FakeDriver g_driver;
int g_checks = 0;
int g_failures = 0;

#define CHECK(condition)                                                            \
    do {                                                                            \
        ++g_checks;                                                                 \
        if (!(condition)) {                                                         \
            ++g_failures;                                                           \
            std::printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);        \
        }                                                                           \
    } while (0)

int fail(int error)
{
    errno = error;
    return -1;
}

void fillFormat(v4l2_format *format)
{
    FakeDriver &d = g_driver;
    const std::uint32_t line = d.pixfmt == V4L2_PIX_FMT_YUYV ? d.width * 2U : d.width;
    const std::uint32_t stride = d.stride ? d.stride : line;
    d.sizeimage = stride * d.height + (d.pixfmt == V4L2_PIX_FMT_NV12 ? stride * d.height / 2U : 0U) + d.tail_padding;
    if (d.mplane()) {
        format->fmt.pix_mp.width = d.width;
        format->fmt.pix_mp.height = d.height;
        format->fmt.pix_mp.pixelformat = d.pixfmt;
        format->fmt.pix_mp.num_planes = static_cast<__u8>(d.planes);
        format->fmt.pix_mp.plane_fmt[0].bytesperline = stride;
        format->fmt.pix_mp.plane_fmt[0].sizeimage = d.sizeimage;
    } else {
        format->fmt.pix.width = d.width;
        format->fmt.pix.height = d.height;
        format->fmt.pix.pixelformat = d.pixfmt;
        format->fmt.pix.bytesperline = stride;
        format->fmt.pix.sizeimage = d.sizeimage;
    }
}

int fakeIoctl(unsigned long request, void *arg)
{
    FakeDriver &d = g_driver;
    if (request == d.fail_request && d.fail_after-- <= 0) {
        return fail(EIO);
    }

    switch (request) {
    case VIDIOC_QUERYCAP: {
        auto *cap = static_cast<v4l2_capability *>(arg);
        cap->capabilities = V4L2_CAP_DEVICE_CAPS | V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
        cap->device_caps = d.caps;
        return 0;
    }
    case VIDIOC_S_FMT: {
        auto *format = static_cast<v4l2_format *>(arg);
        if (d.busy) {
            return fail(EBUSY);
        }
        d.width = d.mplane() ? format->fmt.pix_mp.width : format->fmt.pix.width;
        d.height = d.mplane() ? format->fmt.pix_mp.height : format->fmt.pix.height;
        d.pixfmt = d.mplane() ? format->fmt.pix_mp.pixelformat : format->fmt.pix.pixelformat;
        fillFormat(format);
        return 0;
    }
    case VIDIOC_G_FMT:
        d.width = d.active_width;
        d.height = 1080;
        d.pixfmt = V4L2_PIX_FMT_NV12;
        fillFormat(static_cast<v4l2_format *>(arg));
        return 0;
    case VIDIOC_S_PARM:
        return fail(ENOTTY);  // RKISP 一类的节点不支持设置帧率
    case VIDIOC_REQBUFS: {
        auto *req = static_cast<v4l2_requestbuffers *>(arg);
        req->count = d.buffers;
        d.memory.assign(d.buffers, std::vector<unsigned char>(d.sizeimage + d.extra_length));
        return 0;
    }
    case VIDIOC_QUERYBUF: {
        auto *buf = static_cast<v4l2_buffer *>(arg);
        const auto length = static_cast<__u32>(d.memory.at(buf->index).size());
        if (d.mplane()) {
            buf->m.planes[0].length = length;
            buf->m.planes[0].m.mem_offset = buf->index;
        } else {
            buf->length = length;
            buf->m.offset = buf->index;
        }
        return 0;
    }
    case VIDIOC_QBUF:
        d.queued.push_back(static_cast<v4l2_buffer *>(arg)->index);
        return 0;
    case VIDIOC_DQBUF: {
        auto *buf = static_cast<v4l2_buffer *>(arg);
        if (d.events.empty() || d.events.front().kind != Event::Frame || d.queued.empty()) {
            if (!d.events.empty() && d.events.front().kind == Event::SpuriousWakeup) {
                d.events.pop_front();
            }
            return fail(EAGAIN);
        }
        const Event event = d.events.front();
        d.events.pop_front();
        buf->index = d.queued.front();
        d.queued.pop_front();
        buf->flags = event.flags;
        buf->sequence = event.sequence;
        buf->timestamp.tv_sec = static_cast<time_t>(event.timestamp_us / 1000000U);
        buf->timestamp.tv_usec = static_cast<suseconds_t>(event.timestamp_us % 1000000U);
        const auto used = static_cast<__u32>(event.bytesused < 0 ? d.sizeimage + event.data_offset : event.bytesused);
        if (d.mplane()) {
            buf->m.planes[0].bytesused = used;
            buf->m.planes[0].data_offset = event.data_offset;
        } else {
            buf->bytesused = used;
        }
        auto &memory = d.memory.at(buf->index);
        memory.assign(memory.size(), 0xEE);
        std::memset(memory.data() + event.data_offset, static_cast<int>(event.sequence & 0x7F),
                    memory.size() - event.data_offset);
        if (!event.data.empty()) {
            std::copy(event.data.begin(), event.data.end(), memory.begin() + event.data_offset);
        }
        return 0;
    }
    case VIDIOC_STREAMON:
        d.streaming = true;
        return 0;
    case VIDIOC_STREAMOFF:
        d.streaming = false;
        d.queued.clear();
        return 0;
    default:
        return fail(ENOTTY);
    }
}

}  // namespace

extern "C" {

int __real_open(const char *path, int flags, ...);
int __real_close(int fd);
int __real_ioctl(int fd, unsigned long request, ...);
int __real_poll(struct pollfd *fds, nfds_t count, int timeout);
void *__real_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset);
int __real_munmap(void *addr, size_t length);

int __wrap_open(const char *path, int flags, ...)
{
    if (std::strcmp(path, "/dev/fake-camera") != 0) {
        return __real_open(path, flags, 0);
    }
    g_driver.opened = true;
    g_driver.open_flags = flags;
    return kFakeFd;
}

int __wrap_close(int fd)
{
    if (fd != kFakeFd) {
        return __real_close(fd);
    }
    g_driver.opened = false;
    return 0;
}

int __wrap_ioctl(int fd, unsigned long request, ...)
{
    va_list args;
    va_start(args, request);
    void *arg = va_arg(args, void *);
    va_end(args);
    return fd == kFakeFd ? fakeIoctl(request, arg) : __real_ioctl(fd, request, arg);
}

int __wrap_poll(struct pollfd *fds, nfds_t count, int timeout)
{
    if (count != 1 || fds[0].fd != kFakeFd) {
        return __real_poll(fds, count, timeout);
    }
    FakeDriver &d = g_driver;
    ++d.polls;
    d.last_poll_timeout = timeout;
    if (d.events.empty()) {
        return 0;
    }
    switch (d.events.front().kind) {
    case Event::Timeout:
        d.events.pop_front();
        return 0;
    case Event::Interrupted:
        d.events.pop_front();
        return fail(EINTR);
    case Event::DeviceError:
        fds[0].revents = POLLERR;
        return 1;
    default:
        fds[0].revents = POLLIN;
        return 1;
    }
}

// 开启 _FORTIFY_SOURCE 时，glibc 可能把 poll 换成带检查的版本
int __wrap___poll_chk(struct pollfd *fds, nfds_t count, int timeout, size_t)
{
    return __wrap_poll(fds, count, timeout);
}

void *__wrap_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset)
{
    if (fd != kFakeFd) {
        return __real_mmap(addr, length, prot, flags, fd, offset);
    }
    if (g_driver.mmap_calls++ == g_driver.fail_mmap_at) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    void *memory = g_driver.memory.at(static_cast<std::size_t>(offset)).data();
    g_driver.mapped.insert(memory);
    return memory;
}

int __wrap_munmap(void *addr, size_t length)
{
    return g_driver.mapped.erase(addr) != 0U ? 0 : __real_munmap(addr, length);
}

}  // extern "C"

namespace {

Event frame(std::uint32_t sequence)
{
    Event event;
    event.sequence = sequence;
    event.timestamp_us = 1000000U + sequence * 33333U;
    return event;
}

Event special(Event::Kind kind)
{
    Event event;
    event.kind = kind;
    return event;
}

int openCapture(V4L2Capture &capture, std::uint32_t pixfmt = V4L2_PIX_FMT_NV12)
{
    return v4l2_capture_open(&capture, "/dev/fake-camera", 1920, 1080, pixfmt, 30);
}

// 取帧失败时返回 -1，让测试报告失败而不是崩溃
int byteAt(const void *data, std::size_t offset)
{
    return data ? static_cast<const unsigned char *>(data)[offset] : -1;
}

bool allReleased()
{
    return !g_driver.opened && !g_driver.streaming && g_driver.mapped.empty();
}

void testMplaneNv12WithPadding()
{
    g_driver.stride = 2048;
    g_driver.tail_padding = 4096;
    g_driver.events = {frame(0)};
    V4L2Capture capture;
    CHECK(openCapture(capture) == 0);
    CHECK(capture.width == 1920 && capture.height == 1080 && capture.pixfmt == V4L2_PIX_FMT_NV12);
    CHECK(capture.stride_y == 2048 && capture.stride_uv == 2048);
    CHECK(capture.frame_size == 2048U * 1080U * 3U / 2U);
    CHECK(capture.sizeimage == capture.frame_size + 4096U);
    CHECK(capture.buffer_count == 4 && g_driver.queued.size() == 4);
    CHECK((g_driver.open_flags & O_NONBLOCK) && (g_driver.open_flags & O_CLOEXEC));

    V4L2CaptureFrame got{};
    CHECK(v4l2_capture_dequeue(&capture, &got, 100) == 0);
    CHECK(got.size == capture.frame_size && got.timestamp_ns == 1000000000ULL);
    CHECK(g_driver.queued.size() == 3);
    CHECK(v4l2_capture_requeue(&capture, &got) == 0);
    CHECK(g_driver.queued.size() == 4);
    v4l2_capture_close(&capture);
    CHECK(allReleased());
    v4l2_capture_close(&capture);  // 重复关闭应当无害
    CHECK(capture.fd == -1);
}

void testSinglePlaneYuyv()
{
    g_driver.caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
    g_driver.events = {frame(5)};
    V4L2Capture capture;
    CHECK(openCapture(capture, V4L2_PIX_FMT_YUYV) == 0);
    CHECK(capture.bytesperline == 3840 && capture.stride_uv == 0);
    CHECK(capture.frame_size == 1920U * 1080U * 2U);
    V4L2CaptureFrame got{};
    CHECK(v4l2_capture_dequeue(&capture, &got, 100) == 0);
    CHECK(got.sequence == 5 && byteAt(got.data, got.size - 1) == 5);
    v4l2_capture_close(&capture);
    CHECK(allReleased());
}

void testBadFramesAreSkippedAndReturned()
{
    Event flagged = frame(0);
    flagged.flags |= V4L2_BUF_FLAG_ERROR;
    Event truncated = frame(1);
    truncated.bytesused = 1000;
    Event oversized = frame(2);
    oversized.bytesused = 100000000;
    Event unset = frame(3);
    unset.bytesused = 0;  // 驱动没填长度，按整帧处理
    g_driver.events = {flagged, truncated, oversized, unset};
    V4L2Capture capture;
    CHECK(openCapture(capture) == 0);
    V4L2CaptureFrame got{};
    CHECK(v4l2_capture_dequeue(&capture, &got, 100) == 0);
    CHECK(got.sequence == 3);
    CHECK(capture.stats.corrupt == 3 && capture.stats.frames == 1 && capture.stats.dropped == 0);
    CHECK(g_driver.queued.size() == 3);  // 三个坏帧都已归还，只有这一帧在外面
    v4l2_capture_close(&capture);
}

void testDataOffset()
{
    g_driver.extra_length = 64;
    Event good = frame(9);
    good.data_offset = 64;
    Event truncated = frame(8);
    truncated.data_offset = 64;
    truncated.bytesused = 1920 * 1080 * 3 / 2;  // 扣掉头部后不够一帧
    g_driver.events = {truncated, good};
    V4L2Capture capture;
    CHECK(openCapture(capture) == 0);
    V4L2CaptureFrame got{};
    CHECK(v4l2_capture_dequeue(&capture, &got, 100) == 0);
    CHECK(got.sequence == 9 && capture.stats.corrupt == 1);
    CHECK(byteAt(got.data, 0) == 9);
    v4l2_capture_close(&capture);
}

void testDroppedFrameCount()
{
    g_driver.events = {frame(0xFFFFFFFEU), frame(0xFFFFFFFFU), frame(2), frame(3), frame(0), frame(1)};
    V4L2Capture capture;
    CHECK(openCapture(capture) == 0);
    for (int i = 0; i < 6; ++i) {
        V4L2CaptureFrame got{};
        CHECK(v4l2_capture_dequeue(&capture, &got, 100) == 0);
        CHECK(v4l2_capture_requeue(&capture, &got) == 0);
    }
    // 序号回绕处少了 0 和 1 两帧；3 之后回到 0 是重新计数，不算丢帧
    CHECK(capture.stats.dropped == 2 && capture.stats.frames == 6);
    v4l2_capture_close(&capture);
}

void testWaitErrors()
{
    g_driver.events = {special(Event::Timeout), special(Event::Interrupted), special(Event::SpuriousWakeup), frame(0),
                       special(Event::DeviceError)};
    V4L2Capture capture;
    CHECK(openCapture(capture) == 0);
    V4L2CaptureFrame got{};
    CHECK(v4l2_capture_dequeue(&capture, &got, 100) == -1 && errno == ETIMEDOUT);
    CHECK(v4l2_capture_dequeue(&capture, &got, 100) == -1 && errno == EINTR);
    CHECK(v4l2_capture_dequeue(&capture, &got, 100) == 0);  // 虚假唤醒后继续等
    CHECK(v4l2_capture_dequeue(&capture, &got, 100) == -1 && errno == EIO);
    CHECK(v4l2_capture_dequeue(&capture, &got, -1) == -1 && g_driver.last_poll_timeout == -1);

    got.index = 99;
    CHECK(v4l2_capture_requeue(&capture, &got) == -1 && errno == EINVAL);
    v4l2_capture_close(&capture);
    CHECK(v4l2_capture_dequeue(&capture, &got, 100) == -1 && errno == EINVAL);
}

void testBusyDevice()
{
    g_driver.busy = true;
    V4L2Capture capture;
    CHECK(openCapture(capture) == 0);  // 当前格式正好相同，可以直接用
    v4l2_capture_close(&capture);
    g_driver.active_width = 1280;
    CHECK(openCapture(capture) == -1 && errno == EBUSY);
    CHECK(allReleased() && capture.fd == -1);
}

void testUnsupportedDevices()
{
    V4L2Capture capture;
    g_driver.caps = V4L2_CAP_VIDEO_OUTPUT | V4L2_CAP_STREAMING;
    CHECK(openCapture(capture) == -1 && errno == ENOTSUP && allReleased());
    g_driver.caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_READWRITE;
    CHECK(openCapture(capture) == -1 && errno == ENOTSUP && allReleased());
    g_driver = FakeDriver();
    g_driver.planes = 2;
    CHECK(openCapture(capture) == -1 && errno == ENOTSUP && allReleased());
    g_driver = FakeDriver();
    g_driver.stride = 1000;  // 小于一行所需
    CHECK(openCapture(capture) == -1 && errno == EINVAL && allReleased());
    g_driver = FakeDriver();
    CHECK(openCapture(capture, V4L2_PIX_FMT_H264) == -1 && errno == ENOTSUP && allReleased());
    g_driver.buffers = 1;
    CHECK(openCapture(capture) == -1 && errno == ENOMEM && allReleased());
    CHECK(v4l2_capture_open(&capture, "/dev/no-such-camera", 1920, 1080, V4L2_PIX_FMT_NV12, 30) == -1);
    CHECK(errno == ENOENT && capture.fd == -1);
}

void testMoreBuffersThanSupported()
{
    g_driver.buffers = 32;
    V4L2Capture capture;
    CHECK(openCapture(capture) == 0);
    CHECK(capture.buffer_count == V4L2_CAPTURE_MAX_BUFFERS && g_driver.queued.size() == V4L2_CAPTURE_MAX_BUFFERS);
    v4l2_capture_close(&capture);
    CHECK(allReleased());
}

void testOpenFailureReleasesEverything()
{
    const unsigned long requests[] = {VIDIOC_QUERYCAP, VIDIOC_S_FMT, VIDIOC_REQBUFS, VIDIOC_QUERYBUF, VIDIOC_QBUF,
                                      VIDIOC_STREAMON};
    for (const unsigned long request : requests) {
        for (int after = 0; after < 3; ++after) {
            if (after > 0 && request != VIDIOC_QUERYBUF && request != VIDIOC_QBUF) {
                continue;  // 只有这两个会对每个缓冲各调用一次
            }
            g_driver = FakeDriver();
            g_driver.fail_request = request;
            g_driver.fail_after = after;
            V4L2Capture capture;
            CHECK(openCapture(capture) == -1 && errno == EIO);
            CHECK(allReleased() && capture.fd == -1);
        }
    }
    for (int at = 0; at < 4; ++at) {
        g_driver = FakeDriver();
        g_driver.fail_mmap_at = at;
        V4L2Capture capture;
        CHECK(openCapture(capture) == -1 && errno == ENOMEM);
        CHECK(allReleased());
    }
}

void testVideoSourceNode()
{
    Event repeated = frame(3);
    repeated.timestamp_us = frame(1).timestamp_us;  // 时间戳倒退
    g_driver.events = {frame(0), frame(1), repeated, frame(4), special(Event::Interrupted)};

    DemoPipelineConfig config{};
    std::snprintf(config.capture_device, sizeof(config.capture_device), "/dev/fake-camera");
    config.width = 1920;
    config.height = 1080;
    config.fps = 30;
    config.pixfmt = V4L2_PIX_FMT_NV12;
    config.capture_timeout_ms = 100;

    nodes::VideoSourceNode source;
    media::MediaFrame got;
    CHECK(!source.read(got));  // 未打开
    CHECK(source.open(config));
    const std::int64_t expected_pts[] = {0, 33, 34, 133};
    const std::int64_t expected_us[] = {0, 33333, 34333, 133332};
    std::int64_t first_us = 0;
    const int expected_fill[] = {0, 1, 3, 4};
    for (std::size_t i = 0; i < 4; ++i) {
        CHECK(source.read(got));
        CHECK(got.seq == i && got.pts_ms == expected_pts[i]);
        first_us = i == 0 ? got.time_us : first_us;
        CHECK(got.time_us - first_us == expected_us[i]);
        CHECK(got.size == 1920U * 1080U * 3U / 2U && got.stride_y == 1920);
        CHECK(byteAt(got.data, got.size - 1) == expected_fill[i]);
        CHECK(g_driver.queued.size() == 4);  // 每次读完立即归还
    }
    CHECK(source.capture().stats.dropped == 1);
    CHECK(!source.read(got) && errno == EINTR);
    source.close();
    CHECK(allReleased());

    g_driver.events = {frame(0)};
    CHECK(source.open(config) && source.read(got) && got.seq == 0 && got.pts_ms == 0);  // 可以重新打开

    // 直接读到调用方的内存
    std::vector<std::uint8_t> target(source.format().size + 1U, 0x55);
    g_driver.events = {frame(7)};
    CHECK(source.read(got, target.data()) && got.data == target.data() && got.size == source.format().size);
    CHECK(!got.limited_range);  // NV12 摄像头的亮度范围还不清楚，保持 0～255 的标记
    CHECK(target[0] == 7 && target[got.size - 1U] == 7 && target.back() == 0x55 && g_driver.queued.size() == 4);
}

// 生成一帧 JPEG：上半部分亮度为 y1，下半部分为 y2。stripes 让 U、V 逐行互换。
enum Sampling { k422, k420, k422Tall, k444 };  // k422Tall 是 4:2:2 的另一种写法：亮度 2x2、色度 1x2
std::vector<unsigned char> makeJpeg(unsigned width, unsigned height, Sampling sampling, int y1, int y2, int u, int v,
                                    bool stripes = false)
{
    jpeg_compress_struct info{};
    jpeg_error_mgr error;
    unsigned char *data = nullptr;
    unsigned long size = 0;
    info.err = jpeg_std_error(&error);
    jpeg_create_compress(&info);
    jpeg_mem_dest(&info, &data, &size);
    info.image_width = width;
    info.image_height = height;
    info.input_components = 3;
    info.in_color_space = JCS_YCbCr;
    jpeg_set_defaults(&info);
    jpeg_set_quality(&info, 95, TRUE);
    info.comp_info[0].h_samp_factor = sampling == k444 ? 1 : 2;
    info.comp_info[0].v_samp_factor = sampling == k420 || sampling == k422Tall ? 2 : 1;
    info.comp_info[1].v_samp_factor = info.comp_info[2].v_samp_factor = sampling == k422Tall ? 2 : 1;
    jpeg_start_compress(&info, TRUE);
    std::vector<unsigned char> row(width * 3U);
    while (info.next_scanline < height) {
        const bool swap = stripes && info.next_scanline % 2U != 0U;
        for (unsigned x = 0; x < width; ++x) {
            row[x * 3U] = static_cast<unsigned char>(info.next_scanline < height / 2U ? y1 : y2);
            row[x * 3U + 1U] = static_cast<unsigned char>(swap ? v : u);
            row[x * 3U + 2U] = static_cast<unsigned char>(swap ? u : v);
        }
        JSAMPROW rows[1] = {row.data()};
        jpeg_write_scanlines(&info, rows, 1);
    }
    jpeg_finish_compress(&info);
    jpeg_destroy_compress(&info);
    std::vector<unsigned char> result(data, data + size);
    std::free(data);
    return result;
}

// 去掉霍夫曼表。很多 USB 摄像头为了省带宽不发送标准表。
std::vector<unsigned char> withoutHuffmanTables(const std::vector<unsigned char> &jpeg)
{
    std::vector<unsigned char> result(jpeg.begin(), jpeg.begin() + 2);
    std::size_t i = 2;
    while (jpeg[i + 1] != 0xDA) {  // 0xDA 之后是图像数据
        const std::size_t length = 2U + jpeg[i + 2] * 256U + jpeg[i + 3];
        if (jpeg[i + 1] != 0xC4) {
            result.insert(result.end(), jpeg.begin() + static_cast<std::ptrdiff_t>(i),
                          jpeg.begin() + static_cast<std::ptrdiff_t>(i + length));
        }
        i += length;
    }
    result.insert(result.end(), jpeg.begin() + static_cast<std::ptrdiff_t>(i), jpeg.end());
    return result;
}

bool near(int value, int expected)
{
    return std::abs(value - expected) <= 2;
}

int decode(const std::vector<unsigned char> &jpeg, unsigned width, unsigned height, std::vector<unsigned char> &nv12)
{
    nv12.assign(static_cast<std::size_t>(width) * height * 3U / 2U + 16U, 0xAB);
    return mjpeg_decode_nv12(jpeg.data(), jpeg.size(), width, height, nv12.data());
}

void testMjpegDecoder()
{
    std::vector<unsigned char> nv12;

    // 数值从 0~255 换算到 16~235 / 16~240，上下、U 和 V 都不能弄反。
    // 640x360 的高不是 16 的倍数，650x370 的宽高都不是。
    const unsigned sizes[][2] = {{1280, 720}, {640, 360}, {650, 370}, {2, 2}};
    for (const auto &size : sizes) {
        const std::size_t w = size[0];
        const std::size_t h = size[1];
        const int bottom = h == 2U ? 255 : 0;
        const int bottom_luma = h == 2U ? 235 : 16;
        for (const Sampling sampling : {k422, k420, k422Tall}) {
            CHECK(decode(makeJpeg(size[0], size[1], sampling, 255, bottom, 64, 192), size[0], size[1], nv12) == 0);
            CHECK(near(nv12[0], 235) && near(nv12[w - 1U], 235));
            CHECK(near(nv12[w * (h - 1U)], bottom_luma) && near(nv12[w * h - 1U], bottom_luma));
            CHECK(near(nv12[w * h], 72) && near(nv12[w * h + 1U], 184));
            CHECK(near(nv12[w * h * 3U / 2U - 2U], 72) && near(nv12[w * h * 3U / 2U - 1U], 184));
            CHECK(std::all_of(nv12.end() - 16, nv12.end(), [](unsigned char c) { return c == 0xAB; }));  // 没有越界
        }
    }

    // 4:2:2 每行都有色度，要取上下两行的平均，不能只用其中一行
    for (const Sampling sampling : {k422, k422Tall}) {
        CHECK(decode(makeJpeg(640, 360, sampling, 128, 128, 64, 192, true), 640, 360, nv12) == 0);
        CHECK(near(nv12[640U * 360U], 128) && near(nv12[640U * 360U + 1U], 128));
    }

    const std::vector<unsigned char> good = makeJpeg(1280, 720, k422, 200, 50, 128, 128);
    const std::vector<unsigned char> stripped = withoutHuffmanTables(good);
    CHECK(stripped.size() < good.size() && decode(stripped, 1280, 720, nv12) == 0 && near(nv12[0], 188));

    // 图像后面有多余的字节不影响
    std::vector<unsigned char> padded = good;
    padded.resize(good.size() + 1000U);
    CHECK(decode(padded, 1280, 720, nv12) == 0);
    // 标记之间有多余的字节也不影响
    padded = good;
    const unsigned char junk[] = {1, 2, 3};
    padded.insert(padded.begin() + 4 + good[4] * 256 + good[5], junk, junk + 3);
    CHECK(decode(padded, 1280, 720, nv12) == 0 && near(nv12[0], 188));

    // 损坏的帧：截断、开头不对、尺寸不符
    std::vector<unsigned char> broken(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(good.size() * 2U / 3U));
    CHECK(decode(broken, 1280, 720, nv12) != 0 && errno == EIO);
    broken.assign(good.begin(), good.begin() + 100);
    CHECK(decode(broken, 1280, 720, nv12) != 0 && errno == EIO);
    CHECK(decode(std::vector<unsigned char>(5000, 0x55), 1280, 720, nv12) != 0 && errno == EIO);
    CHECK(decode(good, 640, 360, nv12) != 0 && errno == EIO);
    CHECK(decode(makeJpeg(640, 720, k422, 200, 50, 128, 128), 1280, 720, nv12) != 0 && errno == EIO);

    // 不支持的采样格式和参数
    CHECK(decode(makeJpeg(64, 64, k444, 100, 100, 128, 128), 64, 64, nv12) != 0 && errno == ENOTSUP);
    CHECK(mjpeg_decode_nv12(good.data(), 0, 1280, 720, nv12.data()) != 0 && errno == EINVAL);
    CHECK(mjpeg_decode_nv12(good.data(), good.size(), 1279, 720, nv12.data()) != 0 && errno == EINVAL);
}

Event jpegFrame(std::uint32_t sequence, const std::vector<unsigned char> &jpeg)
{
    Event event = frame(sequence);
    event.data = jpeg;
    event.bytesused = static_cast<std::int64_t>(jpeg.size());
    return event;
}

void testMjpegSource()
{
    DemoPipelineConfig config{};
    std::snprintf(config.capture_device, sizeof(config.capture_device), "/dev/fake-camera");
    config.width = 1280;
    config.height = 720;
    config.fps = 30;
    config.pixfmt = v4l2_capture_parse_pixfmt("MJPEG");
    config.capture_timeout_ms = 100;
    CHECK(config.pixfmt == V4L2_PIX_FMT_MJPEG && std::string(v4l2_capture_pixfmt_name(config.pixfmt)) == "MJPEG");

    const std::vector<unsigned char> white = makeJpeg(1280, 720, k422, 255, 255, 128, 128);
    const std::vector<unsigned char> black = makeJpeg(1280, 720, k422, 0, 0, 128, 128);
    const std::vector<unsigned char> broken(white.begin(), white.begin() + 700);
    Event empty = jpegFrame(3, white);
    empty.bytesused = 0;

    // 坏帧和空帧跳过，时间戳仍取自驱动
    g_driver.caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
    g_driver.events = {jpegFrame(0, broken), jpegFrame(1, white), jpegFrame(2, broken), empty, jpegFrame(4, black)};
    nodes::VideoSourceNode source;
    media::MediaFrame got;
    CHECK(source.open(config));
    CHECK(source.capture().pixfmt == V4L2_PIX_FMT_MJPEG && source.capture().frame_size == 0U);
    CHECK(source.format().format == V4L2_PIX_FMT_NV12 && source.format().stride_y == 1280U &&
          source.format().stride_uv == 1280U && source.format().size == 1280U * 720U * 3U / 2U);
    CHECK(source.read(got) && got.seq == 0U && got.pts_ms == 0 && near(byteAt(got.data, 1000), 235));
    CHECK(source.format().limited_range && got.limited_range);  // 解码后白色是 235，不是 255
    CHECK(got.format == V4L2_PIX_FMT_NV12 && got.width == 1280U && got.height == 720U && got.size == source.format().size);
    CHECK(source.read(got) && got.seq == 1U && got.pts_ms == 99 && near(byteAt(got.data, 1000), 16));
    CHECK(source.capture().stats.frames == 2U && source.capture().stats.corrupt == 3U && source.capture().stats.dropped == 0U);
    CHECK(g_driver.queued.size() == 4U);

    // 一直解不出来时报错，不会永远等下去
    for (std::uint32_t i = 5; i < 50; ++i) {
        g_driver.events.push_back(jpegFrame(i, broken));
    }
    CHECK(!source.read(got) && errno == EIO && g_driver.events.size() == 15U && g_driver.queued.size() == 4U);
    // 格式不支持时重试没有用，第一帧就报错
    g_driver.events = {jpegFrame(60, makeJpeg(1280, 720, k444, 9, 9, 9, 9)), jpegFrame(61, white)};
    CHECK(!source.read(got) && errno == ENOTSUP && g_driver.events.size() == 1U);
    source.close();
    CHECK(allReleased());
}

}  // namespace

int main()
{
    void (*const tests[])() = {testMplaneNv12WithPadding,
                               testSinglePlaneYuyv,
                               testBadFramesAreSkippedAndReturned,
                               testDataOffset,
                               testDroppedFrameCount,
                               testWaitErrors,
                               testBusyDevice,
                               testUnsupportedDevices,
                               testMoreBuffersThanSupported,
                               testOpenFailureReleasesEverything,
                               testVideoSourceNode,
                               testMjpegDecoder,
                               testMjpegSource};
    for (const auto test : tests) {
        g_driver = FakeDriver();
        test();
    }
    if (!allReleased()) {
        ++g_failures;
        std::printf("FAIL: resources leaked at exit\n");
    }
    std::printf("test_v4l2_capture: checks=%d failures=%d\nresult=%s\n", g_checks, g_failures, g_failures ? "fail" : "pass");
    return g_failures ? 1 : 0;
}
