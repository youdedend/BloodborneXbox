// SPDX-License-Identifier: GPL-3.0-or-later
// The pure half of the phone log page: request parsing, escaping, tailing.
#include "xbox/platform/wifi_log_page.h"

#include <cstdio>

namespace bbx::platform::diag {

HttpRequest ParseRequestLine(std::string_view line) {
    HttpRequest request;
    // Method SP target SP version CRLF, and nothing else. The whole line comes
    // from a socket, so it is rejected rather than repaired.
    const std::size_t first = line.find(' ');
    if (first == std::string_view::npos || first == 0) return request;
    const std::size_t second = line.find(' ', first + 1);
    if (second == std::string_view::npos) return request;
    const std::string_view method = line.substr(0, first);
    std::string_view target = line.substr(first + 1, second - first - 1);
    const std::string_view version = line.substr(second + 1);
    if (method != "GET") return request;
    if (version != "HTTP/1.0" && version != "HTTP/1.1") return request;
    if (target.empty() || target.front() != '/') return request;
    // Checked before the query is dropped, so `?../../etc/passwd` is refused too
    // rather than quietly normalised into a route this server does serve.
    if (target.find("..") != std::string_view::npos) return request;
    // The query string is not used; dropping it keeps the routes exact.
    const std::size_t query = target.find_first_of("?#");
    if (query != std::string_view::npos) target = target.substr(0, query);
    if (target.size() > 64) return request;
    request.valid = true;
    request.method = std::string(method);
    request.path = std::string(target);
    return request;
}

std::string HtmlEscape(std::string_view text) {
    std::string out;
    out.reserve(text.size() + text.size() / 8);
    for (const char ch : text) {
        switch (ch) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            // Newlines and tabs are the log's own layout and stay; every other
            // control character (an escape sequence from a driver's message, a NUL
            // from a truncated buffer) is dropped rather than rendered.
            default:
                if (static_cast<unsigned char>(ch) < 0x20 && ch != '\n' && ch != '\t') break;
                out.push_back(ch);
                break;
        }
    }
    return out;
}

std::string LastLines(std::string_view bytes, std::size_t max_lines, bool escape) {
    if (bytes.empty() || max_lines == 0) return {};
    // Two passes, no allocation per line: count the newlines, then skip the ones
    // that fall before the tail. Starting at a newline is what keeps the first
    // line of the page whole - a log that begins mid-timestamp reads as corrupt.
    std::size_t lines = 0;
    for (const char ch : bytes) {
        if (ch == '\n') ++lines;
    }
    std::string_view tail = bytes;
    if (lines > max_lines) {
        std::size_t skip = lines - max_lines;
        std::size_t at = 0;
        while (at < bytes.size() && skip > 0) {
            if (bytes[at] == '\n') --skip;
            ++at;
        }
        tail = bytes.substr(at);
    }
    return escape ? HtmlEscape(tail) : std::string(tail);
}

std::string BuildLogPage(std::string_view title, std::string_view subtitle,
                         std::string_view escaped_lines) {
    std::string page;
    page.reserve(escaped_lines.size() + 1024);
    page += "<!doctype html><meta charset=\"utf-8\">";
    // The page is for a phone held at arm's length in front of a TV: no zooming,
    // a dark background that does not blow out the room, and a monospace tail
    // that wraps instead of scrolling sideways.
    page += "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">";
    page += "<title>";
    page += HtmlEscape(title);
    page += "</title><style>";
    page += "body{background:#101014;color:#e8e8ee;font:16px/1.45 -apple-system,system-ui,"
            "sans-serif;margin:0;padding:16px}";
    page += "h1{font-size:20px;margin:0 0 4px}p{color:#a0a0ae;margin:0 0 12px}"
            "pre{background:#18181e;border-radius:10px;padding:12px;white-space:pre-wrap;"
            "word-break:break-word;font:12px/1.4 ui-monospace,Menlo,monospace}";
    page += "a{color:#3b86ff;margin-right:16px}";
    page += "</style>";
    page += "<h1>";
    page += HtmlEscape(title);
    page += "</h1><p>";
    page += HtmlEscape(subtitle);
    page += "</p><p><a href=\"/logs\">logs</a><a href=\"/errors.log\">errors.log</a>"
            "<a href=\"/loader.log\">loader.log</a><a href=\"/health\">health</a></p>";
    page += "<pre>";
    page += escaped_lines.empty() ? std::string("(nothing logged yet)") : std::string(escaped_lines);
    page += "</pre>";
    return page;
}

std::string BuildPlainTail(std::string_view bytes, std::size_t max_bytes) {
    if (max_bytes == 0) return {};
    if (bytes.size() <= max_bytes) return std::string(bytes);
    std::string_view tail = bytes.substr(bytes.size() - max_bytes);
    // Start at a line boundary so the first line of the download is a whole one.
    const std::size_t nl = tail.find('\n');
    if (nl != std::string_view::npos) tail = tail.substr(nl + 1);
    return std::string(tail);
}

std::string BuildHealthLine(const HealthStats& stats) {
    // Fixed fields, one snprintf: the server worker runs on the 1 MiB-stack
    // thread, so the line is built in a buffer, not assembled from strings.
    char line[256];
    const int n = std::snprintf(
        line, sizeof(line),
        "ok alive_ms=%llu beat=%llu presents=%llu ui_hb_ms=%llu present_hb_ms=%llu "
        "gpu=%s out=%llu lost=%d\n",
        static_cast<unsigned long long>(stats.alive_ms),
        static_cast<unsigned long long>(stats.beat),
        static_cast<unsigned long long>(stats.presents),
        static_cast<unsigned long long>(stats.ui_hb_ms),
        static_cast<unsigned long long>(stats.present_hb_ms),
        stats.gpu != nullptr ? stats.gpu : "none",
        static_cast<unsigned long long>(stats.gpu_out),
        stats.device_lost ? 1 : 0);
    if (n <= 0) return "ok\n";
    return std::string(line, static_cast<std::size_t>(n) < sizeof(line)
                                 ? static_cast<std::size_t>(n)
                                 : sizeof(line) - 1);
}

Route RouteFor(std::string_view path) {
    Route route;
    if (path == "/" || path == "/logs" || path == "/errors.log" || path == "/loader.log") {
        route.served = true;
        route.is_html = path == "/" || path == "/logs";
        route.content_type = route.is_html ? "text/html; charset=utf-8"
                                            : "text/plain; charset=utf-8";
    } else if (path == "/health") {
        route.served = true;
        route.is_html = false;
        route.content_type = "text/plain; charset=utf-8";
    }
    return route;
}

}  // namespace bbx::platform::diag
