// SPDX-License-Identifier: GPL-3.0-or-later
// The zero-PC diagnostics page: HTTP request parsing and the HTML that a phone
// on the same Wi-Fi reads at `http://<xbox-ip>:8080/logs`.
//
// Why this exists. A black screen on a console has no log viewer: Dev Home's
// file browser needs a PC, the USB mirror needs the player to have thought about
// it before the crash, and a phone is the one screen everybody already has in
// their hand while the TV is black. So the app serves its own tail over the LAN.
//
// This half is pure - parse a request line, escape text, keep the last N lines -
// so it is tested on the build machine instead of by pointing a phone at a
// console. The socket half is `wifi_log_server.{h,cpp}`, Windows only.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace bbx::platform::diag {

// How much of a log file a request is allowed to pull into memory. A phone page
// is a page, not a download: 256 KiB is a few thousand boot lines, and it is the
// same bound for every request, so a client cannot make the app read a 40 MiB
// log into the 1 MiB UWP stack thread that serves it.
inline constexpr std::size_t kMaxTailBytes = 256 * 1024;

// Lines shown on the HTML page. The raw endpoints serve kMaxTailBytes instead.
inline constexpr std::size_t kMaxPageLines = 400;

// One accepted, one served, then closed. The request line is all this server
// ever reads, and it reads it from a bounded buffer.
struct HttpRequest {
    bool valid = false;
    std::string method;  // "GET" when valid
    std::string path;    // "/logs", "/loader.log", ... (query string stripped)
};

// Parses the first line of a request ("GET /logs HTTP/1.1"). Anything that is not
// a GET with an absolute path is invalid: this server writes nothing, so a POST
// is a client that is not this app's page, and the answer is 405.
[[nodiscard]] HttpRequest ParseRequestLine(std::string_view line);

// The `<`, `&` and quotes that would otherwise let a log line inject markup. A
// log line is untrusted text: it can contain a path a player chose.
[[nodiscard]] std::string HtmlEscape(std::string_view text);

// The last `max_lines` lines of `bytes`, in order, each already escaped for HTML
// when `escape` is set. A partial first line (the tail began mid-line) is dropped:
// half a timestamp reads as a corrupted log.
[[nodiscard]] std::string LastLines(std::string_view bytes, std::size_t max_lines, bool escape);

// The page itself: one heading, the tail in a <pre>, and the other endpoints.
// `subtitle` says what file this is and how much of it is being shown.
[[nodiscard]] std::string BuildLogPage(std::string_view title, std::string_view subtitle,
                                      std::string_view escaped_lines);

// The raw tail, for `curl` on a laptop and for the page's own "download" link.
[[nodiscard]] std::string BuildPlainTail(std::string_view bytes, std::size_t max_bytes);

// The `Content-Type` a path answers with, and whether the path is served at all.
struct Route {
    bool served = false;
    bool is_html = false;
    const char* content_type = "text/plain; charset=utf-8";
};
[[nodiscard]] Route RouteFor(std::string_view path);

// What `/health` reports: one line assembled from lock-free atomics only, so it
// can still be produced when the log files, the async ring, or `gpu_mutex` are
// wedged - which is exactly the moment a phone on the LAN needs an answer
// ("is the app's CPU alive, or is only the disk/GPU stuck?"). Ages are
// milliseconds; 0 means "never happened yet".
struct HealthStats {
    bool have_gpu = false;      // a D3D12 session exists
    bool device_lost = false;
    std::uint64_t alive_ms = 0;      // ms since the logs opened
    std::uint64_t beat = 0;          // dead-man thread's 100 ms loop counter
    std::uint64_t presents = 0;      // swapchain presents completed
    std::uint64_t ui_hb_ms = 0;      // age of ui-main's loop heartbeat
    std::uint64_t present_hb_ms = 0; // age of the last successful present
    const char* gpu = "none";        // GpuHealthName(), or "none" with no session
    std::uint64_t gpu_out = 0;       // submissions the GPU has not retired
};

// `ok alive_ms=... beat=... presents=... ui_hb_ms=... present_hb_ms=...
// gpu=... out=... lost=0|1\n` - still starts with `ok` so a client that only
// checked for that word keeps working, and ends with one newline.
[[nodiscard]] std::string BuildHealthLine(const HealthStats& stats);

}  // namespace bbx::platform::diag
