// 预览的单元测试：JPEG 压缩后再解码核对颜色，用真实的本机连接验证 HTTP 服务，
// 重点是观看者卡住、不说话或中途断开时，不影响其他观看者，也不影响停止。

#include "nodes/MjpegServer.hpp"
#include "nodes/PreviewNode.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <linux/videodev2.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <vector>

#include <jpeglib.h>

namespace {

using nodes::MjpegServer;
using nodes::MjpegServerConfig;
using nodes::UniqueFd;
using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;

int g_checks = 0;
int g_failures = 0;

#define CHECK(condition)                                                     \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(condition)) {                                                  \
            ++g_failures;                                                    \
            std::printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition); \
        }                                                                    \
    } while (0)

void sleepMs(int ms)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

double msSince(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

bool waitUntil(const std::function<bool()> &condition, int timeout_ms = 3000)
{
    const Clock::time_point start = Clock::now();
    while (!condition()) {
        if (msSince(start) > timeout_ms) {
            return false;
        }
        sleepMs(2);
    }
    return true;
}

// ---------- 图像 ----------

struct Picture {
    unsigned width = 0;
    unsigned height = 0;
    Bytes rgb;
    const std::uint8_t *at(unsigned x, unsigned y) const { return &rgb[(static_cast<std::size_t>(y) * width + x) * 3U]; }
};

Picture decode(const std::uint8_t *data, std::size_t size)
{
    jpeg_decompress_struct info{};
    jpeg_error_mgr error{};
    Picture picture;
    info.err = jpeg_std_error(&error);
    jpeg_create_decompress(&info);
    jpeg_mem_src(&info, const_cast<std::uint8_t *>(data), size);
    jpeg_read_header(&info, TRUE);
    info.out_color_space = JCS_RGB;
    jpeg_start_decompress(&info);
    picture.width = info.output_width;
    picture.height = info.output_height;
    picture.rgb.resize(static_cast<std::size_t>(picture.width) * picture.height * 3U);
    while (info.output_scanline < info.output_height) {
        JSAMPROW row = &picture.rgb[static_cast<std::size_t>(info.output_scanline) * picture.width * 3U];
        jpeg_read_scanlines(&info, &row, 1);
    }
    jpeg_finish_decompress(&info);
    jpeg_destroy_decompress(&info);
    return picture;
}

struct Color {
    int y, u, v;
    int r, g, b;
};

// BT.601 有限范围的标准色条
const Color kColors[4] = {{235, 128, 128, 255, 255, 255}, {81, 90, 240, 255, 0, 0}, {145, 54, 34, 0, 255, 0}, {41, 240, 110, 0, 0, 255}};

// 左上、右上、左下、右下四块不同颜色；行填充里放垃圾数据，不应该出现在画面里
Bytes makeNv12(unsigned width, unsigned height, unsigned stride)
{
    Bytes data(static_cast<std::size_t>(stride) * height * 3U / 2U, 0xAA);
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            const Color &color = kColors[(y >= height / 2U ? 2 : 0) + (x >= width / 2U ? 1 : 0)];
            data[static_cast<std::size_t>(y) * stride + x] = static_cast<std::uint8_t>(color.y);
            data[static_cast<std::size_t>(height + y / 2U) * stride + x] = static_cast<std::uint8_t>(x % 2U ? color.v : color.u);
        }
    }
    return data;
}

bool near(const std::uint8_t *pixel, const Color &color)
{
    return std::abs(pixel[0] - color.r) <= 8 && std::abs(pixel[1] - color.g) <= 8 && std::abs(pixel[2] - color.b) <= 8;
}

void testImage()
{
    const struct {
        unsigned width, height, stride, out_width, out_height;
    } cases[] = {{1920, 1080, 1920, 640, 360}, {640, 480, 704, 640, 480}, {320, 240, 320, 500, 302}, {64, 64, 64, 2, 2}};

    for (const auto &c : cases) {
        const Bytes data = makeNv12(c.width, c.height, c.stride);
        PreviewImage image;
        const std::uint8_t *jpeg = nullptr;
        std::size_t size = 0;
        CHECK(preview_image_open(&image, c.width, c.height, c.out_width, c.out_height) == 0);
        CHECK(preview_image_load_nv12(&image, data.data(), data.size() - 1U, c.stride, c.stride) == -1 && errno == EINVAL);
        CHECK(preview_image_load_nv12(&image, data.data(), data.size(), c.stride, c.stride) == 0);
        CHECK(preview_image_compress(&image, 90, &jpeg, &size) == 0 && size > 100U);
        const Picture picture = decode(jpeg, size);
        CHECK(picture.width == c.out_width && picture.height == c.out_height);
        if (c.out_width > 16U) {
            const unsigned right = c.out_width - 1U;
            const unsigned bottom = c.out_height - 1U;
            CHECK(near(picture.at(0, 0), kColors[0]) && near(picture.at(right, 0), kColors[1]));
            CHECK(near(picture.at(0, bottom), kColors[2]) && near(picture.at(right, bottom), kColors[3]));
            CHECK(near(picture.at(c.out_width / 4U, c.out_height / 4U), kColors[0]));
        }
        preview_image_close(&image);
        preview_image_close(&image);
    }

    PreviewImage image;
    CHECK(preview_image_open(&image, 640, 480, 321, 240) == -1 && errno == EINVAL);
    CHECK(preview_image_open(&image, 0, 480, 320, 240) == -1);

    // 压缩出错只返回失败，不能像 libjpeg 默认那样结束整个程序
    CHECK(preview_image_open(&image, 64, 64, 64, 64) == 0);
    const Bytes data = makeNv12(64, 64, 64);
    const std::uint8_t *jpeg = nullptr;
    std::size_t size = 0;
    const std::size_t capacity = image.jpeg_capacity;
    CHECK(preview_image_load_nv12(&image, data.data(), data.size(), 64, 64) == 0);
    image.jpeg_capacity = 200;
    CHECK(preview_image_compress(&image, 80, &jpeg, &size) == -1 && errno == EIO);
    image.jpeg_capacity = capacity;
    CHECK(preview_image_compress(&image, 80, &jpeg, &size) == 0);
    preview_image_close(&image);
}

// ---------- 网络 ----------

UniqueFd connectTo(int port, const std::string &request, int receive_buffer = 0)
{
    UniqueFd fd(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    sockaddr_in address{};
    const timeval timeout{3, 0};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::setsockopt(fd.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    if (receive_buffer > 0) {
        ::setsockopt(fd.get(), SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer));
    }
    if (::connect(fd.get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 ||
        ::send(fd.get(), request.data(), request.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(request.size())) {
        fd.reset();
    }
    return fd;
}

std::string get(const char *path)
{
    return std::string("GET ") + path + " HTTP/1.1\r\nHost: test\r\n\r\n";
}

std::string readAll(const UniqueFd &fd)
{
    std::string text;
    char buffer[4096];
    ssize_t count = 0;
    while ((count = ::recv(fd.get(), buffer, sizeof(buffer), 0)) > 0) {
        text.append(buffer, static_cast<std::size_t>(count));
    }
    return text;
}

// 读完剩余数据后，对方是否已经断开（而不是一直没有动静直到接收超时）
bool closedByServer(const UniqueFd &fd)
{
    char buffer[65536];
    ssize_t count = 0;
    while ((count = ::recv(fd.get(), buffer, sizeof(buffer), 0)) > 0) {
    }
    return count == 0 || errno == ECONNRESET;
}

// 逐帧读取 MJPEG 流
class StreamReader {
public:
    explicit StreamReader(int port) : fd_(connectTo(port, get("/stream.mjpg?t=1"))) {}

    bool next(std::string &frame)
    {
        const std::string marker = "Content-Length: ";
        std::size_t start = std::string::npos;
        std::size_t body = std::string::npos;
        while ((start = data_.find(marker)) == std::string::npos ||
               (body = data_.find("\r\n\r\n", start)) == std::string::npos) {
            if (!more()) {
                return false;
            }
        }
        const std::size_t size = std::strtoul(data_.c_str() + start + marker.size(), nullptr, 10);
        body += 4U;
        while (data_.size() < body + size + 2U) {
            if (!more()) {
                return false;
            }
        }
        frame = data_.substr(body, size);
        data_.erase(0U, body + size + 2U);
        return true;
    }

private:
    bool more()
    {
        char buffer[65536];
        const ssize_t count = ::recv(fd_.get(), buffer, sizeof(buffer), 0);
        if (count > 0) {
            data_.append(buffer, static_cast<std::size_t>(count));
        }
        return count > 0;
    }

    UniqueFd fd_;
    std::string data_;
};

MjpegServerConfig testServer(int stall_ms = 5000, std::size_t max_clients = 8)
{
    MjpegServerConfig config;
    config.bind = "127.0.0.1";
    config.port = 0;
    config.stall_timeout_ms = stall_ms;
    config.max_clients = max_clients;
    return config;
}

void publish(MjpegServer &server, const std::string &data)
{
    server.publish(reinterpret_cast<const std::uint8_t *>(data.data()), data.size());
}

void testPages()
{
    MjpegServer server;
    CHECK(server.start(testServer()) && server.port() > 0);
    // 只有 /stream.mjpg，没有网页，也不提供车牌
    for (const char *path : {"/", "/index.html", "/plates.json", "/plates.json?t=1", "/other"}) {
        CHECK(readAll(connectTo(server.port(), get(path))).find("HTTP/1.0 404 ") == 0U);
    }
    CHECK(readAll(connectTo(server.port(), "garbage\r\n\r\n")).find("404") != std::string::npos);
    CHECK(readAll(connectTo(server.port(), std::string(20000, 'x'))).empty());

    // 请求可以分几次到达
    CHECK(!server.hasViewers());
    const UniqueFd slow = connectTo(server.port(), "GET /stream.mjpg HT");
    sleepMs(50);
    CHECK(!server.hasViewers() && ::send(slow.get(), "TP/1.0\r\n\r\n", 10, MSG_NOSIGNAL) == 10);
    CHECK(waitUntil([&] { return server.hasViewers(); }));
}

// 默认只有本机能访问；调试时可以改成 0.0.0.0
void testBind()
{
    const auto reachable = [](int port, const char *ip) {
        const UniqueFd fd(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<std::uint16_t>(port));
        address.sin_addr.s_addr = inet_addr(ip);
        return ::connect(fd.get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0;
    };
    MjpegServerConfig config;
    config.port = 0;
    MjpegServer server;
    // 127.0.0.2 也是本机，但不是监听的地址，监听所有网卡时才连得上
    CHECK(server.start(config) && reachable(server.port(), "127.0.0.1") && !reachable(server.port(), "127.0.0.2"));
    config.bind = "0.0.0.0";
    CHECK(server.start(config) && reachable(server.port(), "127.0.0.2"));
}

void testManyViewers()
{
    MjpegServer server;
    CHECK(server.start(testServer(5000, 3)));
    publish(server, "stale");  // 没有人看时的旧画面不能发给后来的人
    sleepMs(50);

    std::vector<StreamReader> viewers;
    for (int i = 0; i < 3; ++i) {
        viewers.emplace_back(server.port());
    }
    CHECK(waitUntil([&] { return server.hasViewers(); }));
    sleepMs(100);
    CHECK(readAll(connectTo(server.port(), get("/stream.mjpg"))).find("503") != std::string::npos);
    // 连接总数也有上限
    {
        std::vector<UniqueFd> silent;
        for (int i = 0; i < 8; ++i) {
            silent.push_back(connectTo(server.port(), ""));
        }
        sleepMs(100);
        CHECK(readAll(connectTo(server.port(), "")).find("503") != std::string::npos);
    }
    sleepMs(100);
    for (int i = 0; i < 5; ++i) {
        const std::string sent = "frame-" + std::to_string(i) + std::string(100000, static_cast<char>('a' + i));
        publish(server, sent);
        for (StreamReader &viewer : viewers) {
            std::string received;
            CHECK(viewer.next(received) && received == sent);
        }
    }
    viewers.clear();
    CHECK(waitUntil([&] { return !server.hasViewers(); }));
    CHECK(server.framesSent() == 15);
}

void testStalledViewer()
{
    MjpegServer server;
    CHECK(server.start(testServer(600)));
    const UniqueFd silent = connectTo(server.port(), "");                       // 连上后不发请求
    const UniqueFd stalled = connectTo(server.port(), get("/stream.mjpg"), 4096);  // 只请求，不接收
    StreamReader normal(server.port());
    CHECK(waitUntil([&] { return server.hasViewers(); }));
    sleepMs(50);

    const std::string big(400000, 'x');
    int received = 0;
    double slowest = 0.0;
    for (int i = 0; i < 60; ++i) {
        const Clock::time_point start = Clock::now();
        publish(server, big + std::to_string(i));
        std::string frame;
        received += normal.next(frame) && frame == big + std::to_string(i);
        slowest = std::max(slowest, msSince(start));
        sleepMs(20);
    }
    CHECK(received == 60 && slowest < 500.0);
    CHECK(closedByServer(silent));
    CHECK(closedByServer(stalled));
}

void testStopWithStalledViewers()
{
    MjpegServer server;
    CHECK(server.start(testServer(60000)));
    const UniqueFd silent = connectTo(server.port(), "");
    const UniqueFd stalled = connectTo(server.port(), get("/stream.mjpg"), 4096);
    CHECK(waitUntil([&] { return server.hasViewers(); }));
    for (int i = 0; i < 5; ++i) {
        publish(server, std::string(2000000, 'x'));
        sleepMs(10);
    }
    const Clock::time_point start = Clock::now();
    server.stop();
    CHECK(msSince(start) < 200.0);

    // 立即在同一个端口重新启动
    MjpegServerConfig config = testServer();
    config.port = server.port();
    CHECK(server.start(config));
}

void testStartFailures()
{
    MjpegServer first;
    MjpegServer second;
    MjpegServerConfig config = testServer();
    CHECK(first.start(config));
    config.port = first.port();
    CHECK(!second.start(config) && errno == EADDRINUSE);
    config.bind = "not-an-address";
    CHECK(!second.start(config) && errno == EINVAL);
    config = testServer();
    config.port = 70000;
    CHECK(!second.start(config) && errno == EINVAL);
    second.publish(nullptr, 0);

    // 子进程（ffmpeg、arecord）不能继承监听端口，否则主程序退出后端口仍被占用
    CHECK(std::system("ls -l /proc/self/fd | grep -q socket") != 0);
}

// ---------- 预览节点 ----------

void testNode()
{
    const Bytes data = makeNv12(640, 480, 640);
    media::MediaFrame frame;
    frame.data = const_cast<std::uint8_t *>(data.data());
    frame.size = data.size();
    frame.width = 640;
    frame.height = 480;
    frame.stride_y = 640;
    frame.stride_uv = 640;
    frame.format = V4L2_PIX_FMT_NV12;

    nodes::PreviewConfig config;
    config.server = testServer();
    config.width = 320;
    config.height = 240;
    config.show_fps = true;
    config.jpeg_quality = 90;

    nodes::PreviewNode node;
    media::MediaFrame yuyv = frame;
    yuyv.format = V4L2_PIX_FMT_YUYV;
    CHECK(!node.open(config, yuyv) && errno == ENOTSUP);
    CHECK(node.open(config, frame));

    // 没有人看时不编码
    for (int i = 0; i < 10; ++i) {
        CHECK(node.process(frame));
        sleepMs(5);
    }
    CHECK(node.stats().input_frames == 10 && node.stats().encoded_frames == 0);

    StreamReader viewer(node.port());
    sleepMs(100);
    // 30 fps 输入、限制 10 fps：时间略有抖动也应该接近 10 fps
    const std::uint64_t encoded_before = node.stats().encoded_frames;
    const Clock::time_point start = Clock::now();
    for (int i = 0; i < 60; ++i) {
        std::this_thread::sleep_until(start + std::chrono::microseconds(i * 33333LL + (i % 3) * 1500));
        CHECK(node.process(frame));
    }
    const std::uint64_t encoded = node.stats().encoded_frames - encoded_before;
    CHECK(encoded >= 18 && encoded <= 22);

    std::string jpeg;
    CHECK(viewer.next(jpeg));
    const Picture picture = decode(reinterpret_cast<const std::uint8_t *>(jpeg.data()), jpeg.size());
    CHECK(picture.width == 320 && picture.height == 240 && near(picture.at(319, 239), kColors[3]));
    CHECK(picture.at(4, 4)[0] < 100);  // 左上角是帧率文字的深色底

    frame.size -= 1;
    sleepMs(150);
    CHECK(!node.process(frame));
    node.close();
    node.close();
}

}  // namespace

int main()
{
    std::signal(SIGPIPE, SIG_DFL);  // 观看者断开时不应该产生 SIGPIPE
    testImage();
    testPages();
    testBind();
    testManyViewers();
    testStalledViewer();
    testStopWithStalledViewers();
    testStartFailures();
    testNode();
    std::printf("test_preview: checks=%d failures=%d\nresult=%s\n", g_checks, g_failures, g_failures ? "fail" : "pass");
    return g_failures ? 1 : 0;
}
