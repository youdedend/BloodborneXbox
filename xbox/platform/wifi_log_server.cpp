// SPDX-License-Identifier: GPL-3.0-or-later
// The socket half of the phone log page. See wifi_log_server.h for what this is
// for and what it deliberately is not.
//
// The shape of the loop is the safety property: `select` on the listen socket
// with a short timeout, so `Stop()` is a flag and a join rather than a close on a
// blocked accept from another thread; one connection at a time; `SO_RCVTIMEO`
// and `SO_SNDTIMEO` so a phone that walks out of Wi-Fi range cannot pin the
// worker thread; and a bounded read of the request.
#include "xbox/platform/wifi_log_server.h"

#include "xbox/platform/host_fs.h"
#include "xbox/platform/log.h"
#include "xbox/platform/wifi_log_page.h"

#include <cstdio>
#include <cstring>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#pragma comment(lib, "ws2_32.lib")
#endif

namespace bbx::platform {
namespace {

#if defined(_WIN32)

constexpr int kSelectTimeoutMs = 200;
constexpr DWORD kSocketTimeoutMs = 3000;
constexpr std::size_t kMaxRequestBytes = 1024;

std::string SocketErrorText(int code) {
    switch (code) {
        case WSAEADDRINUSE: return "port already in use";
        case WSAEACCES: return "permission denied (is the privateNetworkClientServer capability declared?)";
        case WSAENETDOWN: return "network is down";
        default: {
            char buffer[64];
            std::snprintf(buffer, sizeof(buffer), "winsock error %d", code);
            return buffer;
        }
    }
}

bool SendAll(SOCKET socket, const std::string& bytes) {
    std::size_t sent_total = 0;
    while (sent_total < bytes.size()) {
        const int chunk = ::send(socket, bytes.data() + sent_total,
                                 static_cast<int>(bytes.size() - sent_total), 0);
        if (chunk <= 0) return false;
        sent_total += static_cast<std::size_t>(chunk);
    }
    return true;
}

std::string HttpReply(int status, const char* reason, const char* content_type,
                      const std::string& body) {
    char head[256];
    std::snprintf(head, sizeof(head),
                  "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                  "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
                  status, reason, content_type, body.size());
    return std::string(head) + body;
}

#endif  // _WIN32

}  // namespace

void WifiLogServer::SetStatusProvider(std::function<std::string()> provider) {
    // Before Start() only: the worker reads this without a lock, by design (a
    // status line that took a mutex could block behind the very wedge it is
    // meant to report).
    status_provider_ = provider;
}

bool WifiLogServer::Start(const std::string& local_state, std::uint16_t port, std::string* why) {
    Stop();
#if defined(_WIN32)
    WSADATA wsa{};
    const int started = ::WSAStartup(MAKEWORD(2, 2), &wsa);
    if (started != 0) {
        if (why != nullptr) *why = SocketErrorText(started);
        return false;
    }
    const SOCKET socket_handle = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket_handle == INVALID_SOCKET) {
        if (why != nullptr) *why = SocketErrorText(::WSAGetLastError());
        ::WSACleanup();
        return false;
    }
    int reuse = 1;
    (void)::setsockopt(socket_handle, SOL_SOCKET, SO_REUSEADDR,
                       reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);  // the LAN; the console's own IP is logged
    address.sin_port = htons(port);
    if (::bind(socket_handle, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(socket_handle, 2) != 0) {
        if (why != nullptr) *why = SocketErrorText(::WSAGetLastError());
        ::closesocket(socket_handle);
        ::WSACleanup();
        return false;
    }
    listen_socket_ = static_cast<std::uintptr_t>(socket_handle);
    local_state_ = local_state;
    port_ = port;
    stopping_.store(false, std::memory_order_relaxed);
    running_.store(true, std::memory_order_relaxed);
    worker_ = std::thread([this]() {
        // Playbook Rule #13 & #50: HTTP log server stays on guest_core_mask
        // below normal priority, never touching OS/UI cores 0-1.
        const std::uint64_t gmask = bbx::platform::LogGuestCoreMask();
        if (gmask != 0) {
            (void)::SetThreadAffinityMask(::GetCurrentThread(), static_cast<DWORD_PTR>(gmask));
        }
        (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        ServeLoop();
    });
    return true;
#else
    (void)local_state;
    (void)port;
    if (why != nullptr) *why = "this platform has no socket implementation (Windows only)";
    return false;
#endif
}

void WifiLogServer::Stop() {
    stopping_.store(true, std::memory_order_relaxed);
    if (worker_.joinable()) worker_.join();
    running_.store(false, std::memory_order_relaxed);
#if defined(_WIN32)
    if (listen_socket_ != static_cast<std::uintptr_t>(~static_cast<std::uintptr_t>(0))) {
        ::closesocket(static_cast<SOCKET>(listen_socket_));
        listen_socket_ = static_cast<std::uintptr_t>(~static_cast<std::uintptr_t>(0));
        ::WSACleanup();
    }
#endif
}

void WifiLogServer::ServeLoop() {
#if defined(_WIN32)
    const SOCKET listen_handle = static_cast<SOCKET>(listen_socket_);
    while (!stopping_.load(std::memory_order_relaxed)) {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(listen_handle, &readable);
        timeval timeout{kSelectTimeoutMs / 1000, (kSelectTimeoutMs % 1000) * 1000};
        const int ready = ::select(0, &readable, nullptr, nullptr, &timeout);
        if (ready <= 0) continue;  // timeout (or a transient error): check the flag again
        const SOCKET client = ::accept(listen_handle, nullptr, nullptr);
        if (client == INVALID_SOCKET) continue;

        (void)::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                           reinterpret_cast<const char*>(&kSocketTimeoutMs), sizeof(kSocketTimeoutMs));
        (void)::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
                           reinterpret_cast<const char*>(&kSocketTimeoutMs), sizeof(kSocketTimeoutMs));

        char buffer[kMaxRequestBytes] = {};
        const int received = ::recv(client, buffer, sizeof(buffer) - 1, 0);
        std::string reply;
        if (received <= 0) {
            reply = HttpReply(408, "Request Timeout", "text/plain; charset=utf-8",
                              "no request line\n");
        } else {
            reply = Handle(std::string(buffer, static_cast<std::size_t>(received)));
        }
        (void)SendAll(client, reply);
        (void)::shutdown(client, SD_SEND);
        ::closesocket(client);
    }
#endif
}

std::string WifiLogServer::ReadTail(const std::string& file_name, std::size_t max_bytes) const {
    if (local_state_.empty()) return {};
    const std::string path = bbx::hostfs::JoinPath(local_state_, file_name);
    const int handle = bbx::hostfs::Open(path, bbx::hostfs::kRead);
    if (handle < 0) return {};
    std::string tail;
    std::vector<char> chunk(64 * 1024);
    // Keep the last max_bytes in memory: the file is a full run's log and this
    // server runs on the same 1 MiB-stack worker the rest of the app does.
    for (;;) {
        const std::int64_t got =
            bbx::hostfs::Read(handle, chunk.data(), static_cast<std::uint64_t>(chunk.size()));
        if (got <= 0) break;
        tail.append(chunk.data(), static_cast<std::size_t>(got));
        if (tail.size() > max_bytes * 2) tail.erase(0, tail.size() - max_bytes);
        if (static_cast<std::size_t>(got) < chunk.size()) break;
    }
    (void)bbx::hostfs::Close(handle);
    return tail;
}

std::string WifiLogServer::Handle(const std::string& request) const {
    using namespace diag;
    const std::size_t line_end = request.find('\r');
    const std::string_view request_line =
        line_end == std::string::npos ? std::string_view(request)
                                      : std::string_view(request).substr(0, line_end);
    const HttpRequest parsed = ParseRequestLine(request_line);
    if (!parsed.valid) {
        // A POST (or anything else with a body) is not this app's page. Saying so
        // with a status is friendlier than dropping the connection silently, and
        // it is all this server will ever do with a request it did not expect.
        return HttpReply(405, "Method Not Allowed", "text/plain; charset=utf-8",
                         "this server answers GET only\n");
    }
    const Route route = RouteFor(parsed.path);
    if (!route.served) {
        return HttpReply(404, "Not Found", "text/plain; charset=utf-8",
                         "try /logs, /loader.log, /errors.log or /health\n");
    }
    if (parsed.path == "/health") {
        // The liveness line when one is registered: built from lock-free
        // atomics only, so it answers even while loader.log's writer, the async
        // ring, or the GPU are stuck - the case this endpoint exists for.
        const std::string body =
            status_provider_ ? status_provider_() : std::string("ok\n");
        return HttpReply(200, "OK", route.content_type, body);
    }
    if (route.is_html) {
        const std::string loader = ReadTail("loader.log", kMaxTailBytes);
        const std::string errors = ReadTail("errors.log", kMaxTailBytes);
        std::string lines = LastLines(loader, kMaxPageLines, /*escape=*/true);
        if (!errors.empty()) {
            lines += "\n--- errors.log ---\n";
            lines += LastLines(errors, kMaxPageLines / 2, /*escape=*/true);
        }
        char subtitle[160];
        std::snprintf(subtitle, sizeof(subtitle),
                      "last %zu lines of loader.log, then errors.log - this page is read-only",
                      kMaxPageLines);
        return HttpReply(200, "OK", route.content_type,
                         BuildLogPage("bbxbox", subtitle, lines));
    }
    // "/loader.log" and "/errors.log" are the two files this app keeps.
    const std::string raw = ReadTail(parsed.path.substr(1), kMaxTailBytes);
    if (raw.empty()) {
        return HttpReply(200, "OK", route.content_type,
                         "(nothing yet, or the file is not readable)\n");
    }
    return HttpReply(200, "OK", route.content_type, BuildPlainTail(raw, kMaxTailBytes));
}

std::string WifiLogServer::Addresses() const {
#if defined(_WIN32)
    char host[256] = {};
    if (::gethostname(host, sizeof(host)) != 0) return {};
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* results = nullptr;
    if (::getaddrinfo(host, nullptr, &hints, &results) != 0 || results == nullptr) return {};
    std::string out;
    for (const addrinfo* entry = results; entry != nullptr; entry = entry->ai_next) {
        char text[INET_ADDRSTRLEN] = {};
        const sockaddr_in* address = reinterpret_cast<const sockaddr_in*>(entry->ai_addr);
        if (address == nullptr) continue;
        if (::InetNtopA(AF_INET, &address->sin_addr, text, sizeof(text)) == nullptr) continue;
        if (std::strcmp(text, "127.0.0.1") == 0) continue;
        if (!out.empty()) out += ", ";
        out += text;
    }
    ::freeaddrinfo(results);
    return out;
#else
    return {};
#endif
}

std::string WifiLogServer::LogsUrl() const {
    if (!Running()) return {};
    const std::string addresses = Addresses();
    if (addresses.empty()) return {};
    const std::size_t comma = addresses.find(',');
    const std::string first = comma == std::string::npos ? addresses : addresses.substr(0, comma);
    return "http://" + first + ":" + std::to_string(port_) + "/logs";
}

}  // namespace bbx::platform
