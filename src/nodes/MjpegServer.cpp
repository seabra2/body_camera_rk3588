#include "nodes/MjpegServer.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <utility>

namespace nodes {

namespace {

constexpr std::size_t kMaxRequestBytes = 8192;
// 内核发送缓冲不宜太大：观看者网络慢时，积压在里面的旧画面会变成延迟
constexpr int kSendBufferBytes = 256 * 1024;
constexpr int kPollIntervalMs = 500;
// 看画面的人数满了以后，仍然留出这么多连接给网页和车牌列表
constexpr std::size_t kExtraClients = 8;

std::string httpResponse(const char *status, const char *type, const std::string &body)
{
    return std::string("HTTP/1.0 ") + status + "\r\nContent-Type: " + type +
           "\r\nContent-Length: " + std::to_string(body.size()) +
           "\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n" + body;
}

const char *const kStreamHeader =
    "HTTP/1.0 200 OK\r\n"
    "Cache-Control: no-cache\r\n"
    "Pragma: no-cache\r\n"
    "Connection: close\r\n"
    "Content-Type: multipart/x-mixed-replace; boundary=frame\r\n"
    "\r\n";

// 车牌和原因来自识别结果和名单文件，只能用 textContent 显示，不能拼进 HTML
const char *const kIndexPage =
    "<!doctype html>\n"
    "<html><head><meta charset=\"utf-8\"><title>实时预览</title></head>\n"
    "<body style=\"margin:24px;background:#111;color:#eee;font-family:sans-serif\">\n"
    "<h1>实时预览</h1>\n"
    "<img src=\"/stream.mjpg\" alt=\"实时预览\" style=\"max-width:100%;border:1px solid #444\">\n"
    "<h2>最近的车牌</h2>\n"
    "<p id=\"note\"></p>\n"
    "<table id=\"plates\" cellpadding=\"6\"></table>\n"
    "<script>\n"
    "const note = document.getElementById('note');\n"
    "const table = document.getElementById('plates');\n"
    "async function refresh() {\n"
    "  try {\n"
    "    const response = await fetch('/plates.json', {cache: 'no-store'});\n"
    "    if (!response.ok) throw new Error(response.status);\n"
    "    const plates = await response.json();\n"
    "    table.replaceChildren(...plates.map(plate => {\n"
    "      const row = document.createElement('tr');\n"
    "      if (plate.hit) row.style.cssText = 'color:#fff;background:#c00;font-weight:bold';\n"
    "      for (const text of [plate.time, plate.plate, plate.color, plate.hit ? '命中名单：' + plate.reason : '']) {\n"
    "        row.appendChild(document.createElement('td')).textContent = text;\n"
    "      }\n"
    "      return row;\n"
    "    }));\n"
    "    note.textContent = plates.length ? '' : '还没有识别到车牌';\n"
    "  } catch (error) {\n"
    "    note.textContent = '暂时读不到车牌';\n"
    "  }\n"
    "  setTimeout(refresh, 1000);\n"
    "}\n"
    "refresh();\n"
    "</script>\n"
    "</body></html>\n";

const char *const kBusy = "too many viewers\n";

}  // namespace

MjpegServer::~MjpegServer()
{
    stop();
}

bool MjpegServer::start(const MjpegServerConfig &config)
{
    sockaddr_in address{};
    socklen_t length = sizeof(address);
    const int enable = 1;

    stop();
    config_ = config;
    address.sin_family = AF_INET;
    if (config.port < 0 || config.port > 65535 || ::inet_pton(AF_INET, config.bind.c_str(), &address.sin_addr) != 1) {
        errno = EINVAL;
        return false;
    }
    address.sin_port = htons(static_cast<std::uint16_t>(config.port));

    // CLOEXEC：不让 ffmpeg 等子进程继承，否则主程序退出后端口仍被它们占用
    UniqueFd fd(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (!fd.valid() || ::setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable)) != 0 ||
        ::bind(fd.get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 || ::listen(fd.get(), 8) != 0 ||
        ::getsockname(fd.get(), reinterpret_cast<sockaddr *>(&address), &length) != 0 ||
        !createPipe(wake_read_, wake_write_) || ::fcntl(wake_read_.get(), F_SETFL, O_NONBLOCK) != 0 ||
        ::fcntl(wake_write_.get(), F_SETFL, O_NONBLOCK) != 0) {
        return false;
    }

    listen_ = std::move(fd);
    port_ = ntohs(address.sin_port);
    stopping_ = false;
    thread_ = std::thread(&MjpegServer::run, this);
    return true;
}

void MjpegServer::stop()
{
    if (thread_.joinable()) {
        stopping_ = true;
        wake();
        thread_.join();
    }
    clients_.clear();
    listen_.reset();
    viewers_ = 0;
    latest_.reset();
    current_.reset();
}

void MjpegServer::publish(const std::uint8_t *jpeg, std::size_t size)
{
    auto message = std::make_shared<std::string>("--frame\r\nContent-Type: image/jpeg\r\nContent-Length: " +
                                                 std::to_string(size) + "\r\n\r\n");
    message->reserve(message->size() + size + 2U);
    message->append(reinterpret_cast<const char *>(jpeg), size);
    message->append("\r\n");
    {
        std::lock_guard<std::mutex> lock(mutex_);
        latest_ = std::move(message);
        ++latest_frame_;
    }
    wake();
}

void MjpegServer::setPlates(const std::string &json)
{
    std::lock_guard<std::mutex> lock(mutex_);
    plates_ = json;
}

void MjpegServer::wake()
{
    // 管道满说明已经有未处理的唤醒，写不进去也没关系
    if (wake_write_.valid() && ::write(wake_write_.get(), "", 1U) < 0 && errno != EAGAIN) {
        std::perror("preview: wake");
    }
}

void MjpegServer::run()
{
    std::vector<pollfd> fds;

    while (!stopping_) {
        fds.clear();
        fds.push_back({wake_read_.get(), POLLIN, 0});
        fds.push_back({listen_.get(), POLLIN, 0});
        for (const Client &client : clients_) {
            fds.push_back({client.fd.get(), static_cast<short>(POLLIN | (client.sending ? POLLOUT : 0)), 0});
        }
        if (::poll(fds.data(), fds.size(), kPollIntervalMs) < 0 && errno != EINTR) {
            std::perror("preview: poll");
            break;
        }

        char ignored[64];
        while (::read(wake_read_.get(), ignored, sizeof(ignored)) > 0) {
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (viewers_ == 0U) {
                latest_.reset();  // 没人看期间画面不更新，不能把旧画面发给下一个观看者
            }
            current_ = latest_;
            current_frame_ = latest_frame_;
        }

        for (std::size_t i = 0; i < clients_.size(); ++i) {
            if (!serve(clients_[i], fds[i + 2U].revents)) {
                clients_[i].fd.reset();
            }
        }
        clients_.erase(std::remove_if(clients_.begin(), clients_.end(), [](const Client &c) { return !c.fd.valid(); }),
                       clients_.end());
        if ((fds[1].revents & POLLIN) != 0) {
            acceptClients();
        }
        viewers_ = static_cast<std::size_t>(
            std::count_if(clients_.begin(), clients_.end(), [](const Client &c) { return c.streaming; }));
    }
}

void MjpegServer::acceptClients()
{
    const int enable = 1;

    while (true) {
        UniqueFd fd(::accept4(listen_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
        if (!fd.valid()) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR && errno != ECONNABORTED) {
                std::perror("preview: accept");
                std::this_thread::sleep_for(std::chrono::milliseconds(100));  // 例如描述符用完，避免空转
            }
            return;
        }
        if (clients_.size() >= config_.max_clients + kExtraClients) {
            const std::string busy = httpResponse("503 Service Unavailable", "text/plain", kBusy);
            if (::send(fd.get(), busy.data(), busy.size(), MSG_NOSIGNAL) < 0) {
                std::perror("preview: send");
            }
            continue;
        }
        ::setsockopt(fd.get(), SOL_SOCKET, SO_SNDBUF, &kSendBufferBytes, sizeof(kSendBufferBytes));
        ::setsockopt(fd.get(), IPPROTO_TCP, TCP_NODELAY, &enable, sizeof(enable));
        Client client;
        client.fd = std::move(fd);
        client.last_progress = Clock::now();
        clients_.push_back(std::move(client));
    }
}

// 返回 false 表示断开这个连接
bool MjpegServer::serve(Client &client, short events)
{
    if ((events & (POLLERR | POLLNVAL)) != 0) {
        return false;
    }
    if ((events & (POLLIN | POLLHUP)) != 0 && !readRequest(client)) {
        return false;
    }

    while (true) {
        if (!client.sending && client.streaming && current_ && client.frame != current_frame_) {
            client.sending = current_;
            client.offset = 0;
            client.frame = current_frame_;
            client.last_progress = Clock::now();
        }
        if (!client.sending) {
            break;
        }
        if (!sendPending(client)) {
            return false;
        }
        if (client.sending) {
            break;  // 对方暂时收不下，等下一次 POLLOUT
        }
        if (!client.streaming) {
            return false;  // 普通页面发完就断开
        }
    }

    // 看着画面但摄像头暂时没有新帧时不算停滞
    const bool waiting_for_client = client.sending || !client.streaming;
    return !waiting_for_client ||
           Clock::now() - client.last_progress < std::chrono::milliseconds(config_.stall_timeout_ms);
}

bool MjpegServer::readRequest(Client &client)
{
    char buffer[1024];

    while (true) {
        const ssize_t count = ::recv(client.fd.get(), buffer, sizeof(buffer), 0);
        if (count == 0) {
            return false;
        }
        if (count < 0) {
            return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
        }
        if (client.streaming || client.sending) {
            continue;  // 请求之后的数据没有用
        }
        client.request.append(buffer, static_cast<std::size_t>(count));
        if (client.request.size() > kMaxRequestBytes) {
            return false;
        }
        if (client.request.find("\r\n\r\n") == std::string::npos) {
            continue;
        }

        const std::string line = client.request.substr(0U, client.request.find("\r\n"));
        const std::size_t begin = line.find(' ');
        const std::size_t end = begin == std::string::npos ? begin : line.find_first_of(" ?", begin + 1U);
        const std::string method = line.substr(0U, begin);
        const std::string path = end == std::string::npos ? "" : line.substr(begin + 1U, end - begin - 1U);
        std::string response;
        if (method == "GET" && path == "/stream.mjpg") {
            const auto viewers = std::count_if(clients_.begin(), clients_.end(), [](const Client &c) { return c.streaming; });
            client.streaming = static_cast<std::size_t>(viewers) < config_.max_clients;
            response = client.streaming ? kStreamHeader : httpResponse("503 Service Unavailable", "text/plain", kBusy);
        } else if (method == "GET" && path == "/plates.json") {
            std::lock_guard<std::mutex> lock(mutex_);
            response = httpResponse("200 OK", "application/json; charset=utf-8", plates_);
        } else if (method == "GET" && (path == "/" || path == "/index.html")) {
            response = httpResponse("200 OK", "text/html; charset=utf-8", kIndexPage);
        } else {
            response = httpResponse("404 Not Found", "text/plain", "not found\n");
        }
        client.sending = std::make_shared<const std::string>(std::move(response));
        client.offset = 0;
    }
}

bool MjpegServer::sendPending(Client &client)
{
    while (client.offset < client.sending->size()) {
        const ssize_t count = ::send(client.fd.get(), client.sending->data() + client.offset,
                                     client.sending->size() - client.offset, MSG_NOSIGNAL);
        if (count < 0) {
            return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
        }
        client.offset += static_cast<std::size_t>(count);
        client.last_progress = Clock::now();
    }
    if (client.frame != 0U) {
        ++frames_sent_;
    }
    client.sending.reset();
    return true;
}

}  // namespace nodes
