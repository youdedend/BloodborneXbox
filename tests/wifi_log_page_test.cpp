// SPDX-License-Identifier: GPL-3.0-or-later
// The zero-PC log page's pure half: a request line parsed into a route, a log
// read into a bounded tail, and text that cannot inject markup into the page a
// phone renders. The socket half is only compiled for Windows; this is the part
// that decides what a client is allowed to see, so it is the part that is tested.
#include <string>

#include "harness.h"

#include "xbox/platform/wifi_log_page.h"

using namespace bbx::platform::diag;

TEST(DiagRequestLineAcceptsAGetOnAKnownPath) {
    const HttpRequest request = ParseRequestLine("GET /logs HTTP/1.1");
    CHECK(request.valid);
    CHECK_EQ(request.method, std::string("GET"));
    CHECK_EQ(request.path, std::string("/logs"));
    // A query string is not part of the route.
    const HttpRequest with_query = ParseRequestLine("GET /loader.log?v=2 HTTP/1.1");
    CHECK(with_query.valid);
    CHECK_EQ(with_query.path, std::string("/loader.log"));
}

TEST(DiagRequestLineRejectsWhatThisServerCannotServe) {
    for (const char* line : {"", "GET", "GET ", "GET / HTTP/1.1 ", "POST /logs HTTP/1.1",
                             "GET logs HTTP/1.1", "GET /logs FTP/1.1", "GET /../../etc/passwd HTTP/1.1",
                             "GET /logs?../../x HTTP/1.1"}) {
        const HttpRequest request = ParseRequestLine(line);
        // A POST is a valid line this server refuses; a traversal is not a path at
        // all. Both come back invalid here, and the router turns that into a 405.
        CHECK(!request.valid);
    }
}

TEST(DiagHtmlEscapeQuotesTheTextThatCanBecomeMarkup) {
    CHECK_EQ(HtmlEscape("<script>&\"'</script>"),
             std::string("&lt;script&gt;&amp;&quot;&#39;&lt;/script&gt;"));
    // Control characters are dropped: a log line is text for a page, not a
    // terminal stream.
    CHECK_EQ(HtmlEscape(std::string("a\033[31mb\0c", 9)), std::string("a[31mbc"));
    CHECK_EQ(HtmlEscape("plain line 12.3 ok"), std::string("plain line 12.3 ok"));
}

TEST(DiagLastLinesKeepsTheTailWhole) {
    std::string log;
    for (int i = 0; i < 100; ++i) log += "line " + std::to_string(i) + "\n";
    const std::string tail = LastLines(log, 5, /*escape=*/false);
    // The last five lines, starting on a line boundary: "line 95" .. "line 99".
    CHECK_EQ(tail, std::string("line 95\nline 96\nline 97\nline 98\nline 99\n"));
    // Asking for more lines than exist is the whole file, not an empty page.
    CHECK_EQ(LastLines("one\ntwo\n", 50, false), std::string("one\ntwo\n"));
    CHECK_EQ(LastLines("", 5, false), std::string());
    CHECK_EQ(LastLines("one\ntwo\n", 0, false), std::string());
}

TEST(DiagLastLinesEscapesWhenAsked) {
    const std::string log = "<b>1</b>\n<b>2</b>\n";
    CHECK_EQ(LastLines(log, 1, /*escape=*/true), std::string("&lt;b&gt;2&lt;/b&gt;\n"));
}

TEST(DiagPageIsBoundedAndNamesItsEndpoints) {
    const std::string page = BuildLogPage("bbxbox", "last 400 lines", "line one\nline two\n");
    CHECK(page.find("<!doctype html>") != std::string::npos);
    CHECK(page.find("line one") != std::string::npos);
    for (const char* endpoint : {"/logs", "/loader.log", "/errors.log", "/health"}) {
        CHECK(page.find(endpoint) != std::string::npos);
    }
    // The title is escaped like everything else: it is the app's own string today,
    // and the rule has to hold when that stops being true.
    const std::string hostile = BuildLogPage("<x>", "s", "");
    CHECK(hostile.find("<h1><x></h1>") == std::string::npos);
    CHECK(hostile.find("&lt;x&gt;") != std::string::npos);
    // An empty log says so rather than rendering an empty box.
    CHECK(BuildLogPage("t", "s", "").find("nothing logged yet") != std::string::npos);
}

TEST(DiagPlainTailStartsAtALineBoundary) {
    const std::string log = "aaaa\nbbbb\ncccc\ndddd\n";
    const std::string tail = BuildPlainTail(log, 10);
    CHECK_EQ(tail, std::string("dddd\n"));
    // A tail larger than the file is the file, whole and unchanged.
    CHECK_EQ(BuildPlainTail(log, log.size() + 1), log);
    CHECK_EQ(BuildPlainTail(log, 0), std::string());
}

TEST(DiagRoutesAreTheOnlyPathsServed) {
    CHECK(RouteFor("/").served);
    CHECK(RouteFor("/logs").is_html);
    CHECK(RouteFor("/loader.log").served);
    CHECK(!RouteFor("/loader.log").is_html);
    CHECK(RouteFor("/errors.log").served);
    CHECK(RouteFor("/health").served);
    CHECK_EQ(std::string(RouteFor("/health").content_type), std::string("text/plain; charset=utf-8"));
    // Anything else is a 404, including the paths a scanner will try first.
    for (const char* path : {"/admin", "/loader.log.bak", "/../xbox/platform/main.cpp", "/logs/x",
                             "/index.html", "/ws2_32.dll"}) {
        CHECK(!RouteFor(path).served);
    }
}

TEST(DiagHealthLineCarriesEveryLivenessField) {
    // The idle app: no GPU session yet, nothing happened yet. The line must
    // still name every field a freeze diagnosis reads, because a missing key
    // and a zero look alike on a phone at 2 a.m.
    const std::string idle = BuildHealthLine(HealthStats{});
    CHECK(idle.rfind("ok ", 0) == 0);
    CHECK(idle.back() == '\n');
    for (const char* key : {"alive_ms=", "beat=", "presents=", "ui_hb_ms=",
                            "present_hb_ms=", "gpu=none", "out=", "lost=0"}) {
        CHECK_MSG(idle.find(key) != std::string::npos, key);
    }
    // The state a freeze run must be able to report: Core 0 still beating while
    // ui-main and the present loop have gone stale, GPU stalled with work
    // outstanding and the device lost. This is the line that distinguishes the
    // three wedge classes without a power cycle.
    HealthStats frozen;
    frozen.have_gpu = true;
    frozen.device_lost = true;
    frozen.alive_ms = 45123;
    frozen.beat = 445;
    frozen.presents = 1021;
    frozen.ui_hb_ms = 610;
    frozen.present_hb_ms = 640;
    frozen.gpu = "stalled";
    frozen.gpu_out = 2;
    const std::string line = BuildHealthLine(frozen);
    CHECK(line.rfind("ok alive_ms=45123 beat=445 presents=1021 ui_hb_ms=610 "
                     "present_hb_ms=640 gpu=stalled out=2 lost=1\n",
                     0) == 0);
}
