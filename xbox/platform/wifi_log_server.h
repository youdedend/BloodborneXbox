// SPDX-License-Identifier: GPL-3.0-or-later
// Zero-PC diagnostics: the app's own log tail, served over the console's Wi-Fi.
//
//   phone browser -> http://<xbox-ip>:8080/logs
//
// A black screen on a TV has no log viewer. Dev Home's file browser needs a PC,
// the USB mirror needs the player to have plugged a stick in before the crash,
// and a phone is the screen that is already in their hand. So the launcher serves
// `loader.log`, `errors.log` and a summary page over a read-only HTTP socket on
// the local network.
//
// What it is not: a general-purpose server. One request per connection, GET only,
// a fixed set of paths (`wifi_log_page.cpp` decides which), a bounded response
// (`diag::kMaxTailBytes`), one client at a time with timeouts on every socket, and
// the whole thing starts on a worker thread after the first frame has been
// presented - a diagnostics server that delayed frame 1 would be a new way to
// fail the activation watchdog. Requires the `privateNetworkClientServer`
// capability (xbox/AppxManifest.xml) and ws2_32.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

namespace bbx::platform {

// The default, and the one the ini documents: 8080 is unprivileged, memorable on
// a phone, and does not collide with Dev Home's 11443 or SMB's 445.
inline constexpr std::uint16_t kDefaultWifiLogPort = 8080;

class WifiLogServer {
public:
    WifiLogServer() = default;
    ~WifiLogServer() { Stop(); }
    WifiLogServer(const WifiLogServer&) = delete;
    WifiLogServer& operator=(const WifiLogServer&) = delete;

    // Binds the port and starts the worker thread. `local_state` is where
    // loader.log and errors.log live. Returns false (and fills `why`) when the
    // socket cannot bind - never fatal: the app boots either way, and the reason
    // is one line in loader.log.
    bool Start(const std::string& local_state, std::uint16_t port = kDefaultWifiLogPort,
               std::string* why = nullptr);

    // The one-line liveness answer `/health` serves. Set it BEFORE Start(): the
    // provider runs on the server worker and must read only lock-free atomics
    // (no log files, no mutexes), so a phone still gets an answer while the
    // logger or the GPU is wedged. Unset, `/health` answers `ok` as before.
    void SetStatusProvider(std::function<std::string()> provider);

    void Stop();

    [[nodiscard]] bool Running() const { return running_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint16_t Port() const { return port_; }

    // The IPv4 addresses a phone could use: every non-loopback address the host
    // has, so a console on both Ethernet and Wi-Fi gives the player both.
    [[nodiscard]] std::string Addresses() const;
    // `http://<first address>:<port>/logs`, or empty when the port is closed.
    [[nodiscard]] std::string LogsUrl() const;

private:
    void ServeLoop();
    [[nodiscard]] std::string Handle(const std::string& request_line) const;
    [[nodiscard]] std::string ReadTail(const std::string& file_name, std::size_t max_bytes) const;

    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopping_{false};
    std::uintptr_t listen_socket_ = static_cast<std::uintptr_t>(~static_cast<std::uintptr_t>(0));
    std::string local_state_;
    std::uint16_t port_ = 0;
    std::function<std::string()> status_provider_;
};

}  // namespace bbx::platform
