// SPDX-License-Identifier: GPL-3.0-or-later
// P0: the shell. A C++/WinRT view owns the CoreWindow, D3D12 owns the television,
// and the launcher runs on that thread until the player starts the game (P1 hands
// the same thread to bbhost's guest).
//
// There is no SDL on this target, and there is no SDL fallback. SDL cannot
// initialise under UWP - its video subsystem wants an SDL_main that a packaged
// view provider does not have - so the window is the CoreWindow this view is
// handed, the display is a D3D12 swapchain created for it, and the pad comes
// from WinRT's Windows.Gaming.Input. A device that cannot be created is a
// plain-English log line plus the once-a-second gate line, and the window stays
// alive; it is never a reason to start a second renderer or to exit.
#include <windows.h>

// HSTRING and WindowsGetStringRawBuffer: the activation export takes a raw
// HSTRING, so the string ABI has to be visible.
#include <winstring.h>

#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.ApplicationModel.Activation.h>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Gaming.Input.h>
#include <winrt/Windows.Graphics.Display.Core.h>
#include <winrt/Windows.Graphics.Display.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.ViewManagement.h>

// No <SDL3/SDL.h>: nothing in this translation unit initialises SDL, opens an
// SDL window, or draws with SDL_Renderer. The pad comes from WinRT (MaskFromPad)
// and the frame from the D3D12 session.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "src/host/core/bbx_resource_caps.h"
#include "src/host/d3d12/bbx_cache.h"
#include "src/host/d3d12/bbx_gpu_watch.h"
#include "src/host/d3d12/bbx_present.h"
#include "xbox/platform/boot_guard.h"
#include "xbox/platform/boot_steps.h"
#include "xbox/platform/d3d12_session.h"
#include "xbox/platform/display.h"
#include "xbox/platform/dump.h"
#include "xbox/platform/guest_memory.h"
#include "xbox/platform/bbhost_bridge.h"
#include "xbox/platform/gamepad_cache.h"
#include "xbox/platform/guest_windows.h"
#include "pthread.h"  // the winpthreads shim: bbxbox::winpthreads::SelfTest
#include "xbox/platform/host_fs.h"
#include "xbox/platform/ini_file.h"
#include "xbox/platform/launcher.h"
#include "xbox/platform/log.h"
#include "xbox/platform/memory_selftest.h"
#include "xbox/platform/protocol_uri.h"
#include "xbox/platform/shader_baker.h"
#include "xbox/platform/storage.h"
#include "xbox/platform/ux.h"
#include "xbox/platform/wifi_log_page.h"
#include "xbox/platform/wifi_log_server.h"

namespace {

using bbx::platform::Pad;
using bbx::platform::PadAction;

struct Session {
    bbx::platform::IniMap ini;
    std::string ini_text;
    bbx::platform::DumpLayout layout;
    bbx::platform::LauncherModel model;
    bbx::platform::Chords chords;
    bbx::platform::VirtualKeyboard keyboard;
    int launcher_tab = 0;  // Home, Display, Audio/Input, Gameplay, Stability, Storage, Debug
    std::size_t debug_log_scroll = 0; // 0 follows newest; increasing scrolls back through the log tail
    bool keyboard_open = false;
    bool quit = false;
    bool start_requested = false;
    bool start_force_unverified = false;
    bool baking = false;
    bool start_after_bake = false;
    std::atomic<bool> bake_finished{false};
    bbx::platform::BakeProgressState bake_progress;
    bbx::platform::BakeResult bake_result;
    std::thread bake_thread;
    bbx::bridge::GuestRequest pending_guest_req;

    // Background USB sync / save backup-restore worker so UI never stalls.
    bool usb_sync_running = false;
    std::atomic<bool> usb_sync_finished{false};
    bool usb_sync_ok = false;
    std::string usb_sync_message;
    std::thread usb_sync_thread;

    // Background guest launch worker (PrewarmShaders + StartGuest) so CoreWindow
    // keeps pumping events and drawing the live "Launching Bloodborne" sheet.
    bool launching = false;
    std::atomic<bool> launch_finished{false};
    bool launch_ok = false;
    bool launch_clear_banner = true;
    std::thread launch_thread;

    // In-game LS + RS Quick Menu & guest IME text-entry overlay state.
    bool quick_menu_open = false;
    bool debug_overlay_open = false;
    std::size_t quick_menu_selected = 0;
    bool ime_open = false;
    std::string ime_label;
    bool ime_hidden = false;
    std::size_t ime_max_chars = 16;
    bbx::platform::VirtualKeyboard ime_keyboard;

    std::string usb_token;
    std::string patch_token;
    std::vector<std::string> discovered_dumps;
    // The only renderer: device, 4K swapchain, pipelines, replay and the HUD. A
    // failed creation leaves it null, which the launcher survives (the window stays
    // up and the gate line keeps printing); there is no SDL renderer to fall to.
    std::unique_ptr<bbx::platform::D3d12Session> gpu;
    // Why the display is not up, in plain English. Mirrored into g_display_fault
    // (a static pointer) for the 1 Hz gate line.
    std::string display_fault;
    float present_call_ms = 0.0f; // CPU time spent in the host Present call (Debug telemetry)
};

Session g_session;
winrt::agile_ref<winrt::Windows::UI::Core::CoreWindow> g_core_window;
std::atomic<std::uint32_t> g_view_thread_id{0};
std::atomic<void*> g_stored_window_abi{nullptr};
std::atomic<bool> g_window_closed{false};
std::atomic<bool> g_window_active{true};
std::atomic<bool> g_app_visible{true};
std::atomic<std::uint32_t> g_visibility_events{0};
std::atomic<bool> g_display_acquire_entered{false};
std::atomic<bool> g_display_ready{false};
std::atomic<bool> g_settings_loaded{false};
std::atomic<bool> g_display_resize_pending{false};
std::atomic<std::uint32_t> g_pending_resize_w{0};
std::atomic<std::uint32_t> g_pending_resize_h{0};
std::atomic<const char*> g_ui_blocker{"none"};
// Why the display is not up, for the gate line. A pointer to a static string, so
// the 1 Hz watcher thread can read it without a lock and without touching a
// std::string that ui-main is assigning.
std::atomic<const char*> g_display_fault{""};
std::atomic<std::uint64_t> g_present_count{0};
// True while the guest has produced no frame for ~100 ms (boot and .gfx
// loading, a hitch, the launcher): DrawFrame then presents host redraws with
// SyncInterval=1 and no ALLOW_TEARING, so DXGI paces every flip to vblank and
// the compositor can never be outrun. During the 39-41 s load burst tearing
// presents backed up inside DXGI until the raw call itself reached 593 ms;
// vsync-paced presents cannot queue faster than the display consumes them.
std::atomic<bool> g_present_idle_vsync{false};
std::atomic<bool> g_guest_launching{false};
std::atomic<std::uint64_t> g_hang_exit_started_ms{0};
// Lock-free monotonic GetTickCount64() stamps (low bit set when initialized)
// read exclusively by the dedicated HIGHEST-priority lock-free watchdog thread.
std::atomic<std::uint64_t> g_last_present_tick_ms{0};
std::atomic<std::uint64_t> g_last_ui_heartbeat_ms{0};
// The dead-man thread's 100 ms loop counter: bumped with zero I/O on Core 0 at
// TIME_CRITICAL, and reported by the 1 s heartbeat and `/health`, so a frozen
// TV can be told apart from a dead CPU ("beat still climbing = Core 0 alive").
std::atomic<std::uint64_t> g_deadman_beat{0};
std::atomic<const char*> g_ui_loop_phase{"init"};
std::atomic<std::uint64_t> g_cached_mem_used_mib{0};
std::atomic<std::uint64_t> g_cached_mem_limit_mib{0};
std::atomic<std::uint32_t> g_cached_mem_usage_level{0};

// Strict Xbox CPU affinity partitioning (Core 0 = watchdog + dead-man switch,
// Core 1 = UI/Present + telemetry, remaining capped cores = guest + background
// host workers). Updated atomically on startup and again after LoadSettings().
std::atomic<std::uint64_t> g_process_core_mask{0};
std::atomic<std::uint64_t> g_os_ui_core_mask{0};
std::atomic<std::uint64_t> g_watchdog_core_mask{0};
std::atomic<std::uint64_t> g_ui_core_mask{0};
std::atomic<std::uint64_t> g_guest_core_mask{0};
std::atomic<std::uint32_t> g_cpu_partition_gen{0};

// [xbox] resource caps loaded from bbxbox.ini (safe Series S defaults).
std::uint32_t g_xbox_reserve_os_cores = bbx::core::kDefaultReserveOsCores;
std::uint32_t g_xbox_guest_max_cores = bbx::core::kDefaultGuestMaxCores;
std::uint32_t g_xbox_max_cp_backlog = bbx::core::kDefaultMaxCpBacklog;
std::uint64_t g_xbox_max_present_ms_abort = bbx::core::kDefaultMaxPresentMsAbort;
bbx::core::PresentLatencyTripwire g_present_tripwire{bbx::core::kDefaultMaxPresentMsAbort};

void SetWatchdogPriorityCurrentThread() {
    if (!::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL)) {
        (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    }
}

void ApplyCpuPartition(std::uint32_t reserve_os_cores, std::uint32_t guest_max_cores,
                       bool pin_caller_as_ui, bool log_result) {
    DWORD_PTR proc_mask = 0, sys_mask = 0;
    std::uint64_t raw_mask = 0;
    if (::GetProcessAffinityMask(::GetCurrentProcess(), &proc_mask, &sys_mask) && proc_mask != 0) {
        raw_mask = static_cast<std::uint64_t>(proc_mask);
    } else {
        SYSTEM_INFO info{};
        ::GetSystemInfo(&info);
        const DWORD n = info.dwNumberOfProcessors > 64u ? 64u : info.dwNumberOfProcessors;
        raw_mask = (n == 64u) ? ~0ull : ((n > 0u) ? ((1ull << n) - 1ull) : 1ull);
    }
    const bbx::core::CpuAffinityPartition part =
        bbx::core::ComputeCpuAffinityPartition(raw_mask, reserve_os_cores, guest_max_cores);
    g_process_core_mask.store(part.process_mask, std::memory_order_relaxed);
    g_os_ui_core_mask.store(part.os_ui_mask, std::memory_order_relaxed);
    g_watchdog_core_mask.store(part.watchdog_mask, std::memory_order_relaxed);
    g_ui_core_mask.store(part.ui_mask, std::memory_order_relaxed);
    g_guest_core_mask.store(part.guest_core_mask, std::memory_order_release);
    bbx::winpthreads::ConfigureGuestAffinity(part.guest_core_mask);
    bbx::platform::LogSetGuestCoreMask(part.guest_core_mask);
    g_cpu_partition_gen.fetch_add(1u, std::memory_order_release);

    if (pin_caller_as_ui && part.ui_mask != 0) {
        (void)::SetThreadAffinityMask(::GetCurrentThread(),
                                      static_cast<DWORD_PTR>(part.ui_mask));
        (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    }
    if (log_result) {
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kInfo,
            "xbox cpu partition: total=%u process_mask=0x%llx os_ui_mask=0x%llx "
            "(reserved=%u, watchdog_mask=0x%llx, ui_mask=0x%llx) "
            "guest_core_mask=0x%llx (guest_cores=%u, cap=%u, reserve_req=%u)",
            static_cast<unsigned>(part.total_cores),
            static_cast<unsigned long long>(part.process_mask),
            static_cast<unsigned long long>(part.os_ui_mask),
            static_cast<unsigned>(part.reserved_cores),
            static_cast<unsigned long long>(part.watchdog_mask),
            static_cast<unsigned long long>(part.ui_mask),
            static_cast<unsigned long long>(part.guest_core_mask),
            static_cast<unsigned>(part.guest_cores),
            static_cast<unsigned>(guest_max_cores),
            static_cast<unsigned>(reserve_os_cores));
    }
}

void ApplyXboxResourceCaps(bool pin_caller_as_ui, bool log_result) {
    auto& model = g_session.model;
    model.reserve_os_cores = std::clamp(model.reserve_os_cores, 0, 4);
    model.guest_max_cores = std::clamp(model.guest_max_cores, 1, 64);
    model.max_cp_backlog = std::clamp(model.max_cp_backlog, 1, 16);
    model.max_present_ms_abort = std::clamp(model.max_present_ms_abort, 600, 3500);
    model.io_read_mb_per_s = std::clamp(model.io_read_mb_per_s, 0, 400);
    g_xbox_reserve_os_cores = static_cast<std::uint32_t>(model.reserve_os_cores);
    g_xbox_guest_max_cores = static_cast<std::uint32_t>(model.guest_max_cores);
    g_xbox_max_cp_backlog = static_cast<std::uint32_t>(model.max_cp_backlog);
    g_xbox_max_present_ms_abort = static_cast<std::uint64_t>(model.max_present_ms_abort);

    ApplyCpuPartition(g_xbox_reserve_os_cores, g_xbox_guest_max_cores,
                      pin_caller_as_ui, log_result);
    bbx::bridge::SetMaxCpBacklog(g_xbox_max_cp_backlog);
    g_present_tripwire.Configure(g_xbox_max_present_ms_abort);
    bbx::hostfs::SetIoReadBudgetMBps(static_cast<unsigned>(model.io_read_mb_per_s));
    bbx::d3d12::g_skip_gpu_untile.store(model.skip_gpu_untile != 0,
                                         std::memory_order_relaxed);
    if (log_result) {
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kInfo,
            "xbox caps: max_cp_backlog=%u max_present_ms_abort=%llu ms "
            "io_read_mb_per_s=%d skip_gpu_untile=%d (warn=500 ms cooldown=50 ms, 2x>1000 ms abort)",
            static_cast<unsigned>(g_xbox_max_cp_backlog),
            static_cast<unsigned long long>(g_xbox_max_present_ms_abort),
            model.io_read_mb_per_s, model.skip_gpu_untile);
    }
}

[[nodiscard]] bool GuestActiveForWatchdog() {
    return bbx::bridge::Running() || g_guest_launching.load(std::memory_order_acquire);
}

// Immediately halt non-emergency log writes, flush LocalState loader.log and
// errors.log ONCE via FlushFileBuffers, attempt a single non-blocking-lock USB
// mirror flush, and terminate with exit code 1 without waiting on guest threads
// or destroying D3D12 objects. If a first thread stalls >= 350 ms in USB flush,
// a second caller (e.g. telemetry thread) skips USB and terminates directly.
void EmergencyExitOnGpuHang(const char* reason, const char* detail) {
    const std::uint64_t now_ms = static_cast<std::uint64_t>(::GetTickCount64()) | 1ull;
    std::uint64_t expected = 0;
    if (!g_hang_exit_started_ms.compare_exchange_strong(expected, now_ms,
                                                        std::memory_order_acq_rel)) {
        if (now_ms >= expected && (now_ms - expected) >= 350ull) {
            ::TerminateProcess(::GetCurrentProcess(), 1u);
            std::_Exit(1);
        }
        return;
    }
    // LogEmergencyHalt() moves below: LogHeartbeatDirect refuses to write once
    // the halt flag is set, and heartbeat.log (own handle, no mirror, no
    // g_mutex) is the one sink that survived every freeze so far - log-9's
    // kill line never reached ANY file.
    char block[4096];
    const unsigned long long ms = static_cast<unsigned long long>(bbx::platform::LogElapsedMs());
    const char* ui_loop = g_ui_loop_phase.load(std::memory_order_acquire);
    if (ui_loop == nullptr) ui_loop = "unknown";
    const char* present_phase = g_session.gpu ? g_session.gpu->PresentPhase() : "no-gpu";
    const char* gpu_owner = g_session.gpu ? g_session.gpu->GpuMutexOwner() : "no-gpu";
    const char* gpu_stage = g_session.gpu ? g_session.gpu->GpuMutexStage() : "no-gpu";
    const int n = std::snprintf(
        block, sizeof(block),
        "[%7llu.%03llu E] %s (ui_loop=%s, present_phase=%s, gpu_mutex=%s, stage=%s); flushing logs and terminating immediately (code 1) to protect Xbox console\n",
        ms / 1000ull, ms % 1000ull,
        reason != nullptr ? reason : "watchdog: D3D12 GPU hung/lost", ui_loop, present_phase,
        gpu_owner, gpu_stage);
    std::size_t off = (n > 0 && static_cast<std::size_t>(n) < sizeof(block))
                          ? static_cast<std::size_t>(n)
                          : 0;
    if (detail != nullptr && detail[0] != '\0' && off + 1 < sizeof(block)) {
        const std::size_t dlen = std::strlen(detail);
        const int d = std::snprintf(block + off, sizeof(block) - off, "%s%s", detail,
                                    (dlen > 0 && detail[dlen - 1] == '\n') ? "" : "\n");
        if (d > 0) {
            const std::size_t avail = sizeof(block) - off - 1;
            off += static_cast<std::size_t>(d) < avail ? static_cast<std::size_t>(d) : avail;
        }
    } else if (g_session.gpu != nullptr && off + 1 < sizeof(block)) {
        char health_desc[256];
        (void)g_session.gpu->FormatHealthTo(health_desc, sizeof(health_desc),
                                            /*non_blocking=*/true);
        const int h = std::snprintf(block + off, sizeof(block) - off, "%s\n", health_desc);
        if (h > 0) {
            const std::size_t avail = sizeof(block) - off - 1;
            off += static_cast<std::size_t>(h) < avail ? static_cast<std::size_t>(h) : avail;
        }
        if (off + 1 < sizeof(block)) {
            off += g_session.gpu->FormatSubmitRingTo(block + off, sizeof(block) - off,
                                                     /*non_blocking=*/true);
        }
    }
    (void)off;
    // Second sink first (own file handle, refuses nothing but the halt flag
    // itself), then halt the rest of logging, then the emergency flushes.
    bbx::platform::LogHeartbeatDirect(block);
    bbx::platform::LogEmergencyHalt();
    // Always flush LocalState first; then mirror to USB (`loader.log`,
    // `errors.log`, and `crash.log`) under `try_to_lock(g_mirror_mu)`. Even if a
    // removable drive stalls inside `FlushFileBuffers`, the Core-0 TIME_CRITICAL
    // `ScopedDeadManThread` above terminates unconditionally after 350 ms.
    bbx::platform::LogEmergencyWriteLocal(block);
    bbx::platform::LogEmergencyWriteMirror(block);
    bbx::platform::LogEmergencyWriteCrash(block);
    ::TerminateProcess(::GetCurrentProcess(), 1u);
    std::_Exit(1);
}

void OnGpuHangCallback(void* /*user*/, const char* detail) {
    if (GuestActiveForWatchdog()) {
        EmergencyExitOnGpuHang("watchdog: D3D12 GPU hung/lost (gpu_watch latched)", detail);
    }
}

// The zero-PC log page. Process lifetime, started once the first frame is up and
// stopped on the way out; the ini's `[debug] wifi_log` decides whether it runs.
bbx::platform::WifiLogServer g_wifi_log;

// No pad in the room while the guest is running. The game keeps its own threads,
// so this cannot pause it the way the title's own menu would; what it can do is
// stop feeding it input (a disconnected pad reads as a stuck stick otherwise) and
// put the reason on the TV. Cleared the moment a pad comes back.
std::atomic<bool> g_controller_lost{false};

// Physical USB keyboard queue populated by CoreWindow::CharacterReceived / KeyDown
// and drained on ui-main for Hunter Name IME and menu navigation.
std::mutex g_key_mu;
std::deque<char> g_typed_chars;
std::atomic<bbx::platform::ButtonMask> g_key_nav_edges{0};
// Rising-edge debounce (#53): when a screen/tab transition happens, the
// currently-held pad bits must be LATCHED into `previous` so `pressed = held &
// ~previous` is 0 until the user releases and re-presses. Clearing previous to 0
// would make every held button fire on every frame (60 Hz tab cycling).
std::atomic<bbx::platform::ButtonMask> g_pad_latch_reset{0};
// Tab-switch cooldown: LB/RB tab cycling must not fire faster than this, so one
// tap always moves exactly one tab even if the button is held.
static constexpr auto kTabSwitchCooldown = std::chrono::milliseconds(160);
static std::chrono::steady_clock::time_point g_last_tab_switch{};
std::atomic<bool> g_key_backspace{false};
std::atomic<bool> g_key_enter{false};
std::atomic<bool> g_key_escape{false};
std::atomic<bool> g_key_quick_menu{false};

// LaunchPass / RetroPass URI protocol launch parameters (`bbxbox:?cmd=...&launchOnExit=...`).
std::mutex g_protocol_mu;
bbx::platform::ProtocolLaunchArgs g_protocol_args;
std::string g_launch_on_exit_uri;

void LaunchReturnFrontendUri() {
    std::string uri_utf8;
    {
        std::lock_guard<std::mutex> lk(g_protocol_mu);
        uri_utf8 = g_launch_on_exit_uri;
    }
    if (uri_utf8.empty()) return;
    try {
        const winrt::Windows::Foundation::Uri uri(winrt::to_hstring(uri_utf8));
        bbx::platform::LogMirroredMessage(bbx::platform::Level::kInfo,
                                          "protocol: launching return URI \"%s\"",
                                          uri_utf8.c_str());
        (void)winrt::Windows::System::Launcher::LaunchUriAsync(uri);
        ::Sleep(150);
    } catch (const winrt::hresult_error& err) {
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kWarn,
            "protocol: LaunchUriAsync(\"%s\") failed (0x%08x)",
            uri_utf8.c_str(), static_cast<unsigned>(err.code().value));
    } catch (...) {
    }
}

void SetUiBlocker(const char* blocker) noexcept {
    g_ui_blocker.store(blocker != nullptr ? blocker : "none", std::memory_order_relaxed);
}

// The display's fault, as a pointer the watcher thread can read. The strings are
// static literals or a small ring of buffers that ui-main owns, so the pointer is
// valid for the life of the process and reading it never races a std::string.
void SetDisplayFault(const std::string& fault) noexcept {
    static char ring[4][160];
    static std::atomic<unsigned> next{0};
    const unsigned slot = next.fetch_add(1, std::memory_order_relaxed) % 4u;
    char* buffer = ring[slot];
    std::snprintf(buffer, sizeof(ring[slot]), "%s", fault.c_str());
    g_display_fault.store(buffer, std::memory_order_relaxed);
}

void ClearDisplayFault() noexcept { g_display_fault.store("", std::memory_order_relaxed); }

// Process-lifetime boot step + heartbeat tracker: heap-owned so App::~App() and
// std::atexit handlers never race static destruction order.
bbx::platform::BootStepTracker& Steps() {
    static auto* tracker = new bbx::platform::BootStepTracker(
        [](bbx::platform::Level level, const std::string& line) {
            bbx::platform::LogMirroredMessage(level, "%s", line.c_str());
        },
        []() { return bbx::platform::LogElapsedMs(); });
    return *tracker;
}

void OnBootAtExit() noexcept {
    try {
        g_wifi_log.Stop();
        Steps().Shutdown("atexit");
        // Reaching a clean exit is proof enough that this launch did not crash, so
        // the crash-loop guard forgets it. A launch that dies does not get here:
        // that asymmetry is the whole mechanism (boot_guard.h).
        bbx::platform::Guard().Clear();
        bbx::platform::LogFlush();
        bbx::platform::LogClose();
    } catch (...) {
    }
}

void StartBootInstrumentation() {
    static std::once_flag once;
    std::call_once(once, []() {
        (void)std::atexit(&OnBootAtExit);
        Steps().StartHeartbeatThread(
            std::chrono::milliseconds(bbx::platform::kHeartbeatPeriodMs),
            []() {
                const std::uint64_t gmask = g_guest_core_mask.load(std::memory_order_acquire);
                if (gmask != 0) {
                    (void)::SetThreadAffinityMask(::GetCurrentThread(),
                                                  static_cast<DWORD_PTR>(gmask));
                }
                (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                const auto tid = static_cast<std::uint32_t>(::GetCurrentThreadId());
                (void)pthread_setname_np(pthread_self(), "boot-heartbeat");
                Steps().RegisterThread(tid, "boot-heartbeat");
            },
            []() {
                const auto tid = static_cast<std::uint32_t>(::GetCurrentThreadId());
                Steps().UnregisterThread(tid);
            });
    });
}

void ReplayStorageOnce() {
    static std::once_flag once;
    std::call_once(once, []() { bbx::platform::ReplayStorageResults(); });
}

// Queries WinRT MemoryManager on the background MTA telemetry thread ONLY (never
// on `ui-main` ASTA) and publishes lock-free cached atomics (#63).
bbx::platform::TelemetrySample QueryTelemetrySample() {
    bbx::platform::TelemetrySample sample;
    try {
        sample.used_mib = winrt::Windows::System::MemoryManager::AppMemoryUsage() >> 20;
        sample.limit_mib = winrt::Windows::System::MemoryManager::AppMemoryUsageLimit() >> 20;
        sample.usage_level = static_cast<std::uint32_t>(
            winrt::Windows::System::MemoryManager::AppMemoryUsageLevel());
        g_cached_mem_used_mib.store(sample.used_mib, std::memory_order_relaxed);
        g_cached_mem_limit_mib.store(sample.limit_mib, std::memory_order_relaxed);
        g_cached_mem_usage_level.store(sample.usage_level, std::memory_order_relaxed);
    } catch (const winrt::hresult_error&) {
        sample.used_mib = g_cached_mem_used_mib.load(std::memory_order_relaxed);
        sample.limit_mib = g_cached_mem_limit_mib.load(std::memory_order_relaxed);
        sample.usage_level = g_cached_mem_usage_level.load(std::memory_order_relaxed);
    }
    sample.presents = g_present_count.load(std::memory_order_relaxed);
    sample.visible = g_app_visible.load(std::memory_order_relaxed);
    return sample;
}

// 100% lock-free, zero-WinRT snapshot for `ui-main` HUD/overlays and PLM events.
bbx::platform::TelemetrySample CachedTelemetrySample() {
    bbx::platform::TelemetrySample sample;
    sample.used_mib = g_cached_mem_used_mib.load(std::memory_order_relaxed);
    sample.limit_mib = g_cached_mem_limit_mib.load(std::memory_order_relaxed);
    sample.usage_level = g_cached_mem_usage_level.load(std::memory_order_relaxed);
    sample.presents = g_present_count.load(std::memory_order_relaxed);
    sample.visible = g_app_visible.load(std::memory_order_relaxed);
    return sample;
}

struct BbxThreadEntry32 {
    DWORD dwSize;
    DWORD cntUsage;
    DWORD th32ThreadID;
    DWORD th32OwnerProcessID;
    LONG tpBasePri;
    LONG tpDeltaPri;
    DWORD dwFlags;
};

FARPROC ResolveKernelSymbol(const char* symbol) {
    HMODULE kb = ::GetModuleHandleW(L"kernelbase.dll");
    if (kb != nullptr) {
        if (const FARPROC fn = ::GetProcAddress(kb, symbol)) return fn;
    }
    HMODULE k32 = ::GetModuleHandleW(L"kernel32.dll");
    if (k32 != nullptr) {
        if (const FARPROC fn = ::GetProcAddress(k32, symbol)) return fn;
    }
    return nullptr;
}

std::vector<bbx::platform::ThreadDiagnostic> SnapshotProcessThreads() {
    std::vector<bbx::platform::ThreadDiagnostic> known = Steps().RegisteredThreads();
    const auto find_known_name = [&known](DWORD tid) -> std::string {
        for (const auto& item : known) {
            if (item.tid == static_cast<std::uint32_t>(tid) && !item.name.empty()) {
                return item.name;
            }
        }
        return {};
    };

    using CreateSnapshotFn = HANDLE(WINAPI*)(DWORD, DWORD);
    using ThreadWalkFn = BOOL(WINAPI*)(HANDLE, BbxThreadEntry32*);
    using OpenThreadFn = HANDLE(WINAPI*)(DWORD, BOOL, DWORD);
    using GetThreadDescFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    using LocalFreeFn = HLOCAL(WINAPI*)(HLOCAL);

    static const auto create_snapshot =
        reinterpret_cast<CreateSnapshotFn>(ResolveKernelSymbol("CreateToolhelp32Snapshot"));
    static const auto thread_first =
        reinterpret_cast<ThreadWalkFn>(ResolveKernelSymbol("Thread32First"));
    static const auto thread_next =
        reinterpret_cast<ThreadWalkFn>(ResolveKernelSymbol("Thread32Next"));
    static const auto open_thread =
        reinterpret_cast<OpenThreadFn>(ResolveKernelSymbol("OpenThread"));
    static const auto get_thread_desc =
        reinterpret_cast<GetThreadDescFn>(ResolveKernelSymbol("GetThreadDescription"));
    static const auto local_free =
        reinterpret_cast<LocalFreeFn>(ResolveKernelSymbol("LocalFree"));

    if (create_snapshot == nullptr || thread_first == nullptr || thread_next == nullptr) {
        return known;
    }

    constexpr DWORD kSnapThread = 0x00000004u;
    constexpr DWORD kThreadQueryLimited = 0x0800u;
    const HANDLE snap = create_snapshot(kSnapThread, 0);
    if (snap == INVALID_HANDLE_VALUE || snap == nullptr) {
        return known;
    }

    const DWORD self_pid = ::GetCurrentProcessId();
    std::vector<bbx::platform::ThreadDiagnostic> out;
    BbxThreadEntry32 entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL ok = thread_first(snap, &entry); ok != FALSE; ok = thread_next(snap, &entry)) {
        if (entry.th32OwnerProcessID == self_pid) {
            bbx::platform::ThreadDiagnostic diag;
            diag.tid = static_cast<std::uint32_t>(entry.th32ThreadID);
            diag.base_priority = static_cast<std::int32_t>(entry.tpBasePri);
            diag.name = find_known_name(entry.th32ThreadID);
            if (diag.name.empty() && open_thread != nullptr && get_thread_desc != nullptr) {
                const HANDLE th = open_thread(kThreadQueryLimited, FALSE, entry.th32ThreadID);
                if (th != nullptr) {
                    PWSTR wide = nullptr;
                    if (SUCCEEDED(get_thread_desc(th, &wide)) && wide != nullptr) {
                        char narrow[96] = {};
                        const int wrote = ::WideCharToMultiByte(
                            CP_UTF8, 0, wide, -1, narrow, static_cast<int>(sizeof(narrow)),
                            nullptr, nullptr);
                        if (wrote > 0) {
                            narrow[sizeof(narrow) - 1] = '\0';
                            diag.name = narrow;
                        }
                        if (local_free != nullptr) (void)local_free(wide);
                    }
                    ::CloseHandle(th);
                }
            }
            out.push_back(std::move(diag));
        }
        entry.dwSize = sizeof(entry);
    }
    ::CloseHandle(snap);
    return out.empty() ? known : out;
}

class ScopedTelemetryThread {
public:
    ScopedTelemetryThread()
        : thread_([this]() {
              try {
                  winrt::init_apartment(winrt::apartment_type::multi_threaded);
              } catch (const winrt::hresult_error&) {
              }
              const auto tid = static_cast<std::uint32_t>(::GetCurrentThreadId());
              // Pin periodic WinRT/USB/toolhelp telemetry to the dedicated UI
              // core (Core 1) at ABOVE_NORMAL; ScopedWatchdogThread and
              // ScopedDeadManThread own Core 0 at TIME_CRITICAL so WinRT IPC or
              // USB log writes can never stall GPU-hang or UI-freeze detection.
              std::uint32_t seen_part_gen = 0;
              auto sync_affinity = [&]() {
                  const std::uint32_t gen = g_cpu_partition_gen.load(std::memory_order_acquire);
                  if (gen != seen_part_gen) {
                      seen_part_gen = gen;
                      const std::uint64_t mask = g_ui_core_mask.load(std::memory_order_relaxed);
                      if (mask != 0) {
                          (void)::SetThreadAffinityMask(::GetCurrentThread(),
                                                        static_cast<DWORD_PTR>(mask));
                      }
                  }
              };
              sync_affinity();
              (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
              (void)pthread_setname_np(pthread_self(), "telemetry");
              Steps().RegisterThread(tid, "telemetry");

              bbx::platform::StallWatchdog watchdog(
                  Steps(),
                  [](bbx::platform::Level level, const std::string& line) {
                      if (g_session.bake_progress.telemetry.active.load() && line.starts_with("telemetry:"))
                          bbx::platform::LogIndependentTelemetry(line.c_str());
                      else
                          bbx::platform::LogMirroredMessage(level, "%s", line.c_str());
                  },
                  []() { return bbx::platform::LogRecentLines(); },
                  []() { return SnapshotProcessThreads(); },
                  g_present_count.load(std::memory_order_relaxed),
                  /*threshold_samples=*/2);

              (void)QueryTelemetrySample();
              std::int64_t telemetry_accum_ms = 0;
              std::int64_t mem_cache_accum_ms = 0;
              std::int64_t heartbeat_accum_ms = 0;
              const std::int64_t telemetry_period_ms =
                  static_cast<std::int64_t>(bbx::platform::kTelemetryPeriodSeconds) * 1000;
              std::uint64_t last_sample_presents = g_present_count.load(std::memory_order_relaxed);
              unsigned slow_fps_samples = 0;
              auto last_tick = std::chrono::steady_clock::now();
              std::unique_lock<std::mutex> lock(mu_);
              while (!cv_.wait_for(
                  lock, std::chrono::milliseconds(250),
                  [this]() { return stop_; })) {
                  lock.unlock();
                  sync_affinity();
                  const auto now = std::chrono::steady_clock::now();
                  const auto tick_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                           now - last_tick)
                                           .count();
                  last_tick = now;
                  if (tick_ms > 0) {
                      telemetry_accum_ms += tick_ms;
                      mem_cache_accum_ms += tick_ms;
                      heartbeat_accum_ms += tick_ms;
                  }
                  if (mem_cache_accum_ms >= 750 && telemetry_accum_ms < telemetry_period_ms) {
                      mem_cache_accum_ms = 0;
                      (void)QueryTelemetrySample();
                  }
                  // 1 s liveness heartbeat. The launch's 100 ms boot heartbeat
                  // stops at DumpScanFinished (Steps().StopHeartbeatThread), so
                  // between step 5 and here the finest liveness line was the 5 s
                  // telemetry - and every freeze seen on hardware died inside
                  // exactly such a gap (loader.log last line 44.468 s, next
                  // telemetry due 45.578 s, neither reached). This line reads
                  // only lock-free atomics and goes through the async ring, so
                  // it never blocks this thread; its last occurrence before a
                  // freeze says whether Core 0 (beat), ui-main (ui_hb), the
                  // present loop (present_hb) and the GPU (gpu/out/lost) were
                  // still moving, which is the difference between a console
                  // wedge, an app wedge and a log wedge.
                  if (heartbeat_accum_ms >= 1000) {
                      heartbeat_accum_ms -= 1000;
                      const std::uint64_t hb_now =
                          static_cast<std::uint64_t>(::GetTickCount64());
                      const auto age_ms = [hb_now](std::uint64_t stamp) -> std::uint64_t {
                          const std::uint64_t at = stamp & ~1ull;  // stamps carry |1
                          return (at != 0 && hb_now >= at) ? hb_now - at : 0;
                      };
                      const char* gpu_name = "none";
                      std::uint64_t gpu_out = 0;
                      int gpu_lost = 0;
                      if (g_session.gpu != nullptr) {
                          gpu_name =
                              bbx::d3d12::GpuHealthName(g_session.gpu->HealthLockFree());
                          gpu_out = g_session.gpu->LastOutstandingLockFree();
                          // Latch-only read: DeviceLost() probes the fence
                          // (a driver call that blocks forever under a
                          // wedged driver) and would freeze this beat thread
                          // mid-heartbeat - the run-H silence.
                          gpu_lost = g_session.gpu->DeviceLostLockFree() ? 1 : 0;
                      }
                      // One line, two independent sinks: heartbeat.log first
                      // (its own handle - a wedged async ring or g_mutex cannot
                      // silence it), then the ring. `ph` names the present
                      // thread's exact spot, so a run that freezes ends on
                      // "ph=EndFrame_DxgiPresent" or "ph=WaitGpuMutex" instead
                      // of an age with no cause.
                      char hb_text[320];
                      const int hb_n = std::snprintf(
                          hb_text, sizeof(hb_text),
                          "heartbeat: t=%llu ms presents=%llu ui_hb=%llu ms "
                          "present_hb=%llu ms gpu=%s out=%llu lost=%d beat=%llu "
                          "ph=%s own=%s stage=%s",
                          static_cast<unsigned long long>(bbx::platform::LogElapsedMs()),
                          static_cast<unsigned long long>(
                              g_present_count.load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(
                              age_ms(g_last_ui_heartbeat_ms.load(std::memory_order_acquire))),
                          static_cast<unsigned long long>(
                              age_ms(g_last_present_tick_ms.load(std::memory_order_acquire))),
                          gpu_name, static_cast<unsigned long long>(gpu_out), gpu_lost,
                          static_cast<unsigned long long>(
                              g_deadman_beat.load(std::memory_order_relaxed)),
                          g_session.gpu != nullptr ? g_session.gpu->PresentPhase() : "no-gpu",
                          g_session.gpu != nullptr ? g_session.gpu->GpuMutexOwner()
                                                   : "no-gpu",
                          g_session.gpu != nullptr ? g_session.gpu->GpuMutexStage()
                                                   : "no-gpu");
                      if (hb_n > 0) {
                          bbx::platform::LogHeartbeatDirect(hb_text);
                          bbx::platform::LogMessage(bbx::platform::Level::kInfo, "%s", hb_text);
                      }
                  }
                  // Backup hard exit: if another thread latched a GPU hang or
                  // crash fault report and stalled inside USB FlushFileBuffers,
                  // terminate right away (LocalState logs are already flushed).
                  const std::uint64_t now_tick =
                      static_cast<std::uint64_t>(::GetTickCount64()) | 1ull;
                  const std::uint64_t hang_started =
                      g_hang_exit_started_ms.load(std::memory_order_acquire);
                  if (hang_started != 0 && now_tick >= hang_started &&
                      (now_tick - hang_started) >= 350ull) {
                      ::TerminateProcess(::GetCurrentProcess(), 1u);
                      std::_Exit(1);
                  }
                  const std::uint64_t log_halt_started = bbx::platform::LogEmergencyStartedMs();
                  if (log_halt_started != 0 && now_tick >= log_halt_started &&
                      (now_tick - log_halt_started) >= 350ull) {
                      ::TerminateProcess(::GetCurrentProcess(), 1u);
                      std::_Exit(1);
                  }
                  // Fence polling lives ONLY on the sacrificial gpu-sampler
                  // thread: PollHealthLockFree reads the fence (driver call)
                  // and froze this thread mid-loop in log-9 - beats stopped at
                  // 61.594 and the stall dump never fired. DeviceLostLockFree()
                  // is the device_lost_ latch alone; plain DeviceLost() still
                  // probes GetCompletedValue() when the latch is unset and
                  // would freeze this beat thread under a wedged driver
                  // (run-H: beats stopped at 133.531 with no other cause).
                  if (GuestActiveForWatchdog() && g_session.gpu != nullptr &&
                      g_session.gpu->DeviceLostLockFree()) {
                      EmergencyExitOnGpuHang(
                          "watchdog: GPU halt latch set (telemetry) while guest is running",
                          nullptr);
                  }
                  if (telemetry_accum_ms >= telemetry_period_ms) {
                      telemetry_accum_ms = 0;
                      mem_cache_accum_ms = 0;
                      bbx::platform::TelemetrySample sample = QueryTelemetrySample();
                      if (g_session.bake_progress.telemetry.active.load()) {
                          char bake[900];
                          g_session.bake_progress.telemetry.Format(bake, sizeof(bake));
                          sample.bake_detail = bake;
                      }
                      const bool stalled = watchdog.OnSample(sample);
                      const std::uint64_t delta_presents =
                          sample.presents >= last_sample_presents
                              ? (sample.presents - last_sample_presents)
                              : 0;
                      last_sample_presents = sample.presents;
                      if (bbx::bridge::Running() && sample.visible && delta_presents < 5u) {
                          ++slow_fps_samples;
                      } else {
                          slow_fps_samples = 0;
                      }
                      if (bbx::bridge::Running() && (stalled || slow_fps_samples >= 2u)) {
                          char stall_msg[256];
                          std::snprintf(
                              stall_msg, sizeof(stall_msg),
                              "watchdog: presents stalled/crawling (delta=%llu in 5s, ram=%llu/%llu MiB)",
                              static_cast<unsigned long long>(delta_presents),
                              static_cast<unsigned long long>(sample.used_mib),
                              static_cast<unsigned long long>(sample.limit_mib));
                          EmergencyExitOnGpuHang(stall_msg, nullptr);
                      }
                  }
                  lock.lock();
              }

              Steps().UnregisterThread(tid);
          }) {}

    ~ScopedTelemetryThread() { Stop(); }

    ScopedTelemetryThread(const ScopedTelemetryThread&) = delete;
    ScopedTelemetryThread& operator=(const ScopedTelemetryThread&) = delete;

    void Stop() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::thread thread_;
};

// Dedicated 2nd-stage dead-man's-switch thread pinned to Core 0 at
// THREAD_PRIORITY_TIME_CRITICAL (fallback HIGHEST). Performs ZERO I/O, ZERO
// locks, ZERO WinRT, ZERO logging, and ZERO heap allocation — its sole job is
// to terminate the process within 350 ms if ScopedWatchdogThread, ui-main, or
// FatalFlushAndTerminate() ever blocks inside disk/USB FlushFileBuffers during
// an emergency shutdown.
class ScopedDeadManThread {
public:
    ScopedDeadManThread()
        : thread_([this]() {
              std::uint32_t seen_part_gen = 0;
              auto sync_affinity = [&]() {
                  const std::uint32_t gen = g_cpu_partition_gen.load(std::memory_order_acquire);
                  if (gen != seen_part_gen) {
                      seen_part_gen = gen;
                      const std::uint64_t mask =
                          g_watchdog_core_mask.load(std::memory_order_relaxed);
                      if (mask != 0) {
                          (void)::SetThreadAffinityMask(::GetCurrentThread(),
                                                        static_cast<DWORD_PTR>(mask));
                      }
                  }
              };
              sync_affinity();
              SetWatchdogPriorityCurrentThread();
              (void)pthread_setname_np(pthread_self(), "deadman");

              while (!stop_.load(std::memory_order_acquire)) {
                  ::Sleep(100);
                  if (stop_.load(std::memory_order_acquire)) break;
                  // Zero-I/O liveness proof for the heartbeat and `/health`.
                  g_deadman_beat.fetch_add(1, std::memory_order_relaxed);
                  sync_affinity();
                  const std::uint64_t now_ms =
                      static_cast<std::uint64_t>(::GetTickCount64()) | 1ull;
                  const std::uint64_t hang_started =
                      g_hang_exit_started_ms.load(std::memory_order_acquire);
                  if (hang_started != 0 && now_ms >= hang_started &&
                      (now_ms - hang_started) >= 350ull) {
                      ::TerminateProcess(::GetCurrentProcess(), 1u);
                      std::_Exit(1);
                  }
                  const std::uint64_t log_halt_started =
                      bbx::platform::LogEmergencyStartedMs();
                  if (log_halt_started != 0 && now_ms >= log_halt_started &&
                      (now_ms - log_halt_started) >= 350ull) {
                      ::TerminateProcess(::GetCurrentProcess(), 1u);
                      std::_Exit(1);
                  }
              }
          }) {}

    ~ScopedDeadManThread() { Stop(); }
    ScopedDeadManThread(const ScopedDeadManThread&) = delete;
    ScopedDeadManThread& operator=(const ScopedDeadManThread&) = delete;

    void Stop() {
        stop_.store(true, std::memory_order_release);
        if (thread_.joinable()) thread_.join();
    }

private:
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

// Dedicated 100% lock-free, allocation-free, WinRT-free hardware freeze
// watchdog pinned to Core 0 at THREAD_PRIORITY_TIME_CRITICAL (fallback HIGHEST).
// Unlike ScopedTelemetryThread, this loop NEVER touches log_mutex, SRWLock,
// std::mutex, condition_variable, WinRT MemoryManager IPC,
// CreateToolhelp32Snapshot, Steps(), or the C++ heap. If emergency log flushing
// inside EmergencyExitOnGpuHang ever stalls, ScopedDeadManThread (separate
// Core-0 thread with zero I/O) kills the process after 350 ms.
class ScopedWatchdogThread {
public:
    ScopedWatchdogThread()
        : thread_([this]() {
              std::uint32_t seen_part_gen = 0;
              auto sync_affinity = [&]() {
                  const std::uint32_t gen = g_cpu_partition_gen.load(std::memory_order_acquire);
                  if (gen != seen_part_gen) {
                      seen_part_gen = gen;
                      const std::uint64_t mask =
                          g_watchdog_core_mask.load(std::memory_order_relaxed);
                      if (mask != 0) {
                          (void)::SetThreadAffinityMask(::GetCurrentThread(),
                                                        static_cast<DWORD_PTR>(mask));
                      }
                  }
              };
              sync_affinity();
              SetWatchdogPriorityCurrentThread();
              (void)pthread_setname_np(pthread_self(), "watchdog");
              std::uint64_t last_tick_ms =
                  static_cast<std::uint64_t>(::GetTickCount64()) | 1ull;
              bool ui_armed = false;
              std::uint64_t armed_since_ms = 0;

              while (!stop_.load(std::memory_order_acquire)) {
                  ::Sleep(250);
                  if (stop_.load(std::memory_order_acquire)) break;
                  sync_affinity();

                  const std::uint64_t now_ms =
                      static_cast<std::uint64_t>(::GetTickCount64()) | 1ull;
                  const std::uint64_t tick_ms =
                      now_ms >= last_tick_ms ? (now_ms - last_tick_ms) : 0;
                  last_tick_ms = now_ms;

                  // 1. 350 ms backup kill if EmergencyExitOnGpuHang or
                  //    FatalFlushAndTerminate stalls inside USB FlushFileBuffers.
                  const std::uint64_t hang_started =
                      g_hang_exit_started_ms.load(std::memory_order_acquire);
                  if (hang_started != 0 && now_ms >= hang_started &&
                      (now_ms - hang_started) >= 350ull) {
                      ::TerminateProcess(::GetCurrentProcess(), 1u);
                      std::_Exit(1);
                  }
                  const std::uint64_t log_halt_started =
                      bbx::platform::LogEmergencyStartedMs();
                  if (log_halt_started != 0 && now_ms >= log_halt_started &&
                      (now_ms - log_halt_started) >= 350ull) {
                      ::TerminateProcess(::GetCurrentProcess(), 1u);
                      std::_Exit(1);
                  }

                  const bool guest_active = GuestActiveForWatchdog();
                  // 2. OS memory/pagefile thrash detector (250 ms sleep delayed >= 6 s).
                  if (guest_active && tick_ms >= 6000ull) {
                      char thrash_msg[192];
                      std::snprintf(
                          thrash_msg, sizeof(thrash_msg),
                          "watchdog: OS thrashing detected (HIGHEST tick took %llu ms)",
                          static_cast<unsigned long long>(tick_ms));
                      EmergencyExitOnGpuHang(thrash_msg, nullptr);
                  }

                  // 3. Atomic halt-latch check ONLY. The old fence poll here
                  // (PollHealthLockFree -> GetCompletedValue) is a driver call:
                  // in log-9 it froze this very loop at t=62.3, so item 4 never
                  // ran, no kill line was ever written, and the app sat frozen.
                  // Fence sampling lives on the sacrificial gpu-sampler thread;
                  // this loop must stay scheduler-and-driver-free forever.
                  // DeviceLostLockFree() = the device_lost_ latch only.
                  // DeviceLost() also probes GetCompletedValue() whenever the
                  // latch is unset - a driver call that blocks forever under a
                  // wedged driver. This loop must stay scheduler-and-driver-free
                  // forever; the fence read here froze the watchdog in run-H
                  // (owner=MemWrite from 133.688, no kill line at all).
                  if (guest_active && g_display_ready.load(std::memory_order_acquire) &&
                      g_session.gpu != nullptr && g_session.gpu->DeviceLostLockFree()) {
                      EmergencyExitOnGpuHang(
                          "watchdog: GPU halt latch set while guest is running", nullptr);
                  }

                  // 4b. gpu_mutex held too long: the skip-spin blind spot.
                  //     ui-main can keep pumping heartbeats while every
                  //     Present skips behind a wedged holder, so item 4's
                  //     silence verdict never fires (run-H: owner=MemWrite
                  //     from 133.688, skips=1/2 logged, heartbeats fresh,
                  //     no kill line in any file). Same two-tier ceiling as
                  //     item 4; the kill line carries owner + MemWrite stage
                  //     + held ms + skips via EmergencyExitOnGpuHang.
                  if (guest_active && g_session.gpu != nullptr) {
                      const std::uint64_t held_since =
                          g_session.gpu->GpuMutexHeldSinceMs();
                      if (held_since != 0 && now_ms > held_since) {
                          const std::uint64_t held_ms = now_ms - held_since;
                          std::uint64_t hold_threshold_ms = bbx::d3d12::kUiPresentWatchdogMs;
                          const char* owner = g_session.gpu->GpuMutexOwner();
                          // own=Present is the never-returning Present class:
                          // the in-thread max_present_ms_abort check runs only
                          // AFTER Present() returns, so it gets the fast
                          // 1500 ms ceiling (also under the TDR ~2 s line)
                          // instead of the two-tier 3000/6000.
                          if (owner != nullptr && std::strcmp(owner, "Present") == 0) {
                              hold_threshold_ms = bbx::d3d12::kPresentInFlightAbortMs;
                          } else if (g_session.gpu->HealthLockFree() ==
                                         bbx::d3d12::GpuHealth::kIdle &&
                                     g_session.gpu->LastOutstandingLockFree() == 0) {
                              hold_threshold_ms = 6000;
                          }
                          if (held_ms > hold_threshold_ms) {
                              char hold_msg[256];
                              std::snprintf(
                                  hold_msg, sizeof(hold_msg),
                                  "watchdog: gpu_mutex held >%llu ms (owner=%s, "
                                  "stage=%s, held=%llu ms, skips=%llu)",
                                  static_cast<unsigned long long>(hold_threshold_ms),
                                  g_session.gpu->GpuMutexOwner(),
                                  g_session.gpu->GpuMutexStage(),
                                  static_cast<unsigned long long>(held_ms),
                                  static_cast<unsigned long long>(
                                      g_session.gpu->GpuMutexPresentSkips()));
                              EmergencyExitOnGpuHang(hold_msg, nullptr);
                          }
                      }
                  }

                  // 4c. 1500 ms independent hard-abort, driver-free (the
                  //     71.563 s freeze: Present()/the first submit wedged and
                  //     NOTHING after it - not even a heartbeat - ever reached
                  //     disk, because every in-thread check runs only after the
                  //     call returns and the sacrificial gpu-sampler dies with a
                  //     wedged driver). Atomic reads only; the dump is
                  //     EmergencyExitOnGpuHang (newest-16 submit ring +
                  //     ph/own/stage + health with draw/dispatch counters,
                  //     ring drained and FlushFileBuffers'd to loader.log /
                  //     errors.log / crash.log) then TerminateProcess - all
                  //     before the Xbox TDR (~2 s) can wedge the whole console
                  //     (Q64) the way this run did.
                  if (guest_active && g_session.gpu != nullptr) {
                      const std::uint64_t present_in_ms =
                          bbx::d3d12::DxgiPresentInFlightMs();
                      if (present_in_ms > bbx::d3d12::kPresentInFlightAbortMs) {
                          char pres_msg[224];
                          std::snprintf(
                              pres_msg, sizeof(pres_msg),
                              "watchdog: DXGI Present in-flight >%llu ms "
                              "(in=%llu ms, phase=%s)",
                              static_cast<unsigned long long>(
                                  bbx::d3d12::kPresentInFlightAbortMs),
                              static_cast<unsigned long long>(present_in_ms),
                              g_session.gpu->PresentPhase());
                          EmergencyExitOnGpuHang(pres_msg, nullptr);
                      }
                      const std::uint64_t fence_silent_ms =
                          g_session.gpu->LastSilentMsLockFree();
                      if (fence_silent_ms > bbx::d3d12::kFenceSilentAbortMs &&
                          g_session.gpu->LastOutstandingLockFree() > 0) {
                          char fence_msg[256];
                          std::snprintf(
                              fence_msg, sizeof(fence_msg),
                              "watchdog: GPU submit/fence silent >%llu ms with "
                              "work outstanding (silent=%llu ms, out=%llu, "
                              "owner=%s, stage=%s)",
                              static_cast<unsigned long long>(
                                  bbx::d3d12::kFenceSilentAbortMs),
                              static_cast<unsigned long long>(fence_silent_ms),
                              static_cast<unsigned long long>(
                                  g_session.gpu->LastOutstandingLockFree()),
                              g_session.gpu->GpuMutexOwner(),
                              g_session.gpu->GpuMutexStage());
                          EmergencyExitOnGpuHang(fence_msg, nullptr);
                      }
                  }

                  // 4. 100% lock-free UI heartbeat & present stall check.
                  //    Disk/USB shader-cache I/O and cold PSO compilation run
                  //    outside gpu_mutex, so Present() acquires gpu_mutex within
                  //    1 frame; ceiling is two-tier: 3,000 ms busy GPU (fast-die
                  //    wedge class), 6,000 ms GPU idle (recoverable compositor
                  //    stalls measured at 3.6-4.1 s - run G's evidence).
                  const bool visible = g_app_visible.load(std::memory_order_acquire);
                  if (guest_active && visible) {
                      if (!ui_armed) {
                          ui_armed = true;
                          armed_since_ms = now_ms;
                      }
                      const std::uint64_t last_hb =
                          g_last_ui_heartbeat_ms.load(std::memory_order_acquire);
                      const std::uint64_t last_pres =
                          g_last_present_tick_ms.load(std::memory_order_acquire);
                      // Ceiling policy, two tiers. Busy GPU (real wedge class,
                      // runs A-C): 3,000 ms - those killed the console in
                      // <=1.5 s, so die fast and flush. GPU IDLE: 6,000 ms -
                      // the idle stalls are the compositor class (log-2:
                      // raw DXGI Present blocked >=3.5 s with fence
                      // 2857/2857 complete, DO_NOT_WAIT already set, no
                      // timeout API exists for a kernel-stuck Present) and
                      // they measurably RECOVER at 3.6-4.1 s (run D's system
                      // logged at +4.1 s; log-2's storage was alive at 65.5)
                      // - the old 3,500 ms killed exactly at the recovery
                      // edge, turning a survivable console hiccup into an app
                      // death. 6,000 covers the measured recovery with grace
                      // and stays 4 s under the 10 s Dev-Mode danger (Q64).
                      std::uint64_t threshold_ms = bbx::d3d12::kUiPresentWatchdogMs;
                      if (g_session.gpu != nullptr &&
                          g_session.gpu->HealthLockFree() == bbx::d3d12::GpuHealth::kIdle &&
                          g_session.gpu->LastOutstandingLockFree() == 0) {
                          threshold_ms = 6000;
                      }
                      const bbx::d3d12::UiPresentWatchdogVerdict v =
                          bbx::d3d12::EvaluateUiPresentWatchdog(now_ms, last_hb, last_pres,
                                                                armed_since_ms, threshold_ms);
                      if (v.stalled) {
                          char stall_msg[256];
                          std::snprintf(
                              stall_msg, sizeof(stall_msg),
                              "watchdog: UI/present stalled >%llu ms (ui_silent=%llu ms, "
                              "present_silent=%llu ms, presents=%llu)",
                              static_cast<unsigned long long>(threshold_ms),
                              static_cast<unsigned long long>(v.ui_silent_ms),
                              static_cast<unsigned long long>(v.present_silent_ms),
                              static_cast<unsigned long long>(
                                  g_present_count.load(std::memory_order_relaxed)));
                          EmergencyExitOnGpuHang(stall_msg, nullptr);
                      }
                  } else {
                      ui_armed = false;
                      armed_since_ms = 0;
                  }
              }
          }) {}

    ~ScopedWatchdogThread() { Stop(); }
    ScopedWatchdogThread(const ScopedWatchdogThread&) = delete;
    ScopedWatchdogThread& operator=(const ScopedWatchdogThread&) = delete;

    void Stop() {
        stop_.store(true, std::memory_order_release);
        if (thread_.joinable()) thread_.join();
    }

private:
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

// Sacrificial fence sampler: the ONLY thread that polls the D3D12 fence for
// health (PollHealthLockFree -> GetCompletedValue, a driver call) and the
// only non-submit thread that can fire the stall dump. If the driver wedges
// (log-9, t~62.3), THIS thread freezes and nothing else does: heartbeat
// beats, the watchdog kill check and the dead-man are driver-free by
// construction (atomic latches only). While the system is healthy it keeps
// the health caches fresh and fires stall dumps every 250 ms.
class ScopedGpuSamplerThread {
public:
    ScopedGpuSamplerThread()
        : thread_([this]() {
              (void)pthread_setname_np(pthread_self(), "gpu-sampler");
              while (!stop_.load(std::memory_order_acquire)) {
                  if (g_session.gpu != nullptr) {
                      g_session.gpu->PollHealthLockFree();
                  }
                  ::Sleep(250);
              }
          }) {}
    ~ScopedGpuSamplerThread() { Stop(); }
    void Stop() {
        stop_.store(true, std::memory_order_release);
        if (thread_.joinable()) thread_.join();
    }
    ScopedGpuSamplerThread(const ScopedGpuSamplerThread&) = delete;
    ScopedGpuSamplerThread& operator=(const ScopedGpuSamplerThread&) = delete;

private:
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

// 1 s pre-acquisition gate/blocker monitor (Point 3): while display acquisition
// has not yet entered or completed, logs the step gate, ready/entered flags,
// visibility state, stored CoreWindow presence, and whatever call or wait
// primitive `ui-main` is currently blocked on.
class ScopedAcquireWatch {
public:
    ScopedAcquireWatch()
        : thread_([this]() {
              const std::uint64_t gmask = g_guest_core_mask.load(std::memory_order_acquire);
              if (gmask != 0) {
                  (void)::SetThreadAffinityMask(::GetCurrentThread(),
                                                static_cast<DWORD_PTR>(gmask));
              }
              (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
              const auto tid = static_cast<std::uint32_t>(::GetCurrentThreadId());
              (void)pthread_setname_np(pthread_self(), "acquire-watch");
              Steps().RegisterThread(tid, "acquire-watch");

              std::unique_lock<std::mutex> lock(mu_);
              while (!cv_.wait_for(
                  lock, std::chrono::milliseconds(bbx::platform::kAcquireGatePeriodMs),
                  [this]() { return stop_ || g_display_ready.load(std::memory_order_relaxed); })) {
                  lock.unlock();
                  bbx::platform::AcquireGateSnapshot gate;
                  gate.acquire_entered =
                      g_display_acquire_entered.load(std::memory_order_relaxed);
                  gate.display_ready = g_display_ready.load(std::memory_order_relaxed);
                  gate.stored_window_present =
                      (g_stored_window_abi.load(std::memory_order_relaxed) != nullptr);
                  gate.visible = g_app_visible.load(std::memory_order_relaxed);
                  gate.visibility_events =
                      g_visibility_events.load(std::memory_order_relaxed);
                  const char* blocker = g_ui_blocker.load(std::memory_order_relaxed);
                  gate.ui_blocker = blocker != nullptr ? blocker : "none";
                  // A static string owned by the display code, so reading it here
                  // cannot race a std::string assignment on ui-main.
                  const char* fault = g_display_fault.load(std::memory_order_relaxed);
                  gate.fault = fault != nullptr ? fault : "";
                  const std::string line =
                      bbx::platform::FormatAcquireGateLine(Steps().SnapshotStep(), gate);
                  bbx::platform::LogMirroredMessage(bbx::platform::Level::kWarn, "%s",
                                                    line.c_str());
                  lock.lock();
              }

              Steps().UnregisterThread(tid);
          }) {}

    ~ScopedAcquireWatch() { Stop(); }

    ScopedAcquireWatch(const ScopedAcquireWatch&) = delete;
    ScopedAcquireWatch& operator=(const ScopedAcquireWatch&) = delete;

    void Stop() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::thread thread_;
};

// The player's controller, read from WinRT. There is no SDL pad: SDL never
// initialises on this target, and Windows.Gaming.Input is what the console
// actually exposes to a packaged app.
bbx::platform::ButtonMask MaskFromPad() {
    using bbx::platform::Bit;
    using winrt::Windows::Gaming::Input::GameControllerSwitchPosition;
    using winrt::Windows::Gaming::Input::Gamepad;
    using winrt::Windows::Gaming::Input::GamepadButtons;
    using winrt::Windows::Gaming::Input::RawGameController;
    bbx::platform::ButtonMask mask = 0;
    try {
        Gamepad pad{nullptr};
        RawGameController raw_pad{nullptr};
        // Landmine #63: read the event-cached agile controller handle instead of
        // calling `Gamepad::Gamepads()` / `RawGameController::RawGameControllers()`
        // on `ui-main` (ASTA) every frame.
        bbx::platform::GamepadCache::Instance().Primary(&pad, &raw_pad);
        if (pad) {
            const GamepadButtons buttons = pad.GetCurrentReading().Buttons;
            const auto has = [buttons](GamepadButtons flag) {
                return (buttons & flag) == flag;
            };
            if (has(GamepadButtons::A)) mask |= Bit(Pad::kSouth);
            if (has(GamepadButtons::B)) mask |= Bit(Pad::kEast);
            if (has(GamepadButtons::X)) mask |= Bit(Pad::kWest);
            if (has(GamepadButtons::Y)) mask |= Bit(Pad::kNorth);
            if (has(GamepadButtons::View)) mask |= Bit(Pad::kView);
            if (has(GamepadButtons::Menu)) mask |= Bit(Pad::kMenu);
            if (has(GamepadButtons::LeftThumbstick)) mask |= Bit(Pad::kLeftStick);
            if (has(GamepadButtons::RightThumbstick)) mask |= Bit(Pad::kRightStick);
            if (has(GamepadButtons::LeftShoulder)) mask |= Bit(Pad::kLeftBumper);
            if (has(GamepadButtons::RightShoulder)) mask |= Bit(Pad::kRightBumper);
            if (has(GamepadButtons::DPadUp)) mask |= Bit(Pad::kDpadUp);
            if (has(GamepadButtons::DPadDown)) mask |= Bit(Pad::kDpadDown);
            if (has(GamepadButtons::DPadLeft)) mask |= Bit(Pad::kDpadLeft);
            if (has(GamepadButtons::DPadRight)) mask |= Bit(Pad::kDpadRight);
        } else if (raw_pad) {
            const std::uint32_t btn_count =
                static_cast<std::uint32_t>(std::clamp(raw_pad.ButtonCount(), 0, 32));
            const std::uint32_t sw_count =
                static_cast<std::uint32_t>(std::clamp(raw_pad.SwitchCount(), 0, 8));
            const std::uint32_t ax_count =
                static_cast<std::uint32_t>(std::clamp(raw_pad.AxisCount(), 0, 16));
            bool btns[32]{};
            GameControllerSwitchPosition sws[8]{};
            double axs[16]{};
            (void)raw_pad.GetCurrentReading(
                winrt::array_view<bool>(btns, btns + btn_count),
                winrt::array_view<GameControllerSwitchPosition>(sws, sws + sw_count),
                winrt::array_view<double>(axs, axs + ax_count));
            const auto b = [&btns, btn_count](std::uint32_t idx) {
                return idx < btn_count && btns[idx];
            };
            if (b(0)) mask |= Bit(Pad::kSouth);
            if (b(1)) mask |= Bit(Pad::kEast);
            if (b(2)) mask |= Bit(Pad::kWest);
            if (b(3)) mask |= Bit(Pad::kNorth);
            if (b(4)) mask |= Bit(Pad::kLeftBumper);
            if (b(5)) mask |= Bit(Pad::kRightBumper);
            if (b(6)) mask |= Bit(Pad::kView);
            if (b(7)) mask |= Bit(Pad::kMenu);
            if (b(8)) mask |= Bit(Pad::kLeftStick);
            if (b(9)) mask |= Bit(Pad::kRightStick);
            if (sw_count > 0) {
                switch (sws[0]) {
                case GameControllerSwitchPosition::Up: mask |= Bit(Pad::kDpadUp); break;
                case GameControllerSwitchPosition::UpRight:
                    mask |= Bit(Pad::kDpadUp) | Bit(Pad::kDpadRight);
                    break;
                case GameControllerSwitchPosition::Right: mask |= Bit(Pad::kDpadRight); break;
                case GameControllerSwitchPosition::DownRight:
                    mask |= Bit(Pad::kDpadDown) | Bit(Pad::kDpadRight);
                    break;
                case GameControllerSwitchPosition::Down: mask |= Bit(Pad::kDpadDown); break;
                case GameControllerSwitchPosition::DownLeft:
                    mask |= Bit(Pad::kDpadDown) | Bit(Pad::kDpadLeft);
                    break;
                case GameControllerSwitchPosition::Left: mask |= Bit(Pad::kDpadLeft); break;
                case GameControllerSwitchPosition::UpLeft:
                    mask |= Bit(Pad::kDpadUp) | Bit(Pad::kDpadLeft);
                    break;
                default: break;
                }
            }
        }
    } catch (...) {
    }
    return mask;
}

int ParseIntClamped(const std::string& s, int fallback, int lo, int hi) {
    if (s.empty()) return fallback;
    char* end = nullptr;
    const long val = std::strtol(s.c_str(), &end, 10);
    if (end == s.c_str() || (end != nullptr && *end != '\0')) return fallback;
    if (val < static_cast<long>(lo)) return lo;
    if (val > static_cast<long>(hi)) return hi;
    return static_cast<int>(val);
}

int RenderWidthForMode(int mode) {
    if (mode == 1) return 1600;
    if (mode == 2) return 1280;
    if (mode >= 3) return 960;
    return 1920;
}

int RenderHeightForMode(int mode) {
    if (mode == 1) return 900;
    if (mode == 2) return 720;
    if (mode >= 3) return 540;
    return 1080;
}

const char* RenderResShortLabel(int mode) {
    if (mode == 1) return "900P";
    if (mode == 2) return "720P";
    if (mode >= 3) return "540P";
    return "1080P";
}

const char* ShadowResLabel(int tier) {
    if (tier <= 0) return "LOWEST";
    if (tier == 1) return "LOW";
    if (tier >= 3) return "HIGH";
    return "DEFAULT";
}

std::string LodBiasLabel(int bias) {
    if (bias <= -2) return "-2 (FINEST)";
    if (bias == -1) return "-1 (SHARP)";
    if (bias == 0) return "0 (DEFAULT)";
    if (bias == 1) return "+1 (FAST)";
    return "+2 (COARSEST)";
}

void SyncBridgeSettings() {
    bbx::bridge::ConsoleSettings cfg;
    cfg.fps_cap = g_session.model.fps_cap >= 60 ? 60 : 30;
    cfg.render_width = RenderWidthForMode(g_session.model.render_res_mode);
    cfg.render_height = RenderHeightForMode(g_session.model.render_res_mode);
    cfg.vsync = g_session.model.vsync;
    cfg.skip_logos = g_session.model.skip_logos;
    cfg.enhancements = g_session.model.enhancements;
    cfg.performance_mode = g_session.model.performance_mode;
    cfg.ssao = g_session.model.ssao;
    cfg.anti_alias = g_session.model.anti_alias;
    cfg.dynamic_shadows = g_session.model.dynamic_shadows;
    cfg.shadow_resolution = std::clamp(g_session.model.shadow_resolution, 0, 3);
    cfg.lod_bias = std::clamp(g_session.model.lod_bias, -2, 2);
    cfg.chromatic_aberration = g_session.model.chromatic_aberration;
    cfg.motion_blur = g_session.model.motion_blur;
    cfg.depth_of_field = g_session.model.depth_of_field;
    cfg.vignette = g_session.model.vignette;
    cfg.fov_scale = static_cast<float>(g_session.model.fov_percent) / 100.0f;
    cfg.camera_distance_scale = static_cast<float>(g_session.model.camera_distance_percent) / 100.0f;
    cfg.stick_deadzone = static_cast<float>(g_session.model.stick_deadzone_percent) / 100.0f;
    cfg.camera_sensitivity_percent = g_session.model.camera_sensitivity_percent;
    cfg.invert_camera_x = g_session.model.invert_camera_x;
    cfg.invert_camera_y = g_session.model.invert_camera_y;
    cfg.master_volume_percent = g_session.model.master_volume_percent;
    bbx::bridge::ApplyConsoleSettings(cfg);
}

void ApplySafeSeriesSDefaults() {
    g_session.model.fps_cap = 30;
    // Series S safe default: 1280x720 (720p) to stay comfortably inside the
    // ~5 GiB Dev Mode UWP memory ceiling, or 960x540 (540p) in Safe Mode.
    g_session.model.render_res_mode = bbx::platform::InSafeMode() ? 3 : 2;
    g_session.model.vsync = true;
    g_session.model.allow_tearing = false;
    g_session.model.perf_hud = false;
    g_session.model.sharp_upscale = true;
    g_session.model.performance_mode = true;
    g_session.model.ssao = false;
    g_session.model.anti_alias = true;
    g_session.model.dynamic_shadows = false;
    g_session.model.shadow_resolution = 1;
    g_session.model.lod_bias = 1;
    g_session.model.chromatic_aberration = false;
    g_session.model.motion_blur = false;
    g_session.model.depth_of_field = false;
    g_session.model.vignette = false;
    g_session.model.fov_percent = 100;
    g_session.model.camera_distance_percent = 100;
    g_session.model.stick_deadzone_percent = 10;
    g_session.model.camera_sensitivity_percent = 100;
    g_session.model.invert_camera_x = false;
    g_session.model.invert_camera_y = false;
    g_session.model.master_volume_percent = 100;
    g_session.model.reserve_os_cores = static_cast<int>(bbx::core::kDefaultReserveOsCores);
    g_session.model.guest_max_cores = static_cast<int>(bbx::core::kDefaultGuestMaxCores);
    g_session.model.max_cp_backlog = static_cast<int>(bbx::core::kDefaultMaxCpBacklog);
    g_session.model.max_present_ms_abort =
        static_cast<int>(bbx::core::kDefaultMaxPresentMsAbort);
    g_session.model.io_read_mb_per_s = 0;
}

void LoadHunterName() {
    std::string raw;
    if (!bbx::platform::ReadText(bbx::platform::Local("hunter-name.txt"), raw)) {
        g_session.model.hunter_name.clear();
        return;
    }
    while (!raw.empty() &&
           (raw.back() == '\r' || raw.back() == '\n' || raw.back() == ' ' || raw.back() == '\t')) {
        raw.pop_back();
    }
    std::size_t first = 0;
    while (first < raw.size() && (raw[first] == ' ' || raw[first] == '\t')) ++first;
    std::string trimmed = raw.substr(first);
    if (trimmed.size() > 16u) trimmed.resize(16u);
    g_session.model.hunter_name = std::move(trimmed);
}

void SaveLayoutSettings() {
    static std::mutex save_mu;
    std::lock_guard<std::mutex> lock(save_mu);
    const std::string path = bbx::platform::Local("bbxbox.ini");
    // IniSet returns false when a key's value is unchanged; never short-circuit
    // across keys with && or later toggled settings will be skipped.
    (void)bbx::platform::IniSet(g_session.ini_text, "dump", "path", g_session.layout.base_path);
    (void)bbx::platform::IniSet(g_session.ini_text, "dump", "token", g_session.usb_token);
    (void)bbx::platform::IniSet(g_session.ini_text, "dump", "patch_path", g_session.layout.patch_path);
    (void)bbx::platform::IniSet(g_session.ini_text, "dump", "patch_token", g_session.patch_token);
    (void)bbx::platform::IniSet(g_session.ini_text, "dump", "use_patch", g_session.layout.use_patch ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "dump", "mods", g_session.model.mods_enabled ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "dump", "modded_eboot",
                                g_session.model.modded_eboot_ok ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "video", "fps_cap",
                                g_session.model.fps_cap >= 60 ? "60" : "30");
    (void)bbx::platform::IniSet(g_session.ini_text, "video", "render_res_mode",
                                std::to_string(std::clamp(g_session.model.render_res_mode, 0, 3)));
    (void)bbx::platform::IniSet(g_session.ini_text, "video", "vsync", g_session.model.vsync ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "video", "allow_tearing",
                                g_session.model.allow_tearing ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "video", "pacing_v2", "1");
    (void)bbx::platform::IniSet(g_session.ini_text, "video", "sharp_upscale",
                                g_session.model.sharp_upscale ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "video", "perf_hud",
                                g_session.model.perf_hud ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "gameplay", "skip_logos",
                                g_session.model.skip_logos ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "gameplay", "enhancements",
                                g_session.model.enhancements ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "gameplay", "auto_backup_saves",
                                g_session.model.auto_backup_saves ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "graphics", "performance_mode",
                                g_session.model.performance_mode ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "graphics", "ssao",
                                g_session.model.ssao ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "graphics", "anti_alias",
                                g_session.model.anti_alias ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "graphics", "dynamic_shadows",
                                g_session.model.dynamic_shadows ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "graphics", "shadow_resolution",
                                std::to_string(std::clamp(g_session.model.shadow_resolution, 0, 3)));
    (void)bbx::platform::IniSet(g_session.ini_text, "graphics", "lod_bias",
                                std::to_string(std::clamp(g_session.model.lod_bias, -2, 2)));
    (void)bbx::platform::IniSet(g_session.ini_text, "graphics", "chromatic_aberration",
                                g_session.model.chromatic_aberration ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "graphics", "motion_blur",
                                g_session.model.motion_blur ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "graphics", "depth_of_field",
                                g_session.model.depth_of_field ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "graphics", "vignette",
                                g_session.model.vignette ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "graphics", "fov_percent",
                                std::to_string(g_session.model.fov_percent));
    (void)bbx::platform::IniSet(g_session.ini_text, "graphics", "camera_distance_percent",
                                std::to_string(g_session.model.camera_distance_percent));
    (void)bbx::platform::IniSet(g_session.ini_text, "controls", "stick_deadzone_percent",
                                std::to_string(g_session.model.stick_deadzone_percent));
    (void)bbx::platform::IniSet(g_session.ini_text, "controls", "camera_sensitivity_percent",
                                std::to_string(g_session.model.camera_sensitivity_percent));
    (void)bbx::platform::IniSet(g_session.ini_text, "controls", "invert_camera_x",
                                g_session.model.invert_camera_x ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "controls", "invert_camera_y",
                                g_session.model.invert_camera_y ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "audio", "master_volume_percent",
                                std::to_string(g_session.model.master_volume_percent));
    (void)bbx::platform::IniSet(g_session.ini_text, "xbox", "reserve_os_cores",
                                std::to_string(g_session.model.reserve_os_cores));
    (void)bbx::platform::IniSet(g_session.ini_text, "xbox", "guest_max_cores",
                                std::to_string(g_session.model.guest_max_cores));
    (void)bbx::platform::IniSet(g_session.ini_text, "xbox", "max_cp_backlog",
                                std::to_string(g_session.model.max_cp_backlog));
    (void)bbx::platform::IniSet(g_session.ini_text, "xbox", "max_present_ms_abort",
                                std::to_string(g_session.model.max_present_ms_abort));
    (void)bbx::platform::IniSet(g_session.ini_text, "xbox", "io_read_mb_per_s",
                                std::to_string(g_session.model.io_read_mb_per_s));
    (void)bbx::platform::IniSet(g_session.ini_text, "debug", "telemetry_visible",
                                g_session.model.telemetry_visible ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "debug", "verbose_logging",
                                g_session.model.verbose_logging ? "1" : "0");
    (void)bbx::platform::IniSet(g_session.ini_text, "debug", "safe_mode_next_boot",
                                g_session.model.safe_mode_next_boot ? "1" : "0");
    g_session.ini = bbx::platform::ParseIni(g_session.ini_text);
    if (!bbx::platform::WriteText(path, g_session.ini_text)) {
        bbx::platform::LogMessage(bbx::platform::Level::kWarn, "could not write %s", path.c_str());
    }
}

// `<dump>\mods`: the overlay the player drops loose files into. Asked of the
// dump's own root each time the launcher is rebuilt, through the host-fs seam,
// because the folder may be on a stick that was granted a minute ago.
void RefreshModsOverlay() {
    const std::string& root = g_session.layout.base_path;
    if (root.empty()) {
        g_session.model.mods_present = false;
        return;
    }
    // The detection is the same question the dump scanner asks ("is there a
    // directory at this path"), so it goes through the same seam - `DumpFs`
    // wraps `bbx::hostfs` on the console and the test harness's map in a test.
    const std::string mods = root + "\\mods";
    const bbx::platform::DumpFs fs = bbx::platform::MakeDumpFs();
    const bool present = fs.is_dir && fs.is_dir(mods);
    if (present != g_session.model.mods_present) {
        bbx::platform::LogF("mods overlay: %s at %s", present ? "present" : "absent", mods.c_str());
    }
    g_session.model.mods_present = present;
}

std::vector<std::string> CacheSearchDirs() {
    std::vector<std::string> dirs;
    dirs.push_back(bbx::platform::Local("data"));
    if (!g_session.layout.base_path.empty()) {
        const std::string& eboot_dir = g_session.layout.CanRunPatched() ? g_session.layout.patch_path
                                                                        : g_session.layout.base_path;
        if (!eboot_dir.empty()) dirs.push_back(eboot_dir);
        if (g_session.layout.base_path != eboot_dir) dirs.push_back(g_session.layout.base_path);
    }
    dirs.push_back(bbx::platform::Paths().local_state);
    return dirs;
}

void RefreshLauncher(bool probe_storage = false) {
    g_session.model.layout = g_session.layout;
    g_session.model.has_usb = !g_session.usb_token.empty() || !g_session.layout.base_path.empty();
    g_session.model.precompiling = g_session.baking;
    g_session.model.syncing = g_session.usb_sync_running;
    if (probe_storage) {
        RefreshModsOverlay();

        // Probe console DXIL 6.4 shader cache status whenever storage/layout
        // changed and the baker is idle so the launcher shows accurate stage
        // counts and offers Rebuild vs Precompile without stalling menu toggles.
        if (!g_session.baking) {
            std::size_t stages = 0;
            std::string stamp;
            if (bbx::platform::HasValidConsoleCache(CacheSearchDirs(), nullptr, nullptr, &stages, &stamp)) {
                g_session.model.cache_current = true;
                g_session.model.stages = stages;
                g_session.model.cache_stamp = stamp;
            } else {
                g_session.model.cache_current = false;
                g_session.model.stages = 0;
                g_session.model.cache_stamp.clear();
            }
        }
    }
    g_session.model.Rebuild();
}

// Zero-PC diagnostics: the log page on the LAN. Called once, after the first
// frame has been presented and after bbxbox.ini has been read, so `[debug]
// wifi_log` is honoured and nothing here can delay frame 1. A bind failure is one
// logged line, never a launcher that does not come up.
void StartWifiLogOnce() {
    static std::once_flag once;
    std::call_once(once, []() {
        if (!bbx::platform::IniFlag(g_session.ini, "debug.wifi_log", true)) {
            bbx::platform::LogMessage(bbx::platform::Level::kInfo,
                                      "wifi log: disabled in bbxbox.ini ([debug] wifi_log=0)");
            return;
        }
        const int port = ParseIntClamped(
            bbx::platform::IniGet(g_session.ini, "debug.wifi_log_port", "8080"), 8080, 1024, 65535);
        // Before Start(): `/health` answers from lock-free atomics only, so at a
        // freeze the phone can tell a live CPU (beat climbing) from a dead one
        // without touching loader.log, the async ring, or gpu_mutex.
        g_wifi_log.SetStatusProvider([]() {
            bbx::platform::diag::HealthStats stats;
            stats.alive_ms = bbx::platform::LogElapsedMs();
            stats.beat = g_deadman_beat.load(std::memory_order_relaxed);
            stats.presents = g_present_count.load(std::memory_order_relaxed);
            const std::uint64_t now = static_cast<std::uint64_t>(::GetTickCount64());
            const auto age_ms = [now](std::uint64_t stamp) -> std::uint64_t {
                const std::uint64_t at = stamp & ~1ull;  // stamps carry |1
                return (at != 0 && now >= at) ? now - at : 0;
            };
            stats.ui_hb_ms =
                age_ms(g_last_ui_heartbeat_ms.load(std::memory_order_acquire));
            stats.present_hb_ms =
                age_ms(g_last_present_tick_ms.load(std::memory_order_acquire));
            if (g_session.gpu != nullptr) {
                stats.have_gpu = true;
                stats.gpu = bbx::d3d12::GpuHealthName(g_session.gpu->HealthLockFree());
                stats.gpu_out = g_session.gpu->LastOutstandingLockFree();
                // Latch-only: this line is built on a diagnostic thread
                // that must never block in the driver.
                stats.device_lost = g_session.gpu->DeviceLostLockFree();
            }
            return bbx::platform::diag::BuildHealthLine(stats);
        });
        std::string why;
        if (!g_wifi_log.Start(bbx::platform::Paths().local_state,
                              static_cast<std::uint16_t>(port), &why)) {
            // The reason names the capability when that is what is missing: this is
            // the one place where "the manifest is wrong" is a run-time answer.
            bbx::platform::LogMirroredMessage(bbx::platform::Level::kWarn,
                                              "wifi log: not started (%s)", why.c_str());
            return;
        }
        bbx::platform::LogMirroredMessage(bbx::platform::Level::kInfo,
                                          "wifi log: serving on %s (addresses: %s)",
                                          g_wifi_log.LogsUrl().c_str(),
                                          g_wifi_log.Addresses().c_str());
        // On the TV too: the page is only useful if the player knows it exists. A
        // banner that is already saying something more urgent (safe mode) keeps it.
        if (g_session.model.status_banner.empty()) {
            g_session.model.status_banner =
                "Log page: " + g_wifi_log.LogsUrl() + " (open it on a phone on this Wi-Fi)";
            g_session.model.Rebuild();
        }
    });
}

void StartShaderBake(bool start_after, bool force_rebuild) {
    if (g_session.baking || g_session.usb_sync_running) return;
    if (!g_session.layout.layout_ok() || g_session.layout.base_path.empty()) {
        g_session.model.status_banner = "Select a valid Bloodborne dump folder before baking shaders.";
        RefreshLauncher();
        return;
    }

    const std::string data_dir = bbx::platform::Local("data");
    (void)bbx::hostfs::MkDir(data_dir, true);
    const std::string& eboot_dir = g_session.layout.CanRunPatched() ? g_session.layout.patch_path
                                                                    : g_session.layout.base_path;

    bbx::platform::BakeRequest bake_req;
    bake_req.app0 = g_session.layout.base_path;
    if (g_session.layout.CanRunPatched()) {
        bake_req.update_dir = g_session.layout.patch_path;
    }
    bake_req.eboot = eboot_dir + "\\eboot.bin";
    bake_req.out_dir = data_dir;
    bake_req.max_workers = 0;  // auto (up to 2 translation workers; serialized DXC)
    bake_req.force_rebuild = force_rebuild;
    bake_req.worker_affinity_mask = g_guest_core_mask.load(std::memory_order_acquire);

    bbx::platform::LogMirroredMessage(
        bbx::platform::Level::kInfo,
        "launcher: starting native Xbox shader bake into %s (start_after=%u, force_rebuild=%u)",
        data_dir.c_str(), static_cast<unsigned>(start_after), static_cast<unsigned>(force_rebuild));

    g_session.start_after_bake = start_after;
    g_session.bake_progress.Reset();
    g_session.bake_result = bbx::platform::BakeResult{};
    g_session.bake_finished.store(false, std::memory_order_relaxed);
    g_session.baking = true;
    g_session.model.status_banner.clear();
    RefreshLauncher();

    g_session.bake_thread = std::thread([bake_req]() {
        // Pin background shader-baker off OS/UI/watchdog cores at LOWEST priority.
        const std::uint64_t gmask = g_guest_core_mask.load(std::memory_order_acquire);
        if (gmask != 0) {
            (void)::SetThreadAffinityMask(::GetCurrentThread(), static_cast<DWORD_PTR>(gmask));
        }
        (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        const auto tid = static_cast<std::uint32_t>(::GetCurrentThreadId());
        (void)pthread_setname_np(pthread_self(), "shader-baker");
        Steps().RegisterThread(tid, "shader-baker");
        g_session.bake_result = bbx::platform::BakeConsoleShaders(bake_req, g_session.bake_progress);
        Steps().UnregisterThread(tid);
        g_session.bake_finished.store(true, std::memory_order_release);
    });
}

enum class UsbTaskKind {
    kSyncCacheToUsb,
    kSyncCacheFromUsb,
    kBackupSavesToUsb,
    kRestoreSavesFromUsb,
    kExportDiagnostics,
};

void StartUsbTask(UsbTaskKind kind) {
    if (g_session.usb_sync_running || g_session.baking) return;

    std::vector<std::string> import_roots;
    if (kind == UsbTaskKind::kSyncCacheFromUsb) {
        std::vector<std::string> extra;
        const std::string ini_dump = bbx::platform::IniGet(g_session.ini, "dump.path", "");
        if (!ini_dump.empty()) extra.push_back(ini_dump);
        const std::string ini_patch = bbx::platform::IniGet(g_session.ini, "dump.patch_path", "");
        if (!ini_patch.empty()) extra.push_back(ini_patch);
        if (!g_session.usb_token.empty()) {
            std::string granted;
            if (bbx::platform::ResolveGrant(g_session.usb_token, granted) && !granted.empty()) {
                extra.push_back(std::move(granted));
            }
        }
        if (!g_session.patch_token.empty()) {
            std::string granted_patch;
            if (bbx::platform::ResolveGrant(g_session.patch_token, granted_patch) &&
                !granted_patch.empty()) {
                extra.push_back(std::move(granted_patch));
            }
        }
        for (const std::string& disc : g_session.discovered_dumps) {
            if (!disc.empty()) extra.push_back(disc);
        }
        for (const std::string& cand : bbx::platform::CandidateDumpRoots()) {
            if (!cand.empty()) extra.push_back(cand);
        }
        const std::string primary_dump = g_session.layout.CanRunPatched()
                                             ? g_session.layout.patch_path
                                             : g_session.layout.base_path;
        const std::string secondary_dump = (primary_dump == g_session.layout.base_path)
                                               ? g_session.layout.patch_path
                                               : g_session.layout.base_path;
        import_roots =
            bbx::d3d12::BuildCacheImportRoots(primary_dump, secondary_dump, extra);
    }

    if (kind != UsbTaskKind::kSyncCacheFromUsb && g_session.layout.base_path.empty()) {
        g_session.model.status_banner = "Pick a USB dump folder first to enable USB sync/backup.";
        RefreshLauncher();
        return;
    }
    if (kind == UsbTaskKind::kSyncCacheFromUsb && import_roots.empty()) {
        g_session.model.status_banner = "Pick a USB dump folder first to import shader cache.";
        RefreshLauncher();
        return;
    }

    const std::string local_state = bbx::platform::Paths().local_state;
    const std::string data_dir = bbx::platform::Local("data");
    const std::string usb_root = g_session.layout.base_path;

    const char* label = "Working on USB...";
    switch (kind) {
    case UsbTaskKind::kSyncCacheToUsb: label = "Copying shader cache to USB..."; break;
    case UsbTaskKind::kSyncCacheFromUsb: label = "Importing shader cache from USB..."; break;
    case UsbTaskKind::kBackupSavesToUsb: label = "Backing up saves and logs to USB..."; break;
    case UsbTaskKind::kRestoreSavesFromUsb: label = "Restoring saves from USB backup..."; break;
    case UsbTaskKind::kExportDiagnostics: label = "Exporting diagnostics to USB..."; break;
    }

    g_session.usb_sync_running = true;
    g_session.usb_sync_finished.store(false, std::memory_order_relaxed);
    g_session.usb_sync_ok = false;
    g_session.usb_sync_message.clear();
    g_session.model.status_banner = label;
    RefreshLauncher();

    g_session.usb_sync_thread = std::thread(
        [kind, local_state, data_dir, usb_root, import_roots = std::move(import_roots)]() {
            const std::uint64_t gmask = g_guest_core_mask.load(std::memory_order_acquire);
            if (gmask != 0) {
                (void)::SetThreadAffinityMask(::GetCurrentThread(),
                                              static_cast<DWORD_PTR>(gmask));
            }
            (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_LOWEST);
            const auto tid = static_cast<std::uint32_t>(::GetCurrentThreadId());
            (void)pthread_setname_np(pthread_self(), "usb-sync");
            Steps().RegisterThread(tid, "usb-sync");
            std::string detail;
            bool ok = false;
            switch (kind) {
            case UsbTaskKind::kSyncCacheToUsb:
                ok = bbx::platform::SyncShaderCacheFiles(data_dir, usb_root, &detail);
                break;
            case UsbTaskKind::kSyncCacheFromUsb:
                ok = bbx::platform::SyncShaderCacheFilesFromRoots(import_roots, data_dir, &detail);
                break;
            case UsbTaskKind::kBackupSavesToUsb:
                ok = bbx::platform::BackupSavesAndLogsToUsb(local_state, data_dir, usb_root, &detail);
                break;
            case UsbTaskKind::kRestoreSavesFromUsb:
                ok = bbx::platform::RestoreSavesFromUsb(usb_root, data_dir, &detail);
                break;
            case UsbTaskKind::kExportDiagnostics:
                ok = bbx::platform::ExportDiagnosticsToUsb(local_state, usb_root, &detail);
                break;
            }
            g_session.usb_sync_ok = ok;
            g_session.usb_sync_message = detail;
            Steps().UnregisterThread(tid);
            g_session.usb_sync_finished.store(true, std::memory_order_release);
        });
}

void PollUsbSync() {
    if (!g_session.usb_sync_running) return;
    if (!g_session.usb_sync_finished.load(std::memory_order_acquire)) return;
    if (g_session.usb_sync_thread.joinable()) g_session.usb_sync_thread.join();
    g_session.usb_sync_running = false;
    g_session.usb_sync_finished.store(false, std::memory_order_relaxed);
    g_session.model.status_banner = g_session.usb_sync_message;
    bbx::platform::LogMirroredMessage(
        g_session.usb_sync_ok ? bbx::platform::Level::kInfo : bbx::platform::Level::kWarn,
        "usb: %s", g_session.usb_sync_message.c_str());
    RefreshLauncher(/*probe_storage=*/true);
}

void LaunchGuestAsync(bbx::bridge::GuestRequest req, bool clear_banner_on_ok) {
    if (g_session.launching || bbx::bridge::Running()) return;
    if (g_session.launch_thread.joinable()) g_session.launch_thread.join();
    g_session.launching = true;
    g_guest_launching.store(true, std::memory_order_release);
    g_session.launch_finished.store(false, std::memory_order_relaxed);
    g_session.launch_ok = false;
    g_session.launch_clear_banner = clear_banner_on_ok;
    g_session.launch_thread = std::thread([req = std::move(req)]() {
        const std::uint64_t gmask = g_guest_core_mask.load(std::memory_order_acquire);
        if (gmask != 0) {
            (void)::SetThreadAffinityMask(::GetCurrentThread(), static_cast<DWORD_PTR>(gmask));
        }
        (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        const std::uint32_t tid = ::GetCurrentThreadId();
        Steps().RegisterThread(tid, "guest-launch");
        bbx::platform::BootGuardStage(bbx::platform::boot_stage::kGuest);
        if (g_session.gpu) {
            // Index embedded eboot.bin Shdr containers (Scaleform, YEBIS, gamma,
            // present) and warm bbx_shaders.cache BEFORE the guest thread starts
            // so early frames never race shader-cache loading or miss embedded
            // VS/PS keys. Safe mode skips loading bbx_shaders.cache from disk
            // while still indexing eboot.bin's container metadata.
            if (bbx::platform::InSafeMode()) {
                bbx::platform::LogMirroredMessage(
                    bbx::platform::Level::kWarn,
                    "boot guard: safe mode, skipping shader cache warm start");
                g_session.gpu->IndexEbootShaders(req.eboot);
            } else {
                g_session.gpu->PrewarmShaders(req.eboot);
            }
        }
        g_session.launch_ok = bbx::bridge::StartGuest(req);
        Steps().UnregisterThread(tid);
        g_session.launch_finished.store(true, std::memory_order_release);
    });
}

void PollGuestLaunch(bool& guest_ever_started) {
    if (!g_session.launching) return;
    if (!g_session.launch_finished.load(std::memory_order_acquire)) return;
    if (g_session.launch_thread.joinable()) g_session.launch_thread.join();
    g_session.launching = false;
    g_guest_launching.store(false, std::memory_order_release);
    g_session.launch_finished.store(false, std::memory_order_relaxed);
    if (g_session.launch_ok) {
        guest_ever_started = true;
        if (g_session.launch_clear_banner) g_session.model.status_banner.clear();
        bbx::platform::LogMirroredMessage(bbx::platform::Level::kInfo,
                                          "launcher: guest started cleanly");
    } else {
        const std::string err = bbx::bridge::LastStartError();
        g_session.model.status_banner =
            err.empty() ? "Bloodborne did not start (see loader.log)." : err;
        RefreshLauncher();
        bbx::platform::LogMessage(
            bbx::platform::Level::kError,
            "launcher: the guest did not start; staying in the launcher");
    }
}

// The launcher loop is the thread that pumps the CoreWindow dispatcher, and the
// folder picker can only run on that dispatcher. Calling PickFolderGrant here
// blocked the pump thread on an event only the picker could signal, so picking a
// dump folder froze the launcher. The pick starts on a worker thread and the
// loop collects the result on a later frame.
std::atomic<int> g_pick_state{0};  // 0 idle, 1 pending, 2 granted, -1 failed
bool g_pick_for_patch = false;
std::string g_pick_path;
std::string g_pick_token;

void FinishDumpGrant(const std::string& path, const std::string& token, bool for_patch) {
    const bbx::platform::DumpFs fs = bbx::platform::MakeDumpFs();
    if (for_patch && !g_session.layout.base_path.empty()) {
        bbx::platform::LogF("patch folder granted: %s", path.c_str());
        if (!token.empty()) g_session.patch_token = token;
        g_session.layout = bbx::platform::DetectLayout(fs, g_session.layout.base_path, path, true, false);
    } else {
        bbx::platform::LogF("dump folder granted: %s", path.c_str());
        if (!token.empty()) g_session.usb_token = token;
        g_session.layout = bbx::platform::DetectLayout(
            fs, path, bbx::platform::IniGet(g_session.ini, "dump.patch_path", ""),
            bbx::platform::IniFlag(g_session.ini, "dump.use_patch", true), false);
    }
    bbx::platform::LogMessage(bbx::platform::Level::kInfo, "%s",
                              bbx::platform::LayoutLogLine(g_session.layout).c_str());
    if (!g_session.layout.layout_ok()) {
        bbx::platform::LogMessage(bbx::platform::Level::kError, "dump rejected: %s",
                                  g_session.layout.problem.c_str());
    } else if (!g_session.layout.base_path.empty()) {
        (void)bbx::platform::LogMirrorToUsb(g_session.layout.base_path);
    }
    SaveLayoutSettings();
    RefreshLauncher(/*probe_storage=*/true);
}

void PickDump(bool for_patch) {
    if (g_pick_state.load() != 0) {
        bbx::platform::LogMessage(bbx::platform::Level::kInfo,
                                  "picker: already waiting for the system folder picker");
        return;
    }
    g_pick_for_patch = for_patch;
    g_pick_state.store(1);
    std::thread([] {
        const std::uint64_t gmask = g_guest_core_mask.load(std::memory_order_acquire);
        if (gmask != 0) {
            (void)::SetThreadAffinityMask(::GetCurrentThread(), static_cast<DWORD_PTR>(gmask));
        }
        (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        std::string path;
        std::string token;
        if (bbx::platform::PickFolderGrant(path, token) && !path.empty()) {
            g_pick_path = path;
            g_pick_token = token;
            g_pick_state.store(2);
        } else {
            g_pick_state.store(-1);
        }
    }).detach();
    bbx::platform::LogMessage(bbx::platform::Level::kInfo,
                              "picker: the system folder picker is open; the launcher keeps drawing");
}

void PollDumpPick() {
    const int state = g_pick_state.load();
    if (state == 2) {
        const std::string path = g_pick_path;
        const std::string token = g_pick_token;
        const bool for_patch = g_pick_for_patch;
        g_pick_state.store(0);
        FinishDumpGrant(path, token, for_patch);
    } else if (state == -1) {
        g_pick_state.store(0);
        bbx::platform::LogMessage(bbx::platform::Level::kWarn, "dump picker cancelled");
    }
}

void MoveInTab(int delta) {
    g_session.model.MoveInTab(static_cast<bbx::platform::LauncherTab>(g_session.launcher_tab), delta);
}

void SwitchTab(int delta) {
    if (delta == 0) {
        // Forced tab switch (e.g. entering a screen): latch held bits so the
        // transition does not re-trigger them on the new screen.
        g_pad_latch_reset.store(static_cast<bbx::platform::ButtonMask>(-1), std::memory_order_release);
        g_session.launcher_tab = (g_session.launcher_tab + 0) % bbx::platform::kLauncherTabCount;
        (void)g_session.model.SelectTab(static_cast<bbx::platform::LauncherTab>(g_session.launcher_tab));
        g_last_tab_switch = std::chrono::steady_clock::now();
        return;
    }
    // Tab cycling with cooldown: one tap always moves exactly one tab.
    const auto now = std::chrono::steady_clock::now();
    if (now - g_last_tab_switch < kTabSwitchCooldown) { return; }
    g_session.launcher_tab = (g_session.launcher_tab + delta + bbx::platform::kLauncherTabCount) %
                             bbx::platform::kLauncherTabCount;
    (void)g_session.model.SelectTab(static_cast<bbx::platform::LauncherTab>(g_session.launcher_tab));
    // Latch currently-held pad bits so the transition does not double-trigger.
    g_pad_latch_reset.store(static_cast<bbx::platform::ButtonMask>(-1), std::memory_order_release);
    g_last_tab_switch = now;
}

void SaveHunterName() {
    std::string name = g_session.keyboard.Text();
    if (name.size() > 16u) name.resize(16u);
    g_session.model.hunter_name = name;
    bbx::platform::LogF("hunter name: \"%s\"", name.c_str());
    if (!bbx::platform::WriteText(bbx::platform::Local("hunter-name.txt"), name)) {
        bbx::platform::LogMessage(bbx::platform::Level::kWarn, "could not write hunter-name.txt");
    }
    g_session.keyboard_open = false;
    RefreshLauncher();
}

void OpenHunterNameKeyboard() {
    g_session.keyboard_open = true;
    g_session.keyboard.Reset(g_session.model.hunter_name);
}

void ScrollDebugLog(int direction) {
    std::vector<std::string> lines = bbx::platform::LogRecentLines();
    if (lines.size() > 50u) lines.erase(lines.begin(), lines.end() - 50);
    constexpr std::size_t kVisibleLogLines = 7u;
    const std::size_t max_scroll = lines.size() > kVisibleLogLines ? lines.size() - kVisibleLogLines : 0u;
    if (direction < 0) {
        if (g_session.debug_log_scroll > 0) --g_session.debug_log_scroll;
    } else if (g_session.debug_log_scroll < max_scroll) {
        ++g_session.debug_log_scroll;
    }
}

bool ApplySettingAdjustment(bbx::platform::Action action, int direction) {
    using bbx::platform::Action;
    auto& model = g_session.model;
    const int step = direction < 0 ? -1 : 1;
    bool changed = false;
    bool bridge_changed = false;
    switch (action) {
    case Action::kToggleFpsCap:
        model.fps_cap = model.fps_cap >= 60 ? 30 : 60;
        bridge_changed = changed = true;
        break;
    case Action::kCycleResolution:
        model.render_res_mode = (model.render_res_mode + step + 4) % 4;
        bridge_changed = changed = true;
        break;
    case Action::kToggleVsync:
        model.vsync = !model.vsync;
        bridge_changed = changed = true;
        break;
    case Action::kToggleSharpUpscale:
        model.sharp_upscale = !model.sharp_upscale;
        changed = true;
        break;
    case Action::kTogglePerformanceMode:
        model.performance_mode = !model.performance_mode;
        bridge_changed = changed = true;
        break;
    case Action::kCycleShadowRes:
        model.shadow_resolution = (model.shadow_resolution + step + 4) % 4;
        bridge_changed = changed = true;
        break;
    case Action::kTogglePerfHud:
        model.perf_hud = !model.perf_hud;
        changed = true;
        break;
    case Action::kToggleSkipLogos:
        model.skip_logos = !model.skip_logos;
        bridge_changed = changed = true;
        break;
    case Action::kToggleEnhancements:
        model.enhancements = !model.enhancements;
        bridge_changed = changed = true;
        break;
    case Action::kCycleDeadzone: {
        int next = model.stick_deadzone_percent + step * 5;
        if (next < 0) next = 20;
        if (next > 20) next = 0;
        model.stick_deadzone_percent = next;
        bridge_changed = changed = true;
        break;
    }
    case Action::kToggleAutoBackup:
        model.auto_backup_saves = !model.auto_backup_saves;
        changed = true;
        break;
    case Action::kToggleMods:
        model.mods_enabled = !model.mods_enabled;
        changed = true;
        break;
    case Action::kCycleMasterVolume: {
        const int next = std::clamp(model.master_volume_percent + step * 10, 0, 100);
        changed = next != model.master_volume_percent;
        model.master_volume_percent = next;
        bridge_changed = changed;
        break;
    }
    case Action::kCycleCameraSensitivity: {
        const int next = std::clamp(model.camera_sensitivity_percent + step * 25, 50, 150);
        changed = next != model.camera_sensitivity_percent;
        model.camera_sensitivity_percent = next;
        bridge_changed = changed;
        break;
    }
    case Action::kCycleCameraFov: {
        int next = model.fov_percent + step * 5;
        if (next < 100) next = 125;
        if (next > 125) next = 100;
        changed = next != model.fov_percent;
        model.fov_percent = next;
        bridge_changed = changed;
        break;
    }
    case Action::kCycleCameraDistance: {
        int next = model.camera_distance_percent + step * 10;
        if (next < 90) next = 130;
        if (next > 130) next = 90;
        changed = next != model.camera_distance_percent;
        model.camera_distance_percent = next;
        bridge_changed = changed;
        break;
    }
    case Action::kToggleInvertCameraX:
        model.invert_camera_x = !model.invert_camera_x;
        bridge_changed = changed = true;
        break;
    case Action::kToggleInvertCameraY:
        model.invert_camera_y = !model.invert_camera_y;
        bridge_changed = changed = true;
        break;
    case Action::kCycleLodBias:
        if (step > 0) model.lod_bias = model.lod_bias >= 2 ? -2 : model.lod_bias + 1;
        else model.lod_bias = model.lod_bias <= -2 ? 2 : model.lod_bias - 1;
        bridge_changed = changed = true;
        break;
    case Action::kToggleSsao:
        model.ssao = !model.ssao;
        bridge_changed = changed = true;
        break;
    case Action::kToggleAntiAlias:
        model.anti_alias = !model.anti_alias;
        bridge_changed = changed = true;
        break;
    case Action::kToggleDynamicShadows:
        model.dynamic_shadows = !model.dynamic_shadows;
        bridge_changed = changed = true;
        break;
    case Action::kToggleChromaticAberration:
        model.chromatic_aberration = !model.chromatic_aberration;
        bridge_changed = changed = true;
        break;
    case Action::kToggleMotionBlur:
        model.motion_blur = !model.motion_blur;
        bridge_changed = changed = true;
        break;
    case Action::kToggleDepthOfField:
        model.depth_of_field = !model.depth_of_field;
        bridge_changed = changed = true;
        break;
    case Action::kToggleVignette:
        model.vignette = !model.vignette;
        bridge_changed = changed = true;
        break;
    case Action::kToggleTelemetry:
        model.telemetry_visible = !model.telemetry_visible;
        changed = true;
        break;
    case Action::kToggleVerboseLogging:
        model.verbose_logging = !model.verbose_logging;
        bbx::platform::LogSetLevel(model.verbose_logging ? bbx::platform::Level::kDebug
                                                       : bbx::platform::Level::kInfo);
        changed = true;
        break;
    case Action::kToggleSafeModeNextBoot:
        model.safe_mode_next_boot = !model.safe_mode_next_boot;
        changed = true;
        break;
    default:
        return false;
    }
    if (!changed) return true;  // a bounded setting at its end still consumes the D-pad input
    if (bridge_changed) SyncBridgeSettings();
    SaveLayoutSettings();
    RefreshLauncher();
    return true;
}

void OnAction(PadAction action) {
    if (g_session.keyboard_open) {
        switch (action) {
        case PadAction::kNavigateUp: g_session.keyboard.Move(0, -1); return;
        case PadAction::kNavigateDown: g_session.keyboard.Move(0, 1); return;
        case PadAction::kNavigateLeft: g_session.keyboard.Move(-1, 0); return;
        case PadAction::kNavigateRight: g_session.keyboard.Move(1, 0); return;
        case PadAction::kConfirm:
            if (!g_session.keyboard.Accept()) SaveHunterName();
            return;
        case PadAction::kMenu:
            SaveHunterName();
            return;
        case PadAction::kPersonalEffects:
            g_session.keyboard_open = false;
            RefreshLauncher();
            return;
        case PadAction::kCancel:
            g_session.keyboard.Backspace();
            return;
        default: return;
        }
    }

    // No rumble call here: the pad belongs to WinRT on this target and a launcher
    // menu does not need haptics badly enough to initialise a second input stack.
    switch (action) {
    case PadAction::kNavigateUp:
        MoveInTab(-1);
        return;
    case PadAction::kNavigateDown:
        MoveInTab(1);
        return;
    case PadAction::kNavigateLeft:
    case PadAction::kNavigateRight: {
        const int direction = action == PadAction::kNavigateLeft ? -1 : 1;
        if (g_session.launcher_tab == static_cast<int>(bbx::platform::LauncherTab::kDebug)) {
            ScrollDebugLog(direction);
            return;
        }
        const auto* current = g_session.model.Current();
        if (current && ApplySettingAdjustment(current->action, direction)) return;
        SwitchTab(direction);
        return;
    }
    case PadAction::kMenu:
        OpenHunterNameKeyboard();
        return;
    case PadAction::kOpenPcSettings:
        bbx::platform::LogF("PC settings menu requested (LS + RS)");
        g_session.model.status_banner =
            "In-game quick menu (LS + RS) opens once Bloodborne starts; configure settings here.";
        RefreshLauncher();
        return;
    case PadAction::kPersonalEffects:
        bbx::platform::LogF("personal effects requested (touchpad)");
        return;
    case PadAction::kGestures:
        bbx::platform::LogF("gestures requested (touchpad + left)");
        return;
    case PadAction::kConfirm: {
        const bbx::platform::Action selected = g_session.model.Activate();
        if (selected != bbx::platform::Action::kNone) {
            Steps().SelectionAccepted(bbx::platform::ActionName(selected));
        }
        bbx::platform::LogF("launcher: %s", bbx::platform::ActionName(selected));
        if (ApplySettingAdjustment(selected, 1)) return;
        switch (selected) {
        case bbx::platform::Action::kPickDump: PickDump(false); return;
        case bbx::platform::Action::kPickPatch: PickDump(true); return;
        case bbx::platform::Action::kTogglePatch:
            g_session.layout.use_patch = !g_session.layout.use_patch;
            g_session.layout.effective_ver =
                g_session.layout.CanRunPatched() ? g_session.layout.patch.Version()
                                                 : g_session.layout.base.Version();
            SaveLayoutSettings();
            RefreshLauncher(/*probe_storage=*/true);
            return;
        case bbx::platform::Action::kEditHunterName:
            OpenHunterNameKeyboard();
            return;
        case bbx::platform::Action::kResetSafeSeriesSDefaults:
            ApplySafeSeriesSDefaults();
            ApplyXboxResourceCaps(/*pin_caller_as_ui=*/true, /*log_result=*/true);
            SyncBridgeSettings();
            SaveLayoutSettings();
            g_session.model.status_banner =
                bbx::platform::InSafeMode()
                    ? "Safe Mode Series S profile applied: CPU/queue/present caps, 30 FPS, 540p, VSync and conservative effects."
                    : "Safe Series S profile applied: CPU/queue/present caps, 30 FPS, 720p, VSync and conservative effects.";
            RefreshLauncher();
            return;
        case bbx::platform::Action::kOpenDebugMenu:
            g_session.launcher_tab = static_cast<int>(bbx::platform::LauncherTab::kDebug);
            SwitchTab(0);
            return;
        case bbx::platform::Action::kFlushLogs:
            bbx::platform::LogFlush();
            g_session.model.status_banner = "Logs flushed to LocalState and the active USB mirror.";
            RefreshLauncher();
            return;
        case bbx::platform::Action::kExportDiagnostics:
            StartUsbTask(UsbTaskKind::kExportDiagnostics);
            return;
        case bbx::platform::Action::kBackupSavesToUsb:
            StartUsbTask(UsbTaskKind::kBackupSavesToUsb);
            return;
        case bbx::platform::Action::kSyncCacheToUsb:
            StartUsbTask(UsbTaskKind::kSyncCacheToUsb);
            return;
        case bbx::platform::Action::kSyncCacheFromUsb:
            StartUsbTask(UsbTaskKind::kSyncCacheFromUsb);
            return;
        case bbx::platform::Action::kRestoreSavesFromUsb:
            StartUsbTask(UsbTaskKind::kRestoreSavesFromUsb);
            return;
        case bbx::platform::Action::kPrecompile:
            StartShaderBake(/*start_after=*/false, /*force_rebuild=*/g_session.model.cache_current);
            return;
        case bbx::platform::Action::kMemorySelfTest: {
            const bbx::platform::SelfTestResult result =
                bbx::platform::RunMemorySelfTest(false);
            bbx::platform::LogF("self-test %s", result.Passed() ? "PASS" : "FAIL");
            g_session.model.status_banner =
                result.Passed() ? "Memory self-test PASSED." : "Memory self-test FAILED (see loader.log).";
            RefreshLauncher();
            return;
        }
        case bbx::platform::Action::kStartGame:
            g_session.start_force_unverified = false;
            g_session.start_requested = true;
            return;
        case bbx::platform::Action::kContinueUnpatched:
            g_session.start_force_unverified = true;
            g_session.start_requested = true;
            return;
        case bbx::platform::Action::kQuit:
            g_session.quit = true;
            return;
        default:
            return;
        }
    }
    case PadAction::kCancel:
        if (g_session.launcher_tab != static_cast<int>(bbx::platform::LauncherTab::kPlay)) {
            g_session.launcher_tab = static_cast<int>(bbx::platform::LauncherTab::kPlay);
            SwitchTab(0);
        }
        return;
    default: return;
    }
}

std::vector<std::string> WrapLines(const std::string& text, std::size_t max_chars) {
    std::vector<std::string> lines;
    std::string current;
    auto flush_wrapped = [&](const std::string& line) {
        if (max_chars == 0 || line.size() <= max_chars) {
            lines.push_back(line);
            return;
        }
        std::size_t pos = 0;
        while (pos < line.size()) {
            const std::size_t remaining = line.size() - pos;
            if (remaining <= max_chars) {
                lines.push_back(line.substr(pos));
                break;
            }
            std::size_t split = line.rfind(' ', pos + max_chars);
            if (split == std::string::npos || split <= pos) {
                split = pos + max_chars;
                lines.push_back(line.substr(pos, split - pos));
                pos = split;
            } else {
                lines.push_back(line.substr(pos, split - pos));
                pos = split + 1;
            }
        }
    };
    for (const char c : text) {
        if (c == '\n') {
            flush_wrapped(current);
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    flush_wrapped(current);
    return lines;
}

std::string TruncateLabel(const std::string& s, std::size_t max_chars) {
    if (s.size() <= max_chars) return s;
    if (max_chars <= 3) return s.substr(0, max_chars);
    return s.substr(0, max_chars - 3) + "...";
}

std::string FitTextToWidth(const std::string& text, float scale, float max_width) {
    if (max_width <= 0.0f) return {};
    std::string fitted = text;
    while (!fitted.empty() && bbx::platform::Hud::UiTextWidth(fitted, scale) > max_width) {
        if (fitted.size() > 3u) {
            fitted = fitted.substr(0, fitted.size() - 4u) + "...";
        } else {
            fitted.pop_back();
        }
    }
    return fitted;
}

bool IsOnValue(const std::string& v) {
    return v == "on" || v == "ON" || v == "On";
}

bool IsOffValue(const std::string& v) {
    return v == "off" || v == "OFF" || v == "Off";
}

void DrawVirtualKeyboard(bbx::platform::Hud& hud, float x, float y, float inner_w, float u,
                       const bbx::platform::VirtualKeyboard& kb, const std::string& title,
                       const std::string& displayed_text, const std::string& footer_hint) {
    using bbx::platform::Hud;
    using bbx::platform::HudColor;
    using bbx::platform::ThemeTokens;
    const float title_s = u * 2.85f;
    const float body_s = u * 2.10f;
    const float small_s = u * 1.75f;

    hud.UiText(x, y, title_s, title, ThemeTokens::text_primary);
    y += Hud::UiTextHeight(title_s) + u * 10.0f;

    // Rounded text input well.
    const float field_h = Hud::UiTextHeight(body_s) + u * 16.0f;
    hud.RoundedPanel(x, y, inner_w, field_h, u * 8.0f, ThemeTokens::surface_track);
    hud.Hairline(x + u * 8.0f, y, inner_w - u * 16.0f, ThemeTokens::border);
    const std::string field_str = displayed_text + "_";
    hud.UiText(x + u * 12.0f, y + (field_h - Hud::UiTextHeight(body_s)) * 0.5f, body_s, field_str,
               ThemeTokens::text_primary);
    y += field_h + u * 12.0f;

    const float key_gap = u * 4.0f;
    const float key_h = Hud::UiTextHeight(body_s) + u * 11.0f;
    for (std::size_t row = 0; row < kb.RowCount(); ++row) {
        const std::string raw = kb.Row(row);
        if (row < 8 && !raw.empty()) {
            const float cols = static_cast<float>(raw.size());
            const float key_w = (inner_w - key_gap * (cols - 1.0f)) / cols;
            for (std::size_t col = 0; col < raw.size(); ++col) {
                const bool cur = (row == kb.CursorRow() && col == kb.CursorColumn());
                const float kx = x + static_cast<float>(col) * (key_w + key_gap);
                hud.RoundedPanel(kx, y, key_w, key_h, u * 5.0f,
                                 cur ? ThemeTokens::accent_deep : ThemeTokens::surface_elevated);
                const std::string ch(1, raw[col]);
                const float cw = Hud::UiTextWidth(ch, body_s);
                hud.UiText(kx + (key_w - cw) * 0.5f,
                           y + (key_h - Hud::UiTextHeight(body_s)) * 0.5f, body_s, ch,
                           ThemeTokens::text_primary);
            }
        } else {
            const bool cur = (row == kb.CursorRow());
            hud.RoundedPanel(x, y, inner_w, key_h, u * 6.0f,
                             cur ? ThemeTokens::accent_deep : ThemeTokens::surface_elevated);
            const float tw = Hud::UiTextWidth(raw, body_s);
            hud.UiText(x + (inner_w - tw) * 0.5f, y + (key_h - Hud::UiTextHeight(body_s)) * 0.5f,
                       body_s, raw, ThemeTokens::text_primary);
        }
        y += key_h + key_gap;
    }
    y += u * 6.0f;
    hud.UiText(x, y, small_s, footer_hint, ThemeTokens::text_muted);
}

float DrawControllerHint(bbx::platform::Hud& hud, float x, float y, float u,
                         const char* glyph, const char* label,
                         const char* second_glyph = nullptr) {
    const float size = u * 27.0f;
    auto map_icon = [](const char* g) -> const char* {
        const std::string_view key = g != nullptr ? g : "";
        if (key == "A") return "xbox_a";
        if (key == "B") return "xbox_b";
        if (key == "X") return "xbox_x";
        if (key == "Y") return "xbox_y";
        if (key == "LB") return "xbox_lb";
        if (key == "RB") return "xbox_rb";
        if (key == "Menu") return "xbox_menu";
        if (key == "View") return "xbox_view";
        if (key == "LS") return "xbox_ls";
        if (key == "RS") return "xbox_rs";
        return "xbox_a";
    };
    x += hud.ButtonIcon(x, y, size, map_icon(glyph),
                        bbx::platform::ThemeTokens::antique_gold);
    if (second_glyph != nullptr && *second_glyph != '\0') {
        x += u * 8.0f;
        x += hud.ButtonIcon(x, y, size, map_icon(second_glyph),
                            bbx::platform::ThemeTokens::antique_gold);
    }
    const float text_scale = u * 1.75f;
    const float text_y = y + (size - bbx::platform::Hud::UiTextHeight(text_scale)) * 0.5f;
    x += u * 10.0f;
    hud.UiText(x, text_y, text_scale, label != nullptr ? label : "",
               bbx::platform::ThemeTokens::text_muted);
    return x + bbx::platform::Hud::UiTextWidth(label != nullptr ? label : "", text_scale) + u * 24.0f;
}

void DrawLauncherTabs(bbx::platform::Hud& hud, float x, float y, float width, float height,
                      float u, float text_scale, int active_tab) {
    static constexpr const char* kTabs[bbx::platform::kLauncherTabCount] = {
        "Home", "Display", "Audio", "QoL", "Stability", "Storage", "Debug"};
    hud.RoundedPanel(x, y, width, height, u * 10.0f, bbx::platform::ThemeTokens::surface_track);
    const float inset = u * 3.0f;
    const float tab_w = (width - inset * 2.0f) / static_cast<float>(bbx::platform::kLauncherTabCount);
    for (int i = 0; i < bbx::platform::kLauncherTabCount; ++i) {
        const float tx = x + inset + tab_w * static_cast<float>(i);
        const bool active = i == active_tab;
        if (active) {
            hud.RoundedPanel(tx, y + inset, tab_w, height - inset * 2.0f, u * 7.0f,
                             bbx::platform::ThemeTokens::surface_selected);
            hud.Panel(tx + u * 14.0f, y + height - inset - u * 2.0f,
                     std::max(u * 18.0f, tab_w - u * 28.0f), u * 2.0f,
                     bbx::platform::ThemeTokens::accent);
        }
        const float tw = bbx::platform::Hud::UiTextWidth(kTabs[i], text_scale);
        const float th = bbx::platform::Hud::UiTextHeight(text_scale);
        hud.UiText(tx + (tab_w - tw) * 0.5f, y + (height - th) * 0.5f,
                   text_scale, kTabs[i], active ? bbx::platform::ThemeTokens::text_primary
                                                : bbx::platform::ThemeTokens::text_muted);
    }
}

const char* LauncherSectionTitle(bbx::platform::LauncherTab tab) {
    using bbx::platform::LauncherTab;
    switch (tab) {
    case LauncherTab::kPlay: return "HOME / HUNTER'S DREAM";
    case LauncherTab::kDisplay: return "DISPLAY & PERFORMANCE";
    case LauncherTab::kInput: return "AUDIO & INPUT";
    case LauncherTab::kGameplay: return "BLOODBORNE QUALITY OF LIFE";
    case LauncherTab::kStability: return "XBOX STABILITY & RESOURCE CAPS";
    case LauncherTab::kStorage: return "STORAGE & LOGS";
    case LauncherTab::kDebug: return "XBOX DEBUG";
    }
    return "HOME";
}

std::string LatestLogLineContaining(const std::vector<std::string>& lines, const char* word) {
    std::string needle = word != nullptr ? word : "";
    std::transform(needle.begin(), needle.end(), needle.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
        std::string lower = *it;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lower.find(needle) != std::string::npos) return TruncateLabel(*it, 74u);
    }
    return "not reported in recent log tail";
}

void DrawLauncherItemRow(bbx::platform::Hud& hud, const bbx::platform::Item& item,
                         float x, float y, float width, float row_h, float u, float body_s,
                         bool selected, bool primary, bool show_run_hint = false) {
    using bbx::platform::Hud;
    using bbx::platform::HudColor;
    using bbx::platform::ThemeTokens;
    if (selected) {
        const HudColor fill = primary ? ThemeTokens::accent_deep
                                      : (item.dangerous ? ThemeTokens::danger_soft
                                                        : ThemeTokens::accent_soft);
        hud.RoundedPanel(x + u * 5.0f, y + u * 2.0f, width - u * 10.0f,
                         row_h - u * 4.0f, u * 9.0f, fill);
    } else {
        hud.Hairline(x + u * 18.0f, y, width - u * 36.0f, ThemeTokens::divider);
    }

    const float text_y = y + (row_h - Hud::UiTextHeight(body_s)) * 0.5f;
    const float left = x + u * 20.0f;
    const float right = x + width - u * 20.0f;
    HudColor label_color = item.enabled ? ThemeTokens::text_primary : ThemeTokens::text_dim;
    if (item.enabled && item.dangerous) label_color = ThemeTokens::warning;
    if (primary && selected) label_color = ThemeTokens::text_primary;

    const float available_w = std::max(0.0f, right - left - u * 8.0f);
    const std::size_t colon = item.label.find(": ");
    if (colon != std::string::npos) {
        const std::string name = item.label.substr(0, colon);
        const std::string value = item.label.substr(colon + 2u);
        if ((IsOnValue(value) || IsOffValue(value)) && item.enabled) {
            const float sw_h = u * 20.0f;
            const float sw_w = sw_h * 1.75f;
            hud.UiText(left, text_y, body_s,
                       FitTextToWidth(name, body_s, available_w - sw_w - u * 12.0f), label_color);
            hud.ToggleSwitch(right - sw_w, y + (row_h - sw_h) * 0.5f,
                             sw_h, IsOnValue(value), selected);
        } else {
            const float chev = item.enabled ? u * 10.0f : 0.0f;
            const float value_limit = available_w * 0.48f;
            const std::string fitted_value = FitTextToWidth(value, body_s, value_limit);
            const float value_w = Hud::UiTextWidth(fitted_value, body_s);
            const float name_limit = std::max(0.0f, available_w - value_w - chev - u * 12.0f);
            const std::string fitted_name = FitTextToWidth(name, body_s, name_limit);
            hud.UiText(left, text_y, body_s, fitted_name, label_color);
            hud.UiText(right - chev - (chev > 0.0f ? u * 9.0f : 0.0f) - value_w,
                       text_y, body_s, fitted_value,
                       item.enabled ? (selected ? ThemeTokens::text_primary : ThemeTokens::text_muted)
                                    : ThemeTokens::text_dim);
            if (chev > 0.0f) {
                hud.ChevronRight(right - chev, y + (row_h - chev) * 0.5f, chev,
                                 selected ? ThemeTokens::accent : ThemeTokens::text_dim);
            }
        }
    } else {
        if (show_run_hint && item.enabled && selected) {
            const float glyph_size = u * 26.0f;
            const float run_s = u * 1.75f;
            const float run_w = Hud::UiTextWidth("Run", run_s);
            const float gx = right - glyph_size - u * 10.0f - run_w;
            const std::string fitted = FitTextToWidth(item.label, body_s,
                                                       std::max(0.0f, gx - left - u * 12.0f));
            hud.UiText(left, text_y, body_s, fitted, label_color);
            hud.ButtonIcon(gx, y + (row_h - glyph_size) * 0.5f, glyph_size, "xbox_a",
                           ThemeTokens::antique_gold);
            hud.UiText(gx + glyph_size + u * 10.0f,
                       y + (row_h - Hud::UiTextHeight(run_s)) * 0.5f, run_s, "Run",
                       ThemeTokens::text_primary);
        } else {
            const float chev = item.enabled ? u * 10.0f : 0.0f;
            const std::string fitted = FitTextToWidth(
                item.label, body_s, std::max(0.0f, available_w - chev - u * 12.0f));
            hud.UiText(left, text_y, body_s, fitted, label_color);
            if (chev > 0.0f) {
                hud.ChevronRight(right - chev, y + (row_h - chev) * 0.5f, chev,
                                 selected ? ThemeTokens::accent : ThemeTokens::text_dim);
            }
        }
    }
}

void DrawDebugMenu(bbx::platform::Hud& hud, float u, float title_s, float body_s,
                   float sub_s, float tab_s) {
    using bbx::platform::Hud;
    using bbx::platform::HudColor;
    using bbx::platform::ThemeTokens;
    const float width = hud.Width();
    const float height = hud.Height();
    const bool reserve_hint_bar = bbx::bridge::Flips() == 0 && !bbx::bridge::Running();
    const float hint_reservation = reserve_hint_bar
                                       ? bbx::platform::HintBarHeightForScale(1.80f * u) + u * 8.0f
                                       : 0.0f;
    const float badge_reservation = bbx::bridge::Flips() == 0
                                        ? bbx::platform::HardwareBadgeReservationForScale(
                                              bbx::platform::HardwareBadgeScaleFor(width, height),
                                              u * 12.0f)
                                        : 0.0f;
    const bbx::platform::SafeRect content = bbx::platform::SafeContentRectFor(
        width, height, hint_reservation, badge_reservation);
    const float pad_x = u * 34.0f;
    const float pad_y = u * 22.0f;
    const float card_w = std::min(content.Width() * 0.90f, u * 1500.0f);
    const float inner_w = card_w - pad_x * 2.0f;
    const float header_h = Hud::UiTextHeight(title_s) + u * 16.0f;
    const float tab_h = Hud::UiTextHeight(tab_s) + u * 15.5f;
    const float row_h = Hud::UiTextHeight(body_s) + u * 19.5f;
    const float metric_h = Hud::UiTextHeight(sub_s) + u * 5.5f;
    constexpr std::size_t kVisibleLogLines = 7u;
    const float log_title_s = u * 1.45f;
    const float log_line_h = Hud::UiTextHeight(sub_s) + u * 3.5f;
    const float metric_rows = g_session.model.telemetry_visible ? 7.0f : 1.0f;
    const float card_h = std::min(
        content.Height(),
        pad_y * 2.0f + header_h + tab_h + u * 12.0f + metric_h * metric_rows +
            u * 4.0f + row_h * 6.0f + u * 12.0f + Hud::UiTextHeight(log_title_s) + u * 4.0f +
            log_line_h * static_cast<float>(kVisibleLogLines) + u * 14.0f + u * 27.0f);
    const float cx = content.left + (content.Width() - card_w) * 0.5f;
    const float cy = content.top + (content.Height() - card_h) * 0.5f;
    hud.GlassCard(cx, cy, card_w, card_h, u * 20.0f);

    const float x = cx + pad_x;
    float y = cy + pad_y;
    hud.UiText(x, y, title_s, "Xbox Debug", ThemeTokens::text_primary);
    const float badge_text_s = u * 1.35f;
    const std::string tier = g_session.gpu
                                 ? g_session.gpu->Console().name
                                 : bbx::platform::ConsoleCapsFor(bbx::platform::QueryConsoleModel()).name;
    const float badge_h = Hud::UiTextHeight(badge_text_s) + u * 8.0f;
    const std::string live_label = bbx::bridge::Running() ? "GUEST LIVE" : "LAUNCHER";
    const float badge_w = Hud::UiTextWidth(live_label, badge_text_s) + u * 24.0f;
    hud.PillBadge(x + inner_w - badge_w, y + u * 3.0f, badge_h, live_label, badge_text_s,
                  ThemeTokens::surface_selected, ThemeTokens::accent);
    y += header_h;
    DrawLauncherTabs(hud, x, y, inner_w, tab_h, u, tab_s, g_session.launcher_tab);
    y += tab_h + u * 12.0f;

    const bbx::platform::TelemetrySample mem = CachedTelemetrySample();
    const bbx::bridge::PerfSnapshot perf = bbx::bridge::SnapshotPerf();
    static std::chrono::steady_clock::time_point last_snapshot{};
    static std::vector<bbx::platform::ThreadDiagnostic> thread_snapshot;
    static std::uint64_t cp_backlog = 0;
    const auto now = std::chrono::steady_clock::now();
    if (last_snapshot.time_since_epoch().count() == 0 || now - last_snapshot >= std::chrono::milliseconds(500)) {
        thread_snapshot = SnapshotProcessThreads();
        cp_backlog = bbx::bridge::CommandProcessorBacklog();
        last_snapshot = now;
    }
    std::size_t guest_threads = 0;
    for (const auto& thread : thread_snapshot) {
        if (thread.name.find("guest") != std::string::npos) ++guest_threads;
    }

    DWORD_PTR process_mask = 0, system_mask = 0;
    const bool have_masks = ::GetProcessAffinityMask(::GetCurrentProcess(), &process_mask, &system_mask) != FALSE;
    char mask_line[144];
    if (have_masks) {
        std::snprintf(mask_line, sizeof(mask_line), "CPU masks: process 0x%llx / system 0x%llx",
                      static_cast<unsigned long long>(process_mask),
                      static_cast<unsigned long long>(system_mask));
    } else {
        std::snprintf(mask_line, sizeof(mask_line), "CPU masks: Xbox runtime managed");
    }
    const std::uint64_t presents = g_present_count.load(std::memory_order_relaxed);
    char ram_line[112];
    std::snprintf(ram_line, sizeof(ram_line), "RAM: %llu / %llu MiB app limit",
                  static_cast<unsigned long long>(mem.used_mib),
                  static_cast<unsigned long long>(mem.limit_mib));
    char queue_line[96];
    std::snprintf(queue_line, sizeof(queue_line), "CP backlog: %llu / %u",
                  static_cast<unsigned long long>(cp_backlog),
                  static_cast<unsigned>(g_xbox_max_cp_backlog));
    char thread_line[112];
    std::snprintf(thread_line, sizeof(thread_line), "Guest threads: %llu named / %llu process total",
                  static_cast<unsigned long long>(guest_threads),
                  static_cast<unsigned long long>(thread_snapshot.size()));
    char frame_line[128];
    std::snprintf(frame_line, sizeof(frame_line), "FPS %.1f | frame %.1f ms | presents %llu",
                  static_cast<double>(perf.fps), static_cast<double>(perf.frame_ms),
                  static_cast<unsigned long long>(presents));
    char present_line[128];
    std::snprintf(present_line, sizeof(present_line), "Present call %.2f ms | abort cap %llu ms",
                  static_cast<double>(g_session.present_call_ms),
                  static_cast<unsigned long long>(g_xbox_max_present_ms_abort));
    // #47 Live D3D12 object accounting: surface counters so VRAM leaks are
    // visible on TV without PIX.
    char d3d12_obj_line[160];
    if (g_session.gpu) {
        const auto& dev = g_session.gpu->GetDeviceCounters();
        std::snprintf(d3d12_obj_line, sizeof(d3d12_obj_line),
                      "D3D12: %u committed, %u allocs, %u PSOs, %u heaps",
                      dev.committed, dev.allocators, dev.psos, dev.heaps);
    } else {
        std::snprintf(d3d12_obj_line, sizeof(d3d12_obj_line), "D3D12: no device");
    }

    std::vector<std::string> recent = bbx::platform::LogRecentLines();
    if (recent.size() > 50u) recent.erase(recent.begin(), recent.end() - 50);
    const bbx::platform::GpuReport* report = g_session.gpu ? &g_session.gpu->Report() : nullptr;
    const std::string adapter = report != nullptr && !report->adapter.empty()
                                    ? report->adapter : "adapter not reported";
    const std::string owner = g_session.gpu ? g_session.gpu->GpuMutexOwner() : "none";
    const std::string submit_line = "Submit: " + LatestLogLineContaining(recent, "submit");
    const std::string qmu_line = "QMU: " + LatestLogLineContaining(recent, "qmu");
    const std::string adapter_line = "GPU: " + TruncateLabel(adapter, 62u);
    const std::string driver_line = "Driver: SraKmd_arden";
    const std::string phase_line = std::string("D3D12 phase: ") +
                                   (g_session.gpu ? g_session.gpu->PresentPhase() : "unavailable") +
                                   " | mutex " + owner;
    std::vector<std::pair<std::string, std::string>> metrics = {
        {"Hardware tier: " + tier, adapter_line},
        {driver_line, mask_line},
        {ram_line, queue_line},
        {thread_line, frame_line},
        {present_line, phase_line},
        {submit_line, qmu_line},
        {d3d12_obj_line, ""},
    };
    if (!g_session.model.telemetry_visible) {
        metrics.clear();
        metrics.emplace_back("Live metrics hidden. Toggle Live Telemetry below.",
                             "Safety watchdog and stall protection remain active");
    }
    const float half = inner_w * 0.5f;
    const float metric_col_w = std::max(0.0f, half - u * 4.0f);
    for (std::size_t i = 0; i < metrics.size(); ++i) {
        hud.UiText(x + u * 4.0f, y, sub_s,
                   FitTextToWidth(metrics[i].first, sub_s, metric_col_w), ThemeTokens::text_muted);
        hud.UiText(x + half, y, sub_s,
                   FitTextToWidth(metrics[i].second, sub_s, metric_col_w), ThemeTokens::text_muted);
        y += metric_h;
    }
    y += u * 4.0f;

    std::vector<std::size_t> actions;
    for (std::size_t i = 0; i < g_session.model.items.size(); ++i) {
        if (g_session.model.items[i].tab == bbx::platform::LauncherTab::kDebug) actions.push_back(i);
    }
    const float actions_h = row_h * static_cast<float>(actions.size()) + u * 4.0f;
    hud.RoundedPanel(x, y, inner_w, actions_h, u * 12.0f, ThemeTokens::surface_elevated);
    float ry = y + u * 2.0f;
    for (const std::size_t idx : actions) {
        const auto& item = g_session.model.items[idx];
        DrawLauncherItemRow(hud, item, x, ry, inner_w, row_h, u, body_s,
                            idx == g_session.model.selected, false,
                            item.action == bbx::platform::Action::kFlushLogs ||
                                item.action == bbx::platform::Action::kExportDiagnostics ||
                                item.action == bbx::platform::Action::kMemorySelfTest);
        ry += row_h;
    }
    y += actions_h + u * 8.0f;

    char log_title[96];
    std::snprintf(log_title, sizeof(log_title), "RECENT LOGS  |  %zu / 50  |  D-pad Left/Right scroll",
                  recent.size());
    hud.UiText(x + u * 4.0f, y, log_title_s, log_title, ThemeTokens::antique_gold);
    y += Hud::UiTextHeight(log_title_s) + u * 4.0f;
    const std::size_t max_scroll = recent.size() > kVisibleLogLines ? recent.size() - kVisibleLogLines : 0u;
    g_session.debug_log_scroll = std::min(g_session.debug_log_scroll, max_scroll);
    const std::size_t first = recent.size() > kVisibleLogLines
                                  ? recent.size() - kVisibleLogLines - g_session.debug_log_scroll
                                  : 0u;
    for (std::size_t i = 0; i < kVisibleLogLines; ++i) {
        const std::size_t line_index = first + i;
        const std::string text = line_index < recent.size()
                                     ? FitTextToWidth(recent[line_index], sub_s, inner_w - u * 8.0f)
                                     : std::string(" ");
        hud.UiText(x + u * 4.0f, y, sub_s, text,
                   line_index < recent.size() ? ThemeTokens::text_dim : ThemeTokens::text_muted);
        y += log_line_h;
    }
    y += u * 4.0f;
    hud.Hairline(x, y, inner_w, ThemeTokens::divider);
    y += u * 8.0f;
    float hint_x = x + u * 4.0f;
    hint_x = DrawControllerHint(hud, hint_x, y, u, "A", "Run / Toggle");
    hint_x = DrawControllerHint(hud, hint_x, y, u, "B",
                               g_session.debug_overlay_open ? "Close" : "Back");
    if (!g_session.debug_overlay_open) {
        hint_x = DrawControllerHint(hud, hint_x, y, u, "LB", "Tabs", "RB");
    }
    (void)hint_x;
}

void AppendLauncherToHud(bbx::platform::Hud& hud) {
    using bbx::platform::Hud;
    using bbx::platform::HudColor;
    using bbx::platform::ThemeTokens;
    if (bbx::bridge::Flips() != 0) return;

    const float width = hud.Width();
    const float height = hud.Height();
    // Resolution-independent 10-foot layout unit (1.0 at 1080p, 2.0 at 4K, 0.72 at 720p).
    const float u = std::clamp(height / 1080.0f, 0.65f, 2.2f);
    const bool reserve_hint_bar = !bbx::bridge::Running();
    const float hint_reservation = reserve_hint_bar
                                       ? bbx::platform::HintBarHeightForScale(1.80f * u) + u * 8.0f
                                       : 0.0f;
    const float badge_reservation = bbx::platform::HardwareBadgeReservationForScale(
        bbx::platform::HardwareBadgeScaleFor(width, height), u * 12.0f);
    const bbx::platform::SafeRect content = bbx::platform::SafeContentRectFor(
        width, height, hint_reservation, badge_reservation);
    const float title_s = u * 2.85f;
    const float body_s = u * 2.15f;
    const float sub_s = u * 1.75f;
    const float pill_s = u * 1.55f;

    // 1. Live "Launching Bloodborne" status sheet while the guest initializes.
    if (g_session.launching || bbx::bridge::Running()) {
        const float card_w = std::min(content.Width() * 0.52f, u * 680.0f);
        const float pad = u * 34.0f;
        const float inner_w = card_w - pad * 2.0f;
        const float card_h = std::min(content.Height(), u * 230.0f);
        const float cx = content.left + (content.Width() - card_w) * 0.5f;
        const float cy = content.top + (content.Height() - card_h) * 0.5f;

        hud.GlassCard(cx, cy, card_w, card_h, u * 22.0f);

        float y = cy + pad;
        const float x = cx + pad;
        hud.UiText(x, y, title_s, "Launching Bloodborne", ThemeTokens::text_primary);
        y += Hud::UiTextHeight(title_s) + u * 10.0f;

        std::string phase = bbx::bridge::BootPhaseText();
        if (phase.empty()) {
            phase = g_session.launching ? "Prewarming Direct3D 12 shaders..."
                                        : "Initializing guest runtime and Direct3D 12...";
        }
        hud.UiText(x, y, sub_s, FitTextToWidth(phase, sub_s, inner_w), ThemeTokens::text_muted);
        y += Hud::UiTextHeight(sub_s) + u * 22.0f;

        const float anim_phase =
            static_cast<float>(::GetTickCount64() % 2200ull) / 2200.0f;
        hud.IndeterminateBar(x, y, inner_w, u * 10.0f, anim_phase, ThemeTokens::accent,
                             ThemeTokens::surface_track);
        y += u * 28.0f;

        const bbx::platform::TelemetrySample mem = CachedTelemetrySample();
        char mem_line[128];
        std::snprintf(mem_line, sizeof(mem_line), "Memory: %llu / %llu MiB   |   Hold View + Menu for 3s to exit",
                      static_cast<unsigned long long>(mem.used_mib),
                      static_cast<unsigned long long>(mem.limit_mib));
        hud.UiText(x, y, pill_s, FitTextToWidth(mem_line, pill_s, inner_w), ThemeTokens::text_dim);
        return;
    }

    const float pad_x = u * 34.0f;
    const float pad_y = u * 28.0f;
    const float card_w = std::min(content.Width() * 0.90f, u * 1260.0f);
    const float inner_w = card_w - pad_x * 2.0f;

    // 2. Virtual keyboard modal sheet (Hunter Name).
    if (g_session.keyboard_open) {
        const float key_h = Hud::UiTextHeight(u * 2.10f) + u * 11.0f + u * 4.0f;
        const float card_h = std::min(
            content.Height(),
            pad_y * 2.0f + u * 90.0f + key_h * static_cast<float>(g_session.keyboard.RowCount()));
        const float cx = content.left + (content.Width() - card_w) * 0.5f;
        const float cy = content.top + (content.Height() - card_h) * 0.5f;
        hud.GlassCard(cx, cy, card_w, card_h, u * 22.0f);
        DrawVirtualKeyboard(hud, cx + pad_x, cy + pad_y, inner_w, u, g_session.keyboard,
                          "Hunter Name", g_session.keyboard.Text(),
                          "A Select   |   B Delete   |   Menu Save   |   View Cancel");
        return;
    }

    // 3. Shader precompiler progress sheet.
    if (g_session.baking) {
        const bbx::d3d12::BakeProgressSnapshot snap = g_session.bake_progress.Snapshot();
        const float card_h = std::min(content.Height(), u * 320.0f);
        const float cx = content.left + (content.Width() - card_w) * 0.5f;
        const float cy = content.top + (content.Height() - card_h) * 0.5f;
        hud.GlassCard(cx, cy, card_w, card_h, u * 22.0f);

        const float x = cx + pad_x;
        float y = cy + pad_y;
        hud.UiText(x, y, title_s, "Compiling Shaders", ThemeTokens::text_primary);

        const float badge_h = Hud::UiTextHeight(pill_s) + u * 12.0f;
        const float badge_w = Hud::UiTextWidth("DXIL 6.4", pill_s) + u * 20.0f;
        hud.PillBadge(x + inner_w - badge_w, y + u * 2.0f, badge_h, "DXIL 6.4", pill_s,
                      ThemeTokens::accent_soft, ThemeTokens::accent);
        y += Hud::UiTextHeight(title_s) + u * 14.0f;

        const std::string headline = bbx::d3d12::FormatBakeHudLine(snap);
        hud.UiText(x, y, body_s, FitTextToWidth(headline, body_s, inner_w),
                   ThemeTokens::text_primary);
        y += Hud::UiTextHeight(body_s) + u * 18.0f;

        float frac = 0.0f;
        if (snap.total > 0) {
            frac = std::min(1.0f, static_cast<float>(snap.done) / static_cast<float>(snap.total));
        } else if (snap.phase == bbx::d3d12::BakePhase::kDone) {
            frac = 1.0f;
        }
        hud.ProgressBar(x, y, inner_w, u * 12.0f, frac, ThemeTokens::accent,
                        ThemeTokens::surface_track);
        y += u * 30.0f;

        char stats[160];
        std::snprintf(stats, sizeof(stats),
                      "Workers: %u   |   Resumed: %u   |   Skipped: %u   |   Quarantined: %u",
                      static_cast<unsigned>(snap.workers),
                      static_cast<unsigned>(snap.resumed_count),
                      static_cast<unsigned>(snap.refused_count),
                      static_cast<unsigned>(snap.quarantined_count));
        hud.UiText(x, y, sub_s, stats, ThemeTokens::text_muted);
        y += Hud::UiTextHeight(sub_s) + u * 12.0f;

        const std::string cur_shader =
            !snap.detail.empty() ? snap.detail :
            !snap.current_name.empty() ? ("Shader: " + TruncateLabel(snap.current_name, 56))
                                       : std::string("Translating PS4 GCN shaders to native Xbox DXIL...");
        hud.UiText(x, y, sub_s, FitTextToWidth(cur_shader, sub_s, inner_w), ThemeTokens::text_dim);
        y += Hud::UiTextHeight(sub_s) + u * 22.0f;

        hud.Hairline(x, y, inner_w, ThemeTokens::divider);
        y += u * 14.0f;
        const bool cancelling = g_session.bake_progress.CancelRequested();
        hud.UiText(x, y, sub_s,
                   cancelling ? (snap.restart_required
                       ? (snap.pause_checkpoint_saved ? "DXC stalled. Work saved; restart title to resume."
                                                      : "DXC stalled; checkpoint save pending or failed.")
                       : (snap.pause_checkpoint_saved ? "Work saved. Waiting for current stage to return..."
                                                      : "Pause requested; saving completed work..."))
                       : "Press B to pause (checkpoint is saved automatically)",
                   cancelling ? ThemeTokens::warning : ThemeTokens::text_muted);
        return;
    }

    // The dedicated Debug page includes live diagnostics and a scrollable log
    // tail; the other six tabs share the same 10-foot launcher card.
    const float tab_s = u * 1.85f;
    if (g_session.launcher_tab == static_cast<int>(bbx::platform::LauncherTab::kDebug)) {
        DrawDebugMenu(hud, u, title_s, body_s, sub_s, tab_s);
        return;
    }

    const auto active_tab = static_cast<bbx::platform::LauncherTab>(g_session.launcher_tab);
    std::vector<std::size_t> tab_items;
    for (std::size_t i = 0; i < g_session.model.items.size(); ++i) {
        if (g_session.model.items[i].tab == active_tab) tab_items.push_back(i);
    }
    if (tab_items.empty()) return;
    const bool selected_in_tab = std::find(tab_items.begin(), tab_items.end(),
                                           g_session.model.selected) != tab_items.end();
    if (!selected_in_tab) {
        const auto first_enabled = std::find_if(tab_items.begin(), tab_items.end(), [](std::size_t i) {
            return g_session.model.items[i].enabled;
        });
        g_session.model.selected = first_enabled != tab_items.end() ? *first_enabled : tab_items.front();
    }

    constexpr std::size_t kMaxVisibleRows = 8u;
    const std::size_t total_rows = tab_items.size();
    const bool scrolling = total_rows > kMaxVisibleRows;
    const std::size_t visible_rows = std::max<std::size_t>(1u, std::min(total_rows, kMaxVisibleRows));
    std::size_t selected_pos = 0;
    for (std::size_t i = 0; i < total_rows; ++i) {
        if (tab_items[i] == g_session.model.selected) {
            selected_pos = i;
            break;
        }
    }
    std::size_t first_row = 0;
    if (scrolling) {
        const std::size_t half = visible_rows / 2u;
        if (selected_pos > half) first_row = selected_pos - half;
        if (first_row + visible_rows > total_rows) first_row = total_rows - visible_rows;
    }
    const std::size_t end_row = std::min(total_rows, first_row + visible_rows);
    const std::size_t max_chars = std::max<std::size_t>(48u,
        static_cast<std::size_t>(inner_w / (u * 9.0f)));
    std::vector<std::string> status_lines;
    if (!g_session.model.status_banner.empty()) {
        status_lines = WrapLines(g_session.model.status_banner, max_chars);
        if (status_lines.size() > 2u) status_lines.resize(2u);
    }
    std::vector<std::string> hint_lines;
    if (const bbx::platform::Item* current = g_session.model.Current();
        current != nullptr && !current->hint.empty()) {
        hint_lines = WrapLines(current->hint, max_chars);
        if (hint_lines.size() > 2u) hint_lines.resize(2u);
    }

    const float header_h = Hud::UiTextHeight(title_s) + u * 18.0f;
    const float tab_h = Hud::UiTextHeight(tab_s) + u * 15.5f;
    const float section_s = u * 1.45f;
    const float section_h = Hud::UiTextHeight(section_s) + u * 8.0f;
    const float row_h = Hud::UiTextHeight(body_s) + u * 19.5f;
    const float list_h = row_h * static_cast<float>(visible_rows) + u * 8.0f;
    const float small_line = Hud::UiTextHeight(sub_s) + u * 7.0f;
    const float status_h = status_lines.empty() ? 0.0f
        : small_line * static_cast<float>(status_lines.size()) + u * 14.0f;
    const float hint_h = small_line * static_cast<float>(hint_lines.size());
    const float footer_h = Hud::UiTextHeight(pill_s) + u * 12.0f;
    const float card_h = std::min(
        content.Height(),
        pad_y * 2.0f + header_h + tab_h + u * 8.0f + section_h + list_h + u * 14.0f +
            status_h + hint_h + footer_h + u * 10.0f);
    const float cx = content.left + (content.Width() - card_w) * 0.5f;
    const float cy = content.top + (content.Height() - card_h) * 0.5f;
    hud.GlassCard(cx, cy, card_w, card_h, u * 22.0f);

    const float x = cx + pad_x;
    float y = cy + pad_y;
    hud.UiText(x, y, title_s, "Bloodborne", bbx::platform::ThemeTokens::text_primary);
    const float badge_s = u * 1.45f;
    const float badge_h = Hud::UiTextHeight(badge_s) + u * 10.0f;
    float badge_right = x + inner_w;
    if (g_session.model.stages > 0) {
        const std::string stages = std::to_string(g_session.model.stages) + " SHADERS";
        const float badge_w = Hud::UiTextWidth(stages, badge_s) + u * 20.0f;
        badge_right -= badge_w;
        hud.PillBadge(badge_right, y + u * 2.0f, badge_h, stages, badge_s,
                      bbx::platform::ThemeTokens::success_soft,
                      bbx::platform::ThemeTokens::success);
        badge_right -= u * 8.0f;
    }
    std::string version = "NO GAME FOLDER";
    HudColor version_bg = bbx::platform::ThemeTokens::warning_soft;
    HudColor version_fg = bbx::platform::ThemeTokens::warning;
    if (!g_session.layout.base_path.empty() && g_session.layout.layout_ok()) {
        const std::string value = g_session.layout.EffectiveVersion();
        version = value.empty() ? "READY" : "v" + value;
        version_bg = bbx::platform::ThemeTokens::accent_soft;
        version_fg = bbx::platform::ThemeTokens::accent;
    }
    const float version_w = Hud::UiTextWidth(version, badge_s) + u * 20.0f;
    badge_right -= version_w;
    hud.PillBadge(badge_right, y + u * 2.0f, badge_h, version, badge_s, version_bg, version_fg);
    y += header_h;

    DrawLauncherTabs(hud, x, y, inner_w, tab_h, u, tab_s, g_session.launcher_tab);
    y += tab_h + u * 7.0f;
    hud.UiText(x + u * 4.0f, y, section_s,
               FitTextToWidth(LauncherSectionTitle(active_tab), section_s, inner_w - u * 8.0f),
               bbx::platform::ThemeTokens::antique_gold);
    y += section_h;

    hud.RoundedPanel(x, y, inner_w, list_h, u * 14.0f,
                     bbx::platform::ThemeTokens::surface_elevated);
    float row_y = y + u * 4.0f;
    for (std::size_t row_idx = first_row; row_idx < end_row; ++row_idx) {
        const std::size_t idx = tab_items[row_idx];
        const bbx::platform::Item& item = g_session.model.items[idx];
        DrawLauncherItemRow(hud, item, x, row_y, inner_w, row_h, u, body_s,
                            idx == g_session.model.selected,
                            item.action == bbx::platform::Action::kStartGame,
                            item.action == bbx::platform::Action::kStartGame);
        row_y += row_h;
    }
    y += list_h + u * 12.0f;

    if (!status_lines.empty()) {
        const float alert_h = small_line * static_cast<float>(status_lines.size()) + u * 10.0f;
        hud.RoundedPanel(x, y, inner_w, alert_h, u * 10.0f,
                         bbx::platform::ThemeTokens::warning_soft);
        float sy = y + u * 5.0f;
        for (const std::string& line : status_lines) {
            hud.UiText(x + u * 14.0f, sy, sub_s,
                       FitTextToWidth(line, sub_s, inner_w - u * 28.0f),
                       bbx::platform::ThemeTokens::warning);
            sy += small_line;
        }
        y += alert_h + u * 8.0f;
    }
    for (const std::string& line : hint_lines) {
        hud.UiText(x + u * 4.0f, y, sub_s, FitTextToWidth(line, sub_s, inner_w - u * 8.0f),
                   bbx::platform::ThemeTokens::text_muted);
        y += small_line;
    }

    y += u * 3.0f;
    hud.Hairline(x, y, inner_w, bbx::platform::ThemeTokens::divider);
    // The bottom HintBar (drawn in DrawFrame) already covers the controller
    // mapping, so no duplicate hint row is drawn inside this card.
    if (scrolling) {
        char position[40];
        std::snprintf(position, sizeof(position), "%zu-%zu / %zu", first_row + 1u, end_row, total_rows);
        const float position_w = Hud::UiTextWidth(position, pill_s);
        hud.UiText(x + inner_w - position_w - u * 4.0f, cy + card_h - pad_y - footer_h,
                   pill_s, position, bbx::platform::ThemeTokens::text_dim);
    }
}

void AppendInGameOverlays(bbx::platform::Hud& hud) {
    using bbx::platform::Hud;
    using bbx::platform::HudColor;
    using bbx::platform::ThemeTokens;
    if (!bbx::bridge::Running() && bbx::bridge::Flips() == 0) return;

    const float width = hud.Width();
    const float height = hud.Height();
    const float u = std::clamp(height / 1080.0f, 0.65f, 2.2f);
    const float title_s = u * 2.85f;
    const float body_s = u * 2.15f;
    const float sub_s = u * 1.75f;
    const bbx::platform::SafeInsets safe = hud.SafeArea();
    const float badge_reservation = bbx::bridge::Flips() == 0
                                        ? bbx::platform::HardwareBadgeReservationForScale(
                                              bbx::platform::HardwareBadgeScaleFor(width, height),
                                              u * 12.0f)
                                        : 0.0f;
    const bbx::platform::SafeRect content =
        bbx::platform::SafeContentRectFor(width, height, 0.0f, badge_reservation);
    const float margin_x = safe.left + u * 24.0f;
    const float margin_y = content.top + u * 24.0f;
    float toast_y = margin_y;

    // 1. Compact floating performance HUD pill (top-left, inside the safe area).
    if (g_session.model.perf_hud) {
        const bbx::bridge::PerfSnapshot perf = bbx::bridge::SnapshotPerf();
        const bbx::platform::TelemetrySample mem = CachedTelemetrySample();
        char stats[192];
        std::snprintf(stats, sizeof(stats),
                      "%.1f FPS (%.1f ms)  |  %s  |  RAM %llu/%llu MiB  |  LS + RS Menu",
                      static_cast<double>(perf.fps), static_cast<double>(perf.frame_ms),
                      RenderResShortLabel(g_session.model.render_res_mode),
                      static_cast<unsigned long long>(mem.used_mib),
                      static_cast<unsigned long long>(mem.limit_mib));
        const float max_text_w = std::max(0.0f, safe.Width(width) - u * 76.0f);
        const std::size_t max_chars = std::max<std::size_t>(8u,
            static_cast<std::size_t>(max_text_w / std::max(1.0f, sub_s * 5.8f)));
        std::string stats_text = TruncateLabel(stats, max_chars);
        while (stats_text.size() > 3u && Hud::UiTextWidth(stats_text, sub_s) > max_text_w) {
            stats_text = TruncateLabel(stats_text, stats_text.size() - 1u);
        }
        const float pill_h = Hud::UiTextHeight(sub_s) + u * 14.0f;
        const float pill_w = Hud::UiTextWidth(stats_text, sub_s) + u * 28.0f;
        hud.GlassCard(margin_x, margin_y, pill_w, pill_h, pill_h * 0.5f, ThemeTokens::surface);
        hud.UiText(margin_x + u * 14.0f,
                   margin_y + (pill_h - Hud::UiTextHeight(sub_s)) * 0.5f,
                   sub_s, stats_text, ThemeTokens::text_primary);
        toast_y = margin_y + pill_h + u * 12.0f;
    }

    // 2. Floating launcher notification pill (top-center).
    const std::string toast = bbx::bridge::ActiveToastMessage();
    if (!toast.empty()) {
        const float max_text_w = std::max(0.0f, safe.Width(width) - u * 36.0f);
        std::string clipped = TruncateLabel(toast, 64);
        while (clipped.size() > 3u && Hud::UiTextWidth(clipped, body_s) > max_text_w) {
            clipped = TruncateLabel(clipped, clipped.size() - 1u);
        }
        const float tw = std::min(Hud::UiTextWidth(clipped, body_s), max_text_w);
        const float th = Hud::UiTextHeight(body_s);
        const float pill_h = th + u * 18.0f;
        const float pill_w = std::min(tw + u * 36.0f, safe.Width(width));
        const float bx = safe.left + (safe.Width(width) - pill_w) * 0.5f;
        hud.GlassCard(bx, toast_y, pill_w, pill_h, pill_h * 0.5f, ThemeTokens::surface);
        hud.UiText(bx + u * 18.0f, toast_y + (pill_h - th) * 0.5f, body_s, clipped,
                   ThemeTokens::text_primary);
    }

    // 3. In-game virtual keyboard IME sheet.
    if (g_session.ime_open) {
        const float card_w = std::min(width * 0.68f, u * 900.0f);
        const float pad = u * 30.0f;
        const float key_h = Hud::UiTextHeight(u * 2.10f) + u * 11.0f + u * 4.0f;
        const float card_h = std::min(
            content.Height(),
            pad * 2.0f + u * 90.0f + key_h * static_cast<float>(g_session.ime_keyboard.RowCount()));
        const float px = content.left + (content.Width() - card_w) * 0.5f;
        const float py = content.top + (content.Height() - card_h) * 0.5f;
        hud.GlassCard(px, py, card_w, card_h, u * 22.0f);

        std::string shown = g_session.ime_keyboard.Text();
        if (g_session.ime_hidden) shown.assign(shown.size(), '*');
        DrawVirtualKeyboard(hud, px + pad, py + pad, card_w - pad * 2.0f, u, g_session.ime_keyboard,
                          TruncateLabel(g_session.ime_label, 40), shown,
                          "A Select   |   B Delete   |   Menu Confirm   |   View Cancel");
        return;
    }

    // The full Debug page can be opened from the in-game quick menu as well as
    // the launcher, so live CPU/memory/queue/log diagnostics remain reachable.
    if (g_session.debug_overlay_open) {
        DrawDebugMenu(hud, u, title_s, body_s, sub_s, u * 1.85f);
        return;
    }

    // 4. In-game LS + RS Xbox quick-menu sheet.
    if (g_session.quick_menu_open) {
        struct QuickRow {
            std::string label;
            std::string value;
            bool is_toggle = false;
            bool toggle_on = false;
            bool is_primary = false;
            bool is_destructive = false;
        };
        const std::vector<QuickRow> rows = {
            {"Resume Game", "", false, false, true, false},
            {"Frame Rate", g_session.model.fps_cap >= 60 ? "60 FPS" : "30 FPS", false, false, false, false},
            {"Render Resolution", RenderResShortLabel(g_session.model.render_res_mode), false, false, false, false},
            {"VSync", "", true, bbx::bridge::VsyncEnabled(), false, false},
            {"FSR Sharp Upscaling", "", true, g_session.model.sharp_upscale, false, false},
            {"Performance Mode", "", true, g_session.model.performance_mode, false, false},
            {"Shadow Quality", ShadowResLabel(g_session.model.shadow_resolution), false, false, false, false},
            {"Dynamic Shadows", "", true, g_session.model.dynamic_shadows, false, false},
            {"Ambient Occlusion", "", true, g_session.model.ssao, false, false},
            {"Anti-Aliasing", "", true, g_session.model.anti_alias, false, false},
            {"Model LOD Bias", LodBiasLabel(g_session.model.lod_bias), false, false, false, false},
            {"Chromatic Aberration", "", true, g_session.model.chromatic_aberration, false, false},
            {"Motion Blur", "", true, g_session.model.motion_blur, false, false},
            {"Depth of Field", "", true, g_session.model.depth_of_field, false, false},
            {"Vignette", "", true, g_session.model.vignette, false, false},
            {"Camera FOV", std::to_string(g_session.model.fov_percent) + "%", false, false, false, false},
            {"Camera Distance", std::to_string(g_session.model.camera_distance_percent) + "%", false, false, false, false},
            {"Stick Deadzone", std::to_string(g_session.model.stick_deadzone_percent) + "%", false, false, false, false},
            {"Camera Sensitivity", std::to_string(g_session.model.camera_sensitivity_percent) + "%", false, false, false, false},
            {"Invert Camera X", "", true, g_session.model.invert_camera_x, false, false},
            {"Invert Camera Y", "", true, g_session.model.invert_camera_y, false, false},
            {"Master Volume", std::to_string(g_session.model.master_volume_percent) + "%", false, false, false, false},
            {"Performance HUD", "", true, g_session.model.perf_hud, false, false},
            {"Xbox Debug Diagnostics", "Open", false, false, false, false},
            {g_session.model.auto_backup_saves ? "Exit & Backup Saves" : "Exit Game", "", false, false, false, true},
        };
        const std::size_t total_rows = rows.size();
        constexpr std::size_t kMaxVisible = 10u;
        const std::size_t visible_rows = std::min(total_rows, kMaxVisible);
        std::size_t first_row = 0;
        if (total_rows > visible_rows) {
            const std::size_t half = visible_rows / 2u;
            if (g_session.quick_menu_selected > half) {
                first_row = g_session.quick_menu_selected - half;
            }
            if (first_row + visible_rows > total_rows) {
                first_row = total_rows - visible_rows;
            }
        }
        const std::size_t end_row = std::min(total_rows, first_row + visible_rows);

        const float pad_x = u * 30.0f;
        const float pad_y = u * 24.0f;
        const float card_w = std::min(width * 0.60f, u * 820.0f);
        const float inner_w = card_w - pad_x * 2.0f;
        const float row_h = Hud::UiTextHeight(body_s) + u * 19.5f;
        const float list_h = row_h * static_cast<float>(visible_rows) + u * 8.0f;
        const float header_h = Hud::UiTextHeight(title_s) + u * 18.0f;
        const float footer_h = Hud::UiTextHeight(sub_s) + u * 22.0f;
        const float card_h = std::min(content.Height(), pad_y * 2.0f + header_h + list_h + footer_h);
        const float px = content.left + (content.Width() - card_w) * 0.5f;
        const float py = content.top + (content.Height() - card_h) * 0.5f;

        hud.GlassCard(px, py, card_w, card_h, u * 22.0f, HudColor{0.10f, 0.10f, 0.11f, 0.94f});

        const float x = px + pad_x;
        float y = py + pad_y;
        hud.UiText(x, y, title_s, "Quick Menu", ThemeTokens::text_primary);

        const bbx::bridge::PerfSnapshot perf = bbx::bridge::SnapshotPerf();
        char badge_buf[64];
        std::snprintf(badge_buf, sizeof(badge_buf), "%.0f FPS  |  %s",
                      static_cast<double>(perf.fps),
                      RenderResShortLabel(g_session.model.render_res_mode));
        const float pill_h = Hud::UiTextHeight(sub_s) + u * 10.0f;
        const float pill_w = Hud::UiTextWidth(badge_buf, sub_s) + std::max(8.0f, pill_h * 0.42f) * 2.0f;
        hud.PillBadge(x + inner_w - pill_w, y + u * 2.0f, pill_h, badge_buf, sub_s,
                      ThemeTokens::accent_soft, ThemeTokens::accent);
        y += header_h;

        hud.RoundedPanel(x, y, inner_w, list_h, u * 14.0f, ThemeTokens::surface_elevated);
        float ry = y + u * 4.0f;
        for (std::size_t i = first_row; i < end_row; ++i) {
            const QuickRow& row = rows[i];
            const bool sel = (i == g_session.quick_menu_selected);
            const float text_y = ry + (row_h - Hud::UiTextHeight(body_s)) * 0.5f;

            if (sel) {
                const HudColor bg = row.is_primary
                                        ? ThemeTokens::accent_deep
                                        : (row.is_destructive ? ThemeTokens::danger_soft
                                                              : ThemeTokens::accent_soft);
                hud.RoundedPanel(x + u * 5.0f, ry + u * 2.0f, inner_w - u * 10.0f, row_h - u * 4.0f,
                                 u * 10.0f, bg);
            } else if (i > first_row) {
                hud.Hairline(x + u * 18.0f, ry, inner_w - u * 36.0f, ThemeTokens::divider);
            }

            const HudColor lcol = row.is_destructive ? ThemeTokens::danger : ThemeTokens::text_primary;
            const float left_edge = x + u * 18.0f;
            const float right_edge = x + inner_w - u * 18.0f;
            if (row.is_toggle) {
                const float sw_h = u * 20.0f;
                const float sw_w = sw_h * 1.75f;
                hud.UiText(left_edge, text_y, body_s,
                           FitTextToWidth(row.label, body_s,
                                          right_edge - sw_w - left_edge - u * 12.0f), lcol);
                hud.ToggleSwitch(right_edge - sw_w, ry + (row_h - sw_h) * 0.5f, sw_h, row.toggle_on, sel);
            } else if (!row.value.empty()) {
                const std::string val_str = sel ? ("< " + row.value + " >") : row.value;
                const std::string fitted_value = FitTextToWidth(val_str, body_s, inner_w * 0.46f);
                const float vw = Hud::UiTextWidth(fitted_value, body_s);
                hud.UiText(left_edge, text_y, body_s,
                           FitTextToWidth(row.label, body_s,
                                          right_edge - vw - left_edge - u * 12.0f), lcol);
                hud.UiText(right_edge - vw, text_y, body_s, fitted_value,
                           sel ? ThemeTokens::accent : ThemeTokens::text_muted);
            } else {
                const float chev_s = row.is_primary ? u * 11.0f : 0.0f;
                hud.UiText(left_edge, text_y, body_s,
                           FitTextToWidth(row.label, body_s,
                                          right_edge - chev_s - left_edge - u * 12.0f), lcol);
                if (row.is_primary) {
                    hud.ChevronRight(right_edge - chev_s, ry + (row_h - chev_s) * 0.5f, chev_s,
                                     sel ? ThemeTokens::text_primary : ThemeTokens::text_dim);
                }
            }
            ry += row_h;
        }
        y += list_h + u * 14.0f;

        hud.UiText(x + u * 4.0f, y, sub_s, "A / Left-Right: Adjust   |   B or LS + RS: Resume",
                   ThemeTokens::text_dim);
        char sc[48];
        std::snprintf(sc, sizeof(sc), "%zu-%zu of %zu", first_row + 1u, end_row, total_rows);
        const float sw = Hud::UiTextWidth(sc, sub_s);
        hud.UiText(x + inner_w - sw - u * 4.0f, y, sub_s, sc, ThemeTokens::text_muted);
    }
}

// One frame, drawn by the only renderer this target has. When the device is not
// up - or a present fails because it went away - the loop keeps running and the
// 1 Hz gate line keeps printing why; there is no second renderer to fall back to
// and no reason to exit.
// The card that says the pad is gone. Drawn on top of everything, inside the TV
// safe area, in the theme's warning colour: a player who just unplugged a
// controller needs one sentence, not a log line.
void AppendControllerLostCard(bbx::platform::Hud& hud) {
    if (!g_controller_lost.load(std::memory_order_relaxed)) return;
    using bbx::platform::Hud;
    using bbx::platform::HudColor;
    using bbx::platform::ThemeTokens;
    const float u = std::clamp(hud.Height() / bbx::platform::kReferenceHeightPx, 0.65f, 2.2f);
    const bbx::platform::SafeInsets safe = hud.SafeArea();
    const float title_s = 2.4f * u;
    const float body_s = 1.8f * u;
    const std::string title = "Controller disconnected";
    const std::string body =
        "Press the Xbox button to reconnect. Input is paused so nothing runs blind.";
    const float card_w = std::min(safe.Width(hud.Width()) * 0.8f, u * 720.0f);
    const float pad = u * 22.0f;
    const float card_h = pad * 2.0f + Hud::UiTextHeight(title_s) + u * 10.0f +
                         Hud::UiTextHeight(body_s);
    const float cx = (hud.Width() - card_w) * 0.5f;
    const float cy = (hud.Height() - card_h) * 0.5f;
    hud.RoundedPanel(cx, cy, card_w, card_h, u * 18.0f, ThemeTokens::surface_elevated);
    hud.Hairline(cx + u * 18.0f, cy, card_w - u * 36.0f, ThemeTokens::border);
    float y = cy + pad;
    const float title_w = Hud::UiTextWidth(title, title_s);
    hud.UiText(cx + (card_w - title_w) * 0.5f, y, title_s, title, ThemeTokens::warning);
    y += Hud::UiTextHeight(title_s) + u * 10.0f;
    // The body is truncated to the card, not squeezed: at 720p the sentence is
    // longer than the card is wide.
    std::string fitted = body;
    while (!fitted.empty() && Hud::UiTextWidth(fitted, body_s) > card_w - pad * 2.0f) {
        fitted.pop_back();
    }
    const float body_w = Hud::UiTextWidth(fitted, body_s);
    hud.UiText(cx + (card_w - body_w) * 0.5f, y, body_s, fitted, ThemeTokens::text_muted);
}

void DrawFrame() {
    if (g_session.gpu) {
        g_ui_loop_phase.store("DrawFrame_BuildHud", std::memory_order_release);
        bbx::platform::Hud hud = g_session.gpu->BuildReportHud();
        AppendLauncherToHud(hud);
        AppendInGameOverlays(hud);
        // The launcher is a 10-foot menu, so it carries the 10-foot hint bar: the
        // buttons are the only manual there is, and they are at the bottom edge
        // inside the 5% safe area. The in-game overlays do not get it - a hint bar
        // over Bloodborne's HUD is furniture, not help.
        if (bbx::bridge::Flips() == 0 && !bbx::bridge::Running()) {
            const float u = std::clamp(hud.Height() / bbx::platform::kReferenceHeightPx, 0.65f, 2.2f);
            hud.HintBar("A  Select     B  Back     LB / RB  Tabs     Menu  Hunter Name     LS + RS  Quick Menu",
                        1.80f * u);
        }
        AppendControllerLostCard(hud);
        // Only unlock VSync / VRR tearing while Bloodborne is actually running
        // *and guest frames are flowing*; keeping the launcher, shader baker
        // and the .gfx loading burst synced to display refresh avoids spinning
        // past the compositor (and, with tearing off, makes Present's own
        // vblank wait the backpressure the flip queue needs).
        const bool vsync =
            !bbx::bridge::Running() ||
            g_present_idle_vsync.load(std::memory_order_relaxed) ||
            bbx::bridge::VsyncEnabled();
        g_ui_loop_phase.store("DrawFrame_Present", std::memory_order_release);
        const auto present_begin = std::chrono::steady_clock::now();
        const bbx::d3d12::Status status =
            g_session.gpu->Present(hud, vsync, g_session.model.sharp_upscale);
        g_session.present_call_ms =
            std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - present_begin).count();
        g_ui_loop_phase.store("DrawFrame_PostPresent", std::memory_order_release);
        if (status == bbx::d3d12::Status::kOk) {
            if (g_session.gpu->LastFramePresented()) {
                g_present_count.fetch_add(1, std::memory_order_relaxed);
                g_last_present_tick_ms.store(
                    static_cast<std::uint64_t>(::GetTickCount64()) | 1ull,
                    std::memory_order_release);
                (void)Steps().FirstFramePresented();
                // The guard's only evidence of health is frames reaching the display:
                // a launch that gets here and stays here for kBootGuardHealthySeconds
                // clears its marker, so the next launch is not treated as a crash.
                const double seconds = static_cast<double>(bbx::platform::LogElapsedMs()) / 1000.0;
                if (bbx::platform::BootGuardHealthyTick(seconds)) {
                    bbx::platform::LogMirroredMessage(
                        bbx::platform::Level::kInfo,
                        "boot guard: cleared after %.1f s of presented frames (%llu presents)",
                        seconds, static_cast<unsigned long long>(g_present_count.load()));
                } else if (g_present_count.load(std::memory_order_relaxed) == 1) {
                    bbx::platform::BootGuardStage(bbx::platform::boot_stage::kPresent);
                }
            }
            if (GuestActiveForWatchdog()) {
                const bbx::platform::D3d12Session::FrameTiming ft =
                    g_session.gpu->LastFrameTiming();
                if (ft.ran_end_frame) {
                    const bbx::core::PresentLatencyAction act =
                        g_present_tripwire.Observe(ft.end_frame_ms, ft.dxgi_present_ms);
                    if (act.abort) {
                        const std::uint64_t cp_bl = bbx::bridge::CpBacklog();
                        const std::uint32_t gthreads =
                            bbx::winpthreads::ActiveGuestThreadCount();
                        char detail[384];
                        std::snprintf(
                            detail, sizeof(detail),
                            "present tripwire ABORT: latency=%llu ms (end_frame=%llu ms, "
                            "submit=%llu ms, dxgi=%llu ms [qmu=%llu ms + call=%llu ms], "
                            "cp_backlog=%llu, active_guest_threads=%u, "
                            "consecutive_over_1000ms=%u, max_present_ms_abort=%llu ms)\n",
                            static_cast<unsigned long long>(act.latency_ms),
                            static_cast<unsigned long long>(ft.end_frame_ms),
                            static_cast<unsigned long long>(ft.submit_ms),
                            static_cast<unsigned long long>(ft.dxgi_present_ms),
                            static_cast<unsigned long long>(ft.queue_mutex_wait_ms),
                            static_cast<unsigned long long>(ft.dxgi_call_ms),
                            static_cast<unsigned long long>(cp_bl),
                            static_cast<unsigned>(gthreads),
                            static_cast<unsigned>(act.consecutive_slow),
                            static_cast<unsigned long long>(g_present_tripwire.SingleAbortMs()));
                        EmergencyExitOnGpuHang(act.abort_reason, detail);
                    } else if (act.warn) {
                        const std::uint64_t cp_bl = bbx::bridge::CpBacklog();
                        const std::uint32_t gthreads =
                            bbx::winpthreads::ActiveGuestThreadCount();
                        bbx::platform::LogMirroredMessage(
                            bbx::platform::Level::kWarn,
                            "present tripwire: slow frame latency=%llu ms (end_frame=%llu ms, "
                            "submit=%llu ms, dxgi=%llu ms [qmu=%llu ms + call=%llu ms], "
                            "cp_backlog=%llu, active_guest_threads=%u, "
                            "consecutive_over_1000ms=%u, cooldown=%u ms)",
                            static_cast<unsigned long long>(act.latency_ms),
                            static_cast<unsigned long long>(ft.end_frame_ms),
                            static_cast<unsigned long long>(ft.submit_ms),
                            static_cast<unsigned long long>(ft.dxgi_present_ms),
                            static_cast<unsigned long long>(ft.queue_mutex_wait_ms),
                            static_cast<unsigned long long>(ft.dxgi_call_ms),
                            static_cast<unsigned long long>(cp_bl),
                            static_cast<unsigned>(gthreads),
                            static_cast<unsigned>(act.consecutive_slow),
                            static_cast<unsigned>(act.cooldown_ms));
                        if (act.cooldown && act.cooldown_ms > 0) {
                            ::Sleep(act.cooldown_ms);
                        }
                    }
                }
            } else {
                g_present_tripwire.Reset();
            }
            return;
        }
        g_session.display_fault = std::string("present failed (") +
                                  bbx::d3d12::StatusName(status) + ")";
        SetDisplayFault(g_session.display_fault);
        if (GuestActiveForWatchdog()) {
            // Leaving 25+ guest threads spinning after a GPU hang can lock up
            // the Xbox Series S shell; flush logs + 8-entry submit ring once
            // and exit immediately without waiting on guest threads or D3D12
            // teardown so the console returns cleanly to Dev Home.
            char msg[160];
            std::snprintf(msg, sizeof(msg), "d3d12: present failed (%s)",
                          bbx::d3d12::StatusName(status));
            EmergencyExitOnGpuHang(msg, nullptr);
        }
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kError,
            "d3d12: present failed (%s); stopping to prevent console lockup",
            bbx::d3d12::StatusName(status));
        g_session.gpu->Destroy();
        g_session.gpu.reset();
        SetUiBlocker("display down (no D3D12 device)");
    }
}

// Acquires the console's display on the CoreWindow stored in SetWindow (never
// re-fetched via CoreWindow::GetForCurrentThread) and on nothing else: no
// SDL_Init, no SDL_CreateWindow, no SDL renderer. SDL cannot initialise under
// UWP, so a fallback to it is not a fallback - it is a guaranteed failure that
// hides the real reason. When D3D12 cannot come up the reason is logged in plain
// English, the window stays alive, and the 1 Hz gate line keeps saying so.
std::uint64_t SteadyNowNs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

bool ReadAllowTearingForSwapchain() {
    // #16 ALLOW_TEARING hard ban: on Xbox UWP CoreWindow swapchains, enabling
    // DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING triggers instant 0x887A0005 →
    // 0x887A0007 (DXGI_ERROR_DEVICE_RESET). Never enable it, regardless of ini.
    // VSync is toggled solely via SyncInterval (1 vs 0).
    return false;
}

bool AcquireDisplay(const winrt::Windows::UI::Core::CoreWindow& stored_window) {
    IUnknown* window_abi = nullptr;
    std::uint32_t window_width = 1920;
    std::uint32_t window_height = 1080;
    if (stored_window) {
        try {
            const winrt::Windows::Foundation::Rect bounds = stored_window.Bounds();
            const float scale = bbx::platform::CompositionScale();
            const float phys_w = std::round(bounds.Width * scale);
            const float phys_h = std::round(bounds.Height * scale);
            if (phys_w >= 320.0f && phys_h >= 240.0f) {
                window_width = static_cast<std::uint32_t>(phys_w);
                window_height = static_cast<std::uint32_t>(phys_h);
            }
        } catch (const winrt::hresult_error& err) {
            bbx::platform::LogMirroredMessage(
                bbx::platform::Level::kWarn,
                "display: stored_window.Bounds() threw 0x%08x; keeping 1920x1080",
                static_cast<unsigned>(err.code().value));
        }
        window_abi = static_cast<IUnknown*>(winrt::get_abi(stored_window));
    }
    bbx::platform::LogMirroredMessage(
        bbx::platform::Level::kInfo,
        "display: using stored CoreWindow=%p (%ux%u, not CoreWindow::GetForCurrentThread)",
        static_cast<const void*>(window_abi), window_width, window_height);

    SetUiBlocker("D3d12Session::Create");
    bbx::platform::BootGuardStage(bbx::platform::boot_stage::kDevice);
    const bool allow_tearing = ReadAllowTearingForSwapchain();
    g_session.gpu = std::make_unique<bbx::platform::D3d12Session>();
    const bbx::d3d12::Status status =
        g_session.gpu->Create(window_abi, window_width, window_height, false, allow_tearing);
    if (status == bbx::d3d12::Status::kOk) {
        g_session.gpu->SetHangCallback(&OnGpuHangCallback, nullptr);
        bbx::bridge::SetDisplayMetrics(static_cast<int>(g_session.gpu->OutputWidth()),
                                       static_cast<int>(g_session.gpu->OutputHeight()),
                                       g_session.gpu->RefreshHz());
        const bbx::platform::GpuReport& report = g_session.gpu->Report();
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kInfo, "d3d12: %s, %s, self-test %s",
            report.adapter.c_str(), report.swapchain.c_str(), report.selftest.c_str());
        if (!report.guest.empty()) {
            bbx::platform::LogF("d3d12: %s", report.guest.c_str());
        }
        g_session.display_fault.clear();
        ClearDisplayFault();
        g_display_ready.store(true, std::memory_order_relaxed);
        SetUiBlocker("none");
        Steps().DisplayAcquired("d3d12");
        return true;
    }

    // No SDL fallback exists on this target. Say what failed, in words, and leave
    // the window up: the loop below keeps pumping the dispatcher and the gate line
    // reports the same line once a second.
    g_session.display_fault = std::string("d3d12 unavailable (") +
                              bbx::d3d12::StatusName(status) + ")";
    SetDisplayFault(g_session.display_fault);
    bbx::platform::LogMirroredMessage(
        bbx::platform::Level::kError,
        "display: the D3D12 display could not be acquired (%s). This console build "
        "has no SDL fallback - SDL cannot initialise under UWP - so the window stays "
        "up and the gate line below repeats this once a second.",
        bbx::d3d12::StatusName(status));
    if (!stored_window) {
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kError,
            "display: no CoreWindow was ever stored in SetWindow, so there is nothing "
            "to create a swapchain for");
    }
    if (g_session.gpu) {
        const bbx::platform::GpuReport& report = g_session.gpu->Report();
        if (!report.adapter.empty() || !report.swapchain.empty()) {
            bbx::platform::LogMirroredMessage(bbx::platform::Level::kError,
                                              "display: adapter \"%s\", swapchain \"%s\"",
                                              report.adapter.c_str(),
                                              report.swapchain.c_str());
        }
    }
    g_session.gpu.reset();
    SetUiBlocker("display down (no D3D12 device)");
    g_display_ready.store(false, std::memory_order_relaxed);
    return false;
}

void InitGamepadInput() {
    std::uint32_t winrt_pads = 0;
    std::uint32_t raw_pads = 0;
    try {
        using winrt::Windows::Gaming::Input::Gamepad;
        using winrt::Windows::Gaming::Input::RawGameController;
        bbx::platform::GamepadCache::Instance().SeedInitial(&winrt_pads, &raw_pads);
        static std::once_flag hotplug_once;
        std::call_once(hotplug_once, []() {
            try {
                Gamepad::GamepadAdded([](const auto&, const Gamepad& pad) {
                    const std::uint32_t total =
                        bbx::platform::GamepadCache::Instance().OnGamepadAdded(pad);
                    bbx::platform::LogF("input: Gamepad connected (total=%u)", total);
                    // Reconnecting clears the disconnect: the player is holding a pad
                    // again, and the guest's input resumes where it stopped.
                    if (g_controller_lost.exchange(false, std::memory_order_relaxed)) {
                        bbx::bridge::SetGuestInputSuppressed(false);
                        bbx::platform::LogMirroredMessage(
                            bbx::platform::Level::kInfo,
                            "input: controller reconnected; guest input resumed");
                    }
                });
                Gamepad::GamepadRemoved([](const auto&, const Gamepad& pad) {
                    std::uint32_t pads_now = 0;
                    std::uint32_t remaining = 0;
                    bbx::platform::GamepadCache::Instance().OnGamepadRemoved(pad, &pads_now,
                                                                             &remaining);
                    bbx::platform::LogF("input: Gamepad disconnected (total=%u)", pads_now);
                    if (remaining == 0 && bbx::bridge::Running()) {
                        // Every pad is gone: neutralise the pad the HLE keeps reading
                        // and say why on screen. A stuck thumbstick on a black screen
                        // is how a disconnect turns into a lost character.
                        g_controller_lost.store(true, std::memory_order_relaxed);
                        bbx::bridge::SetGuestInputSuppressed(true);
                        bbx::platform::LogMirroredMessage(
                            bbx::platform::Level::kWarn,
                            "input: no controller left; guest input suppressed until one "
                            "reconnects (press the Xbox button)");
                    }
                });
                RawGameController::RawGameControllerAdded(
                    [](const auto&, const RawGameController& raw) {
                        const std::uint32_t total =
                            bbx::platform::GamepadCache::Instance().OnRawAdded(raw);
                        bbx::platform::LogF("input: RawGameController connected (total=%u)",
                                            total);
                        if (g_controller_lost.exchange(false, std::memory_order_relaxed)) {
                            bbx::bridge::SetGuestInputSuppressed(false);
                            bbx::platform::LogMirroredMessage(
                                bbx::platform::Level::kInfo,
                                "input: controller reconnected; guest input resumed");
                        }
                    });
                RawGameController::RawGameControllerRemoved(
                    [](const auto&, const RawGameController& raw) {
                        const std::uint32_t total =
                            bbx::platform::GamepadCache::Instance().OnRawRemoved(raw);
                        bbx::platform::LogF("input: RawGameController disconnected (total=%u)",
                                            total);
                    });
            } catch (...) {
            }
        });
    } catch (const winrt::hresult_error& err) {
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kWarn,
            "input: Windows.Gaming.Input threw 0x%08x while listing gamepads",
            static_cast<unsigned>(err.code().value));
    }
    bbx::platform::LogMirroredMessage(
        bbx::platform::Level::kInfo,
        "input: winrt_gamepads=%u, raw_controllers=%u (no SDL input stack)", winrt_pads, raw_pads);
}

// Only the device and the swapchain go away here: there is no SDL window, pad or
// renderer to shut down.
void ShutdownDisplay() {
    if (g_session.gpu) {
        // Waits for the GPU before the device and the swapchain go away: a released
        // swapchain with a frame in flight is a device-removed in the log.
        bbx::platform::LogF("d3d12: shutting down; %s", g_session.gpu->Report().selftest.c_str());
        g_session.gpu->Destroy();
        g_session.gpu.reset();
    }
    g_display_ready.store(false, std::memory_order_relaxed);
}

void LoadSettings() {
    std::string text;
    const std::string path = bbx::platform::Local("bbxbox.ini");
    const bool first_run = !bbx::platform::ReadText(path, text) || text.empty();
    if (first_run) {
        text = bbx::platform::DefaultIni();
        // Default Xbox Series S to 720p (1280x720) internal render (upscaled via
        // FSR RCAS) on a fresh install so it stays comfortably inside its RAM ceiling.
        const bbx::platform::ConsoleCaps caps =
            g_session.gpu ? g_session.gpu->Console()
                          : bbx::platform::ConsoleCapsFor(bbx::platform::QueryConsoleModel());
        if (caps.default_render_res_mode != 0) {
            (void)bbx::platform::IniSet(text, "video", "render_res_mode",
                                        std::to_string(caps.default_render_res_mode));
        }
        if (!bbx::platform::WriteText(path, text)) {
            bbx::platform::LogMessage(bbx::platform::Level::kWarn, "could not write %s", path.c_str());
        }
    }
    g_session.ini_text = text;
    g_session.ini = bbx::platform::ParseIni(text);
    // One-time migration for pre-existing bbxbox.ini files from builds that
    // defaulted to allow_tearing=1 or left vsync=0 unthrottled (flooding the
    // Xbox compositor at 100+ FPS). Users can still toggle VSync afterwards;
    // video.pacing_v2=1 marks migration complete so future choices persist.
    if (!first_run && !bbx::platform::IniFlag(g_session.ini, "video.pacing_v2", false)) {
        const bool had_vsync = bbx::platform::IniFlag(g_session.ini, "video.vsync", true);
        const bool had_tearing = bbx::platform::IniFlag(g_session.ini, "video.allow_tearing", false);
        bool changed = false;
        if (!had_vsync && bbx::platform::IniSet(text, "video", "vsync", "1")) {
            changed = true;
        }
        if (had_tearing && bbx::platform::IniSet(text, "video", "allow_tearing", "0")) {
            changed = true;
        }
        if (bbx::platform::IniSet(text, "video", "pacing_v2", "1")) {
            changed = true;
        }
        if (changed) {
            g_session.ini_text = text;
            g_session.ini = bbx::platform::ParseIni(text);
            (void)bbx::platform::WriteText(path, text);
            if (!had_vsync || had_tearing) {
                bbx::platform::LogMirroredMessage(
                    bbx::platform::Level::kInfo,
                    "video: migrated legacy bbxbox.ini (vsync=%d allow_tearing=%d -> vsync=1 "
                    "allow_tearing=0) to prevent unthrottled compositor flood",
                    had_vsync ? 1 : 0, had_tearing ? 1 : 0);
            }
        }
    }
    // Modded/localized eboots are allowed by default (v1.09 anchor verification
    // still runs automatically and enables full patches whenever anchors match).
    g_session.model.mods_enabled = bbx::platform::IniFlag(g_session.ini, "dump.mods", true);
    g_session.model.modded_eboot_ok = bbx::platform::IniFlag(g_session.ini, "dump.modded_eboot", true);

    // Video & overlay settings persisted across launches (Xbox defaults:
    // vsync=1, allow_tearing=0, fps_cap=30).
    const std::string fps_str = bbx::platform::IniGet(g_session.ini, "video.fps_cap", "30");
    g_session.model.fps_cap = (fps_str == "60") ? 60 : 30;
    g_session.model.render_res_mode = ParseIntClamped(
        bbx::platform::IniGet(g_session.ini, "video.render_res_mode", "0"), 0, 0, 3);
    g_session.model.vsync = bbx::platform::IniFlag(g_session.ini, "video.vsync", true);
    g_session.model.allow_tearing =
        bbx::platform::IniFlag(g_session.ini, "video.allow_tearing", false);
    bbx::platform::LogMirroredMessage(
        bbx::platform::Level::kInfo,
        "video: pacing configured (vsync=%d, allow_tearing=%d, fps_cap=%d)",
        g_session.model.vsync ? 1 : 0, g_session.model.allow_tearing ? 1 : 0,
        g_session.model.fps_cap);
    g_session.model.sharp_upscale =
        bbx::platform::IniFlag(g_session.ini, "video.sharp_upscale", true);
    g_session.model.perf_hud = bbx::platform::IniFlag(g_session.ini, "video.perf_hud", false);

    // Gameplay, performance, shadows, post-processing, camera, and controller deadzone settings.
    g_session.model.skip_logos =
        bbx::platform::IniFlag(g_session.ini, "gameplay.skip_logos", true);
    g_session.model.enhancements =
        bbx::platform::IniFlag(g_session.ini, "gameplay.enhancements", true);
    g_session.model.auto_backup_saves =
        bbx::platform::IniFlag(g_session.ini, "gameplay.auto_backup_saves", true);
    g_session.model.performance_mode =
        bbx::platform::IniFlag(g_session.ini, "graphics.performance_mode", false);
    g_session.model.ssao = bbx::platform::IniFlag(g_session.ini, "graphics.ssao", true);
    g_session.model.anti_alias =
        bbx::platform::IniFlag(g_session.ini, "graphics.anti_alias", true);
    g_session.model.dynamic_shadows =
        bbx::platform::IniFlag(g_session.ini, "graphics.dynamic_shadows", true);
    g_session.model.shadow_resolution = ParseIntClamped(
        bbx::platform::IniGet(g_session.ini, "graphics.shadow_resolution", "2"), 2, 0, 3);
    g_session.model.lod_bias = ParseIntClamped(
        bbx::platform::IniGet(g_session.ini, "graphics.lod_bias", "0"), 0, -2, 2);
    g_session.model.chromatic_aberration =
        bbx::platform::IniFlag(g_session.ini, "graphics.chromatic_aberration", true);
    g_session.model.motion_blur =
        bbx::platform::IniFlag(g_session.ini, "graphics.motion_blur", true);
    g_session.model.depth_of_field =
        bbx::platform::IniFlag(g_session.ini, "graphics.depth_of_field", true);
    g_session.model.vignette =
        bbx::platform::IniFlag(g_session.ini, "graphics.vignette", true);
    g_session.model.fov_percent =
        ParseIntClamped(bbx::platform::IniGet(g_session.ini, "graphics.fov_percent", "100"),
                        100, 100, 125);
    g_session.model.camera_distance_percent = ParseIntClamped(
        bbx::platform::IniGet(g_session.ini, "graphics.camera_distance_percent", "100"),
        100, 90, 130);
    g_session.model.stick_deadzone_percent = ParseIntClamped(
        bbx::platform::IniGet(g_session.ini, "controls.stick_deadzone_percent", "10"),
        10, 0, 20);
    g_session.model.camera_sensitivity_percent = ParseIntClamped(
        bbx::platform::IniGet(g_session.ini, "controls.camera_sensitivity_percent", "100"),
        100, 50, 150);
    g_session.model.invert_camera_x = bbx::platform::IniFlag(g_session.ini, "controls.invert_camera_x", false);
    g_session.model.invert_camera_y = bbx::platform::IniFlag(g_session.ini, "controls.invert_camera_y", false);
    g_session.model.master_volume_percent = ParseIntClamped(
        bbx::platform::IniGet(g_session.ini, "audio.master_volume_percent", "100"), 100, 0, 100);
    g_session.model.telemetry_visible =
        bbx::platform::IniFlag(g_session.ini, "debug.telemetry_visible", true);
    g_session.model.verbose_logging =
        bbx::platform::IniFlag(g_session.ini, "debug.verbose_logging", false);
    g_session.model.safe_mode_next_boot =
        bbx::platform::IniFlag(g_session.ini, "debug.safe_mode_next_boot", false);

    // Active Xbox Series X|S resource caps protecting OS, UI and watchdog cores.
    g_session.model.reserve_os_cores = ParseIntClamped(
        bbx::platform::IniGet(g_session.ini, "xbox.reserve_os_cores", "2"), 2, 0, 4);
    g_session.model.guest_max_cores = ParseIntClamped(
        bbx::platform::IniGet(g_session.ini, "xbox.guest_max_cores", "4"), 4, 1, 64);
    g_session.model.max_cp_backlog = ParseIntClamped(
        bbx::platform::IniGet(g_session.ini, "xbox.max_cp_backlog", "2"), 2, 1, 16);
    g_session.model.max_present_ms_abort = ParseIntClamped(
        bbx::platform::IniGet(g_session.ini, "xbox.max_present_ms_abort", "1800"), 1800, 600,
        3500);
    g_session.model.io_read_mb_per_s = ParseIntClamped(
        bbx::platform::IniGet(g_session.ini, "xbox.io_read_mb_per_s", "0"), 0, 0, 400);
    g_session.model.skip_gpu_untile = ParseIntClamped(
        bbx::platform::IniGet(g_session.ini, "xbox.skip_gpu_untile", "0"), 0, 0, 1);
    // Runtime USB mirror OFF by default: mirrored writes land on the same USB
    // device the game streams its dump from (log-8's UI froze inside one).
    // LocalState is the log home; xbox.log_mirror=1 restores the mirror.
    const int log_mirror = ParseIntClamped(
        bbx::platform::IniGet(g_session.ini, "xbox.log_mirror", "0"), 0, 0, 1);
    bbx::platform::LogSetMirrorEnabled(log_mirror != 0);
    LogMessage(bbx::platform::Level::kInfo, "log mirror: runtime writes %s (xbox.log_mirror=%d)",
               log_mirror != 0 ? "ENABLED to <dump>\\bbxbox_logs" : "disabled (LocalState only)",
               log_mirror);
    ApplyXboxResourceCaps(/*pin_caller_as_ui=*/true, /*log_result=*/true);

    // Honor per-launch protocol overrides (`bbxbox:?cmd=... --fps=60 --res=900p`).
    {
        std::lock_guard<std::mutex> lk(g_protocol_mu);
        if (g_protocol_args.fps_cap == 30 || g_protocol_args.fps_cap == 60) {
            g_session.model.fps_cap = g_protocol_args.fps_cap;
        }
        if (g_protocol_args.render_res_mode >= 0 && g_protocol_args.render_res_mode <= 3) {
            g_session.model.render_res_mode = g_protocol_args.render_res_mode;
        }
    }

    const bool safe_mode_requested = g_session.model.safe_mode_next_boot;
    if (safe_mode_requested || bbx::platform::InSafeMode()) {
        ApplySafeSeriesSDefaults();
        g_session.model.render_res_mode = 3;  // 960x540 (540p) in Safe Mode
        g_session.model.safe_mode_next_boot = false;  // one-shot recovery profile
        g_session.model.status_banner =
            "Safe Mode (960x540) settings applied for this launch; review Display settings when ready.";
    }
    LoadHunterName();
    bbx::platform::LogSetLevel(g_session.model.verbose_logging
                                   ? bbx::platform::Level::kDebug
                                   : bbx::platform::Level::kInfo);
    SyncBridgeSettings();
    if (safe_mode_requested) SaveLayoutSettings();
    g_settings_loaded.store(true, std::memory_order_release);
}

std::string NormalizeScanPath(std::string path) {
    for (char& ch : path) {
        if (ch == '/') ch = '\\';
    }
    while (path.size() > 3 && path.back() == '\\') {
        path.pop_back();
    }
    return path;
}

std::string JoinScanPath(const std::string& parent, const std::string& child) {
    if (parent.empty()) return NormalizeScanPath(child);
    std::string joined = parent;
    if (joined.back() != '\\' && joined.back() != '/') joined.push_back('\\');
    joined += child;
    return NormalizeScanPath(std::move(joined));
}

void RestoreDump() {
    Steps().DumpScanStarted();
    bbx::platform::ResetUsbAccessDenied();
    const bbx::platform::DumpFs fs = bbx::platform::MakeDumpFs();
    const std::string token = bbx::platform::IniGet(g_session.ini, "dump.token", "");
    std::string path = bbx::platform::IniGet(g_session.ini, "dump.path", "");
    if (!token.empty()) {
        // Keep the saved token even if the USB drive is temporarily unplugged
        // so SaveLayoutSettings never wipes a valid FutureAccessList grant.
        g_session.usb_token = token;
        std::string granted;
        if (bbx::platform::ResolveGrant(token, granted)) {
            path = granted;
        }
    }
    std::string protocol_dump_path;
    {
        std::lock_guard<std::mutex> lk(g_protocol_mu);
        protocol_dump_path = g_protocol_args.dump_path;
    }
    if (!protocol_dump_path.empty()) {
        path = protocol_dump_path;
    }

    std::vector<std::string> candidates;
    const auto add_candidate = [&candidates](const std::string& raw) {
        if (raw.empty()) return;
        const std::string norm = NormalizeScanPath(raw);
        if (norm.empty()) return;
        if (std::find(candidates.begin(), candidates.end(), norm) == candidates.end()) {
            candidates.push_back(norm);
        }
    };

    const auto ascii_lower = [](char c) {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    const auto equals_icase = [&ascii_lower](const std::string& a, const char* b) {
        std::size_t i = 0;
        for (; i < a.size() && b[i] != '\0'; ++i) {
            if (ascii_lower(a[i]) != ascii_lower(b[i])) return false;
        }
        return i == a.size() && b[i] == '\0';
    };
    const auto starts_with_icase = [&ascii_lower](const std::string& a, const char* prefix) {
        std::size_t i = 0;
        for (; prefix[i] != '\0'; ++i) {
            if (i >= a.size() || ascii_lower(a[i]) != ascii_lower(prefix[i])) return false;
        }
        return true;
    };

    // Fast-path: probe the explicit protocol or saved bbxbox.ini dump path first
    // so launches with an already-configured dump skip the ~3s multi-drive crawl.
    std::vector<std::string> found_dumps;
    const auto probe_dump_candidate = [&](const std::string& candidate) -> bool {
        const std::string resolved = bbx::platform::ResolveDumpRoot(fs, candidate);
        if (!bbx::platform::IsDumpRoot(fs, resolved)) return false;
        const std::optional<bbx::platform::SfoInfo> info =
            bbx::platform::ReadDumpInfo(fs, resolved);
        if (info && info->Valid()) {
            const std::string norm = NormalizeScanPath(resolved);
            if (std::find(found_dumps.begin(), found_dumps.end(), norm) == found_dumps.end()) {
                found_dumps.push_back(norm);
            }
            return true;
        }
        return false;
    };

    add_candidate(protocol_dump_path);
    add_candidate(path);
    for (const std::string& saved_candidate : candidates) {
        if (probe_dump_candidate(saved_candidate)) break;
    }

    if (found_dumps.empty()) {
        const std::size_t already_checked = candidates.size();
        const auto is_skipped_dir = [&](const std::string& name) {
            return name == "." || name == ".." || equals_icase(name, "bbxbox_logs") ||
                   equals_icase(name, "WindowsApps") || equals_icase(name, "WdpTempWebFolder") ||
                   equals_icase(name, "apps") || equals_icase(name, "shadercache") ||
                   equals_icase(name, "crashes") || equals_icase(name, "guestswap") ||
                   equals_icase(name, "guestfs") || equals_icase(name, "System Volume Information") ||
                   equals_icase(name, "$RECYCLE.BIN");
        };
        for (const std::string& root : bbx::platform::CandidateDumpRoots()) {
            add_candidate(root);
            if (fs.list_dirs) {
                const bool dev_files_root = starts_with_icase(root, "D:\\DevelopmentFiles");
                for (const std::string& child : fs.list_dirs(root)) {
                    if (is_skipped_dir(child)) continue;
                    const std::string child_path = JoinScanPath(root, child);
                    add_candidate(child_path);
                    // Also inspect common 2-level layouts such as E:\XStation\CUSA00900,
                    // E:\dumps\Bloodborne, or D:\DevelopmentFiles\XStation\Games\CUSA00900
                    // without walking the whole disk.
                    if (dev_files_root || equals_icase(child, "xstation") ||
                        equals_icase(child, "dumps") || equals_icase(child, "games") ||
                        equals_icase(child, "ps4") || starts_with_icase(child, "cusa")) {
                        for (const std::string& grandchild : fs.list_dirs(child_path)) {
                            if (is_skipped_dir(grandchild)) continue;
                            const std::string grand_path = JoinScanPath(child_path, grandchild);
                            add_candidate(grand_path);
                            if (equals_icase(grandchild, "games") ||
                                starts_with_icase(grandchild, "cusa")) {
                                for (const std::string& great : fs.list_dirs(grand_path)) {
                                    if (is_skipped_dir(great)) continue;
                                    add_candidate(JoinScanPath(grand_path, great));
                                }
                            }
                        }
                    }
                }
            }
        }
        for (std::size_t i = already_checked; i < candidates.size(); ++i) {
            (void)probe_dump_candidate(candidates[i]);
        }
    }

    g_session.discovered_dumps = found_dumps;
    if (path.empty() && !found_dumps.empty()) {
        path = found_dumps.front();
    }

    std::string preferred_patch = bbx::platform::IniGet(g_session.ini, "dump.patch_path", "");
    const std::string patch_token = bbx::platform::IniGet(g_session.ini, "dump.patch_token", "");
    if (!patch_token.empty()) {
        std::string granted_patch;
        if (bbx::platform::ResolveGrant(patch_token, granted_patch)) {
            preferred_patch = granted_patch;
            g_session.patch_token = patch_token;
        }
    }
    const bool use_patch = bbx::platform::IniFlag(g_session.ini, "dump.use_patch", true);
    g_session.layout = bbx::platform::DetectLayout(fs, path, preferred_patch, use_patch, false);
    if (!g_session.layout.layout_ok() && !found_dumps.empty() &&
        NormalizeScanPath(path) != found_dumps.front()) {
        g_session.layout =
            bbx::platform::DetectLayout(fs, found_dumps.front(), preferred_patch, use_patch, false);
    }
    if (!g_session.layout.layout_ok() && bbx::platform::SawUsbAccessDenied()) {
        g_session.model.status_banner = bbx::platform::UsbPermissionHint();
    }
    bbx::platform::LogMessage(bbx::platform::Level::kInfo, "%s",
                              bbx::platform::LayoutLogLine(g_session.layout).c_str());
    // The black box: from here on every line is also written to
    // `<dump>\bbxbox_logs\loader.log` and `errors.log` (and a fault's report to
    // `crash.log`), so a run that dies on the console is read off the player's
    // USB stick.
    if (g_session.layout.layout_ok() && !g_session.layout.base_path.empty()) {
        (void)bbx::platform::LogMirrorToUsb(g_session.layout.base_path);
    }
    Steps().DumpScanFinished(found_dumps.size());
    // Early-boot 100 ms hang heartbeat is no longer needed once the launcher is
    // live; TelemetrySampler's 5 s watchdog + stall detector takes over from here
    // without flooding errors.log or flushing USB 10 times per second.
    Steps().StopHeartbeatThread();
}

}  // namespace

namespace {

struct LauncherView : winrt::implements<LauncherView, winrt::Windows::ApplicationModel::Core::IFrameworkView> {
    winrt::Windows::UI::Core::CoreWindow window{nullptr};
    winrt::event_token closed_token_{};
    winrt::event_token visibility_token_{};
    winrt::event_token activated_token_{};
    winrt::event_token size_changed_token_{};
    winrt::event_token back_requested_token_{};
    winrt::event_token dpi_changed_token_{};
    winrt::event_token hdmi_mode_changed_token_{};
    winrt::event_token char_received_token_{};
    winrt::event_token key_down_token_{};
    winrt::event_token key_up_token_{};

    void Initialize(const winrt::Windows::ApplicationModel::Core::CoreApplicationView& app) {
        const auto init_tid = static_cast<std::uint32_t>(::GetCurrentThreadId());
        std::uint32_t expected = 0;
        (void)g_view_thread_id.compare_exchange_strong(expected, init_tid,
                                                       std::memory_order_relaxed);

        app.Activated([](const auto&,
                         const winrt::Windows::ApplicationModel::Activation::IActivatedEventArgs& args) {
            // Parse LaunchPass / RetroPass URI protocol launch parameters
            // (`bbxbox:?cmd=...&launchOnExit=...`), matching XboxEmulationHub XBSX2/RetroArch.
            try {
                using winrt::Windows::ApplicationModel::Activation::ActivationKind;
                using winrt::Windows::ApplicationModel::Activation::ProtocolActivatedEventArgs;
                if (args && args.Kind() == ActivationKind::Protocol) {
                    const auto proto = args.as<ProtocolActivatedEventArgs>();
                    if (proto && proto.Uri()) {
                        const std::string raw = winrt::to_string(proto.Uri().RawUri());
                        const bbx::platform::ProtocolLaunchArgs parsed =
                            bbx::platform::ParseProtocolUri(raw);
                        bbx::platform::LogMirroredMessage(
                            bbx::platform::Level::kInfo,
                            "protocol: activated URI=\"%s\" (autoboot=%u, force_exit=%u, path=\"%s\")",
                            raw.c_str(), static_cast<unsigned>(parsed.autoboot),
                            static_cast<unsigned>(parsed.force_exit), parsed.dump_path.c_str());
                        if (parsed.force_exit) {
                            g_session.quit = true;
                        }
                        if (parsed.valid) {
                            std::lock_guard<std::mutex> lk(g_protocol_mu);
                            g_protocol_args = parsed;
                            if (!parsed.launch_on_exit.empty()) {
                                g_launch_on_exit_uri = parsed.launch_on_exit;
                            }
                        }
                    }
                }
            } catch (const winrt::hresult_error& err) {
                bbx::platform::LogMirroredMessage(
                    bbx::platform::Level::kWarn,
                    "protocol: failed to read activation URI (0x%08x)",
                    static_cast<unsigned>(err.code().value));
            } catch (...) {
            }

            // Point 5: use the stored CoreWindow from SetWindow, never re-fetching
            // via CoreWindow::GetForCurrentThread().
            winrt::Windows::UI::Core::CoreWindow target = g_core_window.get();
            if (target) {
                target.Activate();
                Steps().LogCallback("Activated (window.Activate() called on stored CoreWindow)");
                try {
                    target.Dispatcher().ProcessEvents(
                        winrt::Windows::UI::Core::CoreProcessEventsOption::ProcessAllIfPresent);
                } catch (...) {
                }
            } else {
                Steps().LogCallback("Activated (no stored CoreWindow yet)");
            }
        });
        winrt::Windows::ApplicationModel::Core::CoreApplication::Suspending(
            [](const auto&, const winrt::Windows::ApplicationModel::SuspendingEventArgs& args) {
                winrt::Windows::ApplicationModel::SuspendingDeferral deferral{nullptr};
                try {
                    if (args) deferral = args.SuspendingOperation().GetDeferral();
                } catch (...) {
                }
                const bbx::platform::TelemetrySample mem = CachedTelemetrySample();
                bbx::platform::LogMirroredMessage(
                    bbx::platform::Level::kInfo,
                    "view: Suspending (memory=%llu/%llu MiB, presents=%llu)",
                    static_cast<unsigned long long>(mem.used_mib),
                    static_cast<unsigned long long>(mem.limit_mib),
                    static_cast<unsigned long long>(mem.presents));
                bbx::bridge::StopPadRumble();
                // PLM Suspend hygiene (#41): trim the DXGI device to release GPU
                // memory before the deferral completes, so Xbox OS does not
                // terminate the app on resume.
                if (g_session.gpu != nullptr) {
                    const bbx::d3d12::Status trim_status = g_session.gpu->TrimDevice();
                    if (trim_status != bbx::d3d12::Status::kOk) {
                        bbx::platform::LogF("PLM suspend: device Trim() returned %s",
                                            bbx::d3d12::StatusName(trim_status));
                    }
                }
                if (g_settings_loaded.load(std::memory_order_acquire)) {
                    SaveLayoutSettings();
                }
                Steps().LogCallback("Suspending");
                bbx::platform::LogFlush();
                if (deferral) {
                    try {
                        deferral.Complete();
                    } catch (...) {
                    }
                }
            });
        winrt::Windows::ApplicationModel::Core::CoreApplication::Resuming(
            [](const auto&, const auto&) {
                Steps().LogCallback("Resuming");
                // Re-check display mode after resume in case TV/HDMI state changed.
                g_display_resize_pending.store(true, std::memory_order_release);
                bbx::platform::LogFlush();
            });
        Steps().LogCallback("Initialize (registered Activated, Suspending, Resuming)");
    }

    void SetWindow(const winrt::Windows::UI::Core::CoreWindow& value) {
        window = value;
        g_core_window = winrt::agile_ref<winrt::Windows::UI::Core::CoreWindow>(value);
        const auto view_tid = static_cast<std::uint32_t>(::GetCurrentThreadId());
        g_view_thread_id.store(view_tid, std::memory_order_relaxed);
        void* const stored_abi = winrt::get_abi(value);
        g_stored_window_abi.store(stored_abi, std::memory_order_relaxed);

        bool initial_visible = false;
        try {
            if (window) initial_visible = window.Visible();
        } catch (...) {
        }
        g_app_visible.store(initial_visible, std::memory_order_relaxed);

        // Hide the OS pointer cursor so an attached USB mouse never floats over Bloodborne.
        try {
            if (window) window.PointerCursor(nullptr);
        } catch (...) {
        }

        // CRITICAL Xbox UWP fix (from XboxEmulationHub XBSX2 & RetroArch):
        // Intercept SystemNavigationManager::BackRequested so pressing B on the
        // controller (dodge/back in Bloodborne) never suspends or minimizes the app.
        try {
            const auto nav = winrt::Windows::UI::Core::SystemNavigationManager::GetForCurrentView();
            if (nav) {
                back_requested_token_ = nav.BackRequested(
                    [](const auto&, const winrt::Windows::UI::Core::BackRequestedEventArgs& ev) {
                        ev.Handled(true);
                    });
            }
        } catch (...) {
        }

        closed_token_ = window.Closed(
            [](const auto&, const winrt::Windows::UI::Core::CoreWindowEventArgs&) {
                g_window_closed.store(true, std::memory_order_relaxed);
                g_session.quit = true;
                Steps().LogCallback("Closed");
                Steps().Shutdown("window closed event");
                bbx::platform::LogFlush();
            });

        visibility_token_ = window.VisibilityChanged(
            [](const auto&, const winrt::Windows::UI::Core::VisibilityChangedEventArgs& ev) {
                const bool vis = ev.Visible();
                g_app_visible.store(vis, std::memory_order_relaxed);
                const std::uint32_t count =
                    g_visibility_events.fetch_add(1, std::memory_order_relaxed) + 1u;
                bbx::platform::LogMirroredMessage(
                    bbx::platform::Level::kInfo,
                    "view: VisibilityChanged fired (visible=%u, count=%u)",
                    static_cast<unsigned>(vis), count);
            });

        // Pause rumble and suppress guest controller input while the Xbox Guide or
        // another system overlay steals window focus, preventing stuck buttons.
        activated_token_ = window.Activated(
            [](const auto&, const winrt::Windows::UI::Core::WindowActivatedEventArgs& ev) {
                const bool active =
                    ev.WindowActivationState() !=
                    winrt::Windows::UI::Core::CoreWindowActivationState::Deactivated;
                g_window_active.store(active, std::memory_order_release);
                if (!active) {
                    bbx::bridge::StopPadRumble();
                    bbx::bridge::SetGuestInputSuppressed(true);
                } else {
                    bbx::bridge::SetGuestInputSuppressed(g_session.quick_menu_open ||
                                                         g_session.ime_open);
                }
            });

        // Dynamically resize the swapchain if CoreWindow bounds, DPI, or HDMI TV mode change.
        size_changed_token_ = window.SizeChanged(
            [](const auto&, const winrt::Windows::UI::Core::WindowSizeChangedEventArgs& ev) {
                const float scale = bbx::platform::CompositionScale();
                const float phys_w = std::round(ev.Size().Width * scale);
                const float phys_h = std::round(ev.Size().Height * scale);
                if (phys_w >= 320.0f && phys_h >= 240.0f) {
                    g_pending_resize_w.store(static_cast<std::uint32_t>(phys_w),
                                             std::memory_order_relaxed);
                    g_pending_resize_h.store(static_cast<std::uint32_t>(phys_h),
                                             std::memory_order_relaxed);
                    g_display_resize_pending.store(true, std::memory_order_release);
                }
            });

        try {
            const auto disp = winrt::Windows::Graphics::Display::DisplayInformation::GetForCurrentView();
            if (disp) {
                dpi_changed_token_ = disp.DpiChanged([](const auto&, const auto&) {
                    g_pending_resize_w.store(0, std::memory_order_relaxed);
                    g_pending_resize_h.store(0, std::memory_order_relaxed);
                    g_display_resize_pending.store(true, std::memory_order_release);
                });
            }
        } catch (...) {
        }

        try {
            const auto hdmi =
                winrt::Windows::Graphics::Display::Core::HdmiDisplayInformation::GetForCurrentView();
            if (hdmi) {
                hdmi_mode_changed_token_ = hdmi.DisplayModesChanged([](const auto&, const auto&) {
                    g_pending_resize_w.store(0, std::memory_order_relaxed);
                    g_pending_resize_h.store(0, std::memory_order_relaxed);
                    g_display_resize_pending.store(true, std::memory_order_release);
                });
            }
        } catch (...) {
        }

        // Physical USB keyboard character stream for Hunter Name / IME typing.
        char_received_token_ = window.CharacterReceived(
            [](const auto&, const winrt::Windows::UI::Core::CharacterReceivedEventArgs& ev) {
                const std::uint32_t code = ev.KeyCode();
                if (code >= 32u && code <= 126u) {
                    std::lock_guard<std::mutex> lk(g_key_mu);
                    if (g_typed_chars.size() < 64u) {
                        g_typed_chars.push_back(static_cast<char>(code));
                    }
                }
            });

        key_down_token_ = window.KeyDown(
            [](const auto&, const winrt::Windows::UI::Core::KeyEventArgs& ev) {
                using winrt::Windows::System::VirtualKey;
                const VirtualKey vk = ev.VirtualKey();
                if (vk == VirtualKey::Back) {
                    g_key_backspace.store(true, std::memory_order_release);
                } else if (vk == VirtualKey::Enter) {
                    g_key_enter.store(true, std::memory_order_release);
                } else if (vk == VirtualKey::Escape) {
                    g_key_escape.store(true, std::memory_order_release);
                } else if (vk == VirtualKey::F1) {
                    g_key_quick_menu.store(true, std::memory_order_release);
                } else if (vk == VirtualKey::Up) {
                    g_key_nav_edges.fetch_or(bbx::platform::Bit(Pad::kDpadUp),
                                             std::memory_order_release);
                } else if (vk == VirtualKey::Down) {
                    g_key_nav_edges.fetch_or(bbx::platform::Bit(Pad::kDpadDown),
                                             std::memory_order_release);
                } else if (vk == VirtualKey::Left) {
                    g_key_nav_edges.fetch_or(bbx::platform::Bit(Pad::kDpadLeft),
                                             std::memory_order_release);
                } else if (vk == VirtualKey::Right) {
                    g_key_nav_edges.fetch_or(bbx::platform::Bit(Pad::kDpadRight),
                                             std::memory_order_release);
                }
            });

        key_up_token_ = window.KeyUp(
            [](const auto&, const winrt::Windows::UI::Core::KeyEventArgs&) {});

        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kInfo,
            "view: SetWindow (stored CoreWindow=%p + agile_ref on tid=%u, initial_visible=%u; "
            "registered BackRequested, Activated, SizeChanged, Dpi/HdmiMode, CharacterReceived, KeyDown)",
            stored_abi, view_tid, static_cast<unsigned>(initial_visible));
    }

    void Load(const winrt::hstring&) {}

    void Run() {
        const auto ui_tid = static_cast<std::uint32_t>(::GetCurrentThreadId());
        Steps().RegisterThread(ui_tid, "ui-main");
        Steps().LogCallback("Run entered");

        const bbx::platform::StorageInitResult& storage = bbx::platform::StorageInit();
        (void)bbx::platform::LogOpen(bbx::platform::Paths().local_state);
        StartBootInstrumentation();
        bbx::platform::InstallLastChanceLogger();

        // Partition logical cores immediately using safe Series S defaults
        // (re-applied and logged after bbxbox.ini loads in LoadSettings()):
        // Core 0 = dead-man switch + lock-free watchdog (TIME_CRITICAL),
        // Core 1 = ui-main + telemetry (ABOVE_NORMAL),
        // remaining capped cores = guest + background host workers.
        ApplyCpuPartition(g_xbox_reserve_os_cores, g_xbox_guest_max_cores,
                          /*pin_caller_as_ui=*/true, /*log_result=*/false);

        // 5 s telemetry + 2-sample stall detector, 2nd-stage zero-I/O dead-man
        // switch, dedicated lock-free TIME_CRITICAL hardware freeze watchdog,
        // and 1 s pre-acquisition gate logger start immediately so nothing
        // before the loop can block silently.
        ScopedTelemetryThread telemetry;
        ScopedDeadManThread deadman_thread;
        ScopedWatchdogThread watchdog_thread;
        ScopedGpuSamplerThread gpu_sampler;
        ScopedAcquireWatch acquire_watch;

        // Point 5: always use the CoreWindow stored in SetWindow, never re-fetching
        // via CoreWindow::GetForCurrentThread().
        winrt::Windows::UI::Core::CoreWindow stored_window = window ? window : g_core_window.get();
        if (stored_window) {
            SetUiBlocker("Dispatcher::ProcessEvents(initial)");
            stored_window.Dispatcher().ProcessEvents(
                winrt::Windows::UI::Core::CoreProcessEventsOption::ProcessAllIfPresent);
        }

        SetUiBlocker("ReplayStorageOnce");
        bbx::platform::BootGuardStage(bbx::platform::boot_stage::kStorage);
        ReplayStorageOnce();
        if (!storage.ok) {
            bbx::platform::LogMessage(bbx::platform::Level::kError, "%s",
                                      bbx::platform::FormatStorageFailureLine(storage).c_str());
        }
        SetUiBlocker("ReserveGuestWindows");
        (void)bbx::platform::ReserveGuestWindows();
        (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        bbx::platform::LogMessage(bbx::platform::Level::kInfo, "bbxbox launcher starting");
        {
            SetUiBlocker("hostfs::SelfTest");
            std::string why;
            const bool fs_ok = bbx::hostfs::SelfTest(bbx::platform::Local("guestfs"), &why);
            bbx::platform::LogMirroredMessage(
                fs_ok ? bbx::platform::Level::kInfo : bbx::platform::Level::kError,
                "host fs: %s (%s)", fs_ok ? "ok" : "FAILED",
                fs_ok ? bbx::hostfs::Table().name : why.c_str());
        }

        // Point 1: immediately after "host fs: ok", log "display: acquire begin"
        // with tid, whether this is the view thread, and the CoreWindow pointer
        // stored in SetWindow; on ui-main also log CoreWindow::GetForCurrentThread()
        // and state explicitly whether it is null.
        const auto acquire_tid = static_cast<std::uint32_t>(::GetCurrentThreadId());
        const auto view_tid = g_view_thread_id.load(std::memory_order_relaxed);
        const bool is_view_thread = (view_tid != 0 && acquire_tid == view_tid);
        void* const stored_abi = stored_window ? winrt::get_abi(stored_window)
                                               : g_stored_window_abi.load(std::memory_order_relaxed);
        g_display_acquire_entered.store(true, std::memory_order_relaxed);
        bbx::platform::LogMirroredMessage(
            bbx::platform::Level::kInfo,
            "display: acquire begin (tid=%u, is_view_thread=%s [view_tid=%u], stored_core_window=%p)",
            acquire_tid, is_view_thread ? "yes" : "no", view_tid, stored_abi);
        if (acquire_tid == ui_tid) {
            void* current_abi = nullptr;
            try {
                const auto current_win =
                    winrt::Windows::UI::Core::CoreWindow::GetForCurrentThread();
                current_abi = winrt::get_abi(current_win);
            } catch (const winrt::hresult_error& err) {
                bbx::platform::LogMirroredMessage(
                    bbx::platform::Level::kWarn,
                    "display: CoreWindow::GetForCurrentThread() on ui-main threw 0x%08x",
                    static_cast<unsigned>(err.code().value));
            }
            bbx::platform::LogMirroredMessage(
                bbx::platform::Level::kInfo,
                "display: ui-main CoreWindow::GetForCurrentThread()=%p (%s)",
                current_abi, current_abi == nullptr ? "null" : "non-null");
        }

        if (stored_window) {
            SetUiBlocker("stored_window.Activate");
            stored_window.Activate();
            Steps().LogCallback("window.Activate() completed before first present");
            SetUiBlocker("Dispatcher::ProcessEvents(post-Activate)");
            stored_window.Dispatcher().ProcessEvents(
                winrt::Windows::UI::Core::CoreProcessEventsOption::ProcessAllIfPresent);
            bool now_visible = g_app_visible.load(std::memory_order_relaxed);
            try {
                now_visible = stored_window.Visible();
                g_app_visible.store(now_visible, std::memory_order_relaxed);
            } catch (...) {
            }
            bbx::platform::LogMirroredMessage(
                bbx::platform::Level::kInfo,
                "view: post-Activate window.Visible()=%u (VisibilityChanged_count=%u)",
                static_cast<unsigned>(now_visible),
                g_visibility_events.load(std::memory_order_relaxed));
        }

        RefreshLauncher();
        bbx::platform::BootGuardStage(bbx::platform::boot_stage::kLauncher);
        if (bbx::platform::InSafeMode() && g_session.model.status_banner.empty()) {
            // Say it on the TV, not only in loader.log: a player whose console will
            // not start past two black screens needs to know the build noticed.
            g_session.model.status_banner =
                "SAFE MODE: the last two launches stopped before the first frame. "
                "Shader cache warm start is off; start Bloodborne from here and "
                "report bbxbox_logs\\loader.log.";
            g_session.model.Rebuild();
        }

        // The display comes up (or does not) with no SDL in the path. A failure is
        // not fatal and never a fallback: the window stays up and the acquire
        // watch below keeps printing the reason once a second.
        bbx::platform::BootGuardStage(bbx::platform::boot_stage::kDisplay);
        const bool display_up = AcquireDisplay(stored_window);
        if (display_up) {
            // Present the initial frame immediately so step 3 fires and PLM sees an
            // active swapchain before any background self-test or USB dump scan runs.
            SetUiBlocker("first DrawFrame");
            DrawFrame();
            SetUiBlocker("none");
        } else {
            bbx::platform::LogMirroredMessage(
                bbx::platform::Level::kError,
                "display: staying up without a swapchain (%s); the gate line repeats "
                "this once a second until the window closes",
                g_session.display_fault.empty() ? "no device" : g_session.display_fault.c_str());
        }
        if (display_up) acquire_watch.Stop();

        InitGamepadInput();
        {
            char why[64] = {0};
            const int step = bbx::winpthreads::SelfTest(why, sizeof(why));
            bbx::platform::LogMirroredMessage(
                step == 0 ? bbx::platform::Level::kInfo : bbx::platform::Level::kError,
                "winpthreads: %s%s%s", step == 0 ? "PASS" : "FAILED",
                step == 0 ? "" : " at ", step == 0 ? "" : why);
        }
        (void)pthread_setname_np(pthread_self(), "ui-main");
        LoadSettings();
        RestoreDump();
        RefreshLauncher(/*probe_storage=*/true);
        StartWifiLogOnce();
        {
            bool protocol_autoboot = false;
            {
                std::lock_guard<std::mutex> lk(g_protocol_mu);
                protocol_autoboot = g_protocol_args.autoboot;
            }
            if (protocol_autoboot && g_session.layout.layout_ok() && !g_session.quit) {
                bbx::platform::LogMirroredMessage(
                    bbx::platform::Level::kInfo,
                    "protocol: auto-launching Bloodborne from \"%s\"",
                    g_session.layout.base_path.c_str());
                g_session.start_requested = true;
            }
        }
        DrawFrame();
        const bbx::platform::SelfTestResult self_test = bbx::platform::RunMemorySelfTest(false);

        bbx::platform::ButtonMask previous = 0;
        bool guest_ever_started = false;
        bool emergency_holding = false;
        std::chrono::steady_clock::time_point emergency_hold_start{};
        const bbx::platform::ButtonMask kEmergencyQuitMask =
            bbx::platform::Bit(Pad::kView) | bbx::platform::Bit(Pad::kMenu);
        const bbx::platform::ButtonMask kQuickMenuMask =
            bbx::platform::Bit(Pad::kLeftStick) | bbx::platform::Bit(Pad::kRightStick);
        constexpr std::size_t kQuickMenuCount = 25;

        std::uint64_t last_bake_ui_telemetry = 0;
        bbx::d3d12::HostPresentPacer present_pacer(
            static_cast<std::uint32_t>(std::max(1, g_session.model.fps_cap)));
        bool prev_present_paced = false;
        bool prev_running = false;
        bool prev_quick_menu = false;
        bool prev_ime = false;
        bool prev_keyboard = false;
        bool prev_controller_lost = false;
        bool prev_baking = false;
        bool prev_launching = false;
        bool prev_usb_sync = false;
        std::string prev_toast;
        bool force_redraw = true;
        // Guest-flow detector for the idle-vs-tearing present decision: flips
        // arrive from the guest's video HLE once per guest frame (bridge::
        // Flips); a silent stream (>=150 ms, hysteresis out at <75 ms) means
        // loading or idle rather than gameplay. Evaluated every iteration and
        // logged unconditionally on first use (present mode: ...).
        std::uint64_t prev_guest_flips = 0;
        std::uint64_t last_guest_flip_ms = 0;
        bool prev_idle_vs = false;
        bool present_mode_logged = false;
        while (!g_session.quit && !g_window_closed.load(std::memory_order_relaxed)) {
            g_last_ui_heartbeat_ms.store(
                static_cast<std::uint64_t>(::GetTickCount64()) | 1ull,
                std::memory_order_release);
            g_ui_loop_phase.store("ProcessEvents", std::memory_order_release);
            // No bake mutex, checkpoint, logger, or disk wait on this path.
            // The background 5s sampler persists the same fields through its
            // independent append handles; the UI also emits to the debugger
            // even if that sampler's disk write is itself stuck.
            auto& bake_trace = g_session.bake_progress.telemetry;
            if (bake_trace.active.load()) {
                bake_trace.ui_ticks.fetch_add(1);
                const auto now = bbx::d3d12::BakeNowMs();
                if (now - last_bake_ui_telemetry >= 5000u) {
                    last_bake_ui_telemetry = now;
                    char atomic_sample[900];
                    bake_trace.Format(atomic_sample, sizeof(atomic_sample));
                    char line[1024];
                    std::snprintf(line, sizeof(line), "telemetry: ui-main presents=%llu | %s\n",
                        static_cast<unsigned long long>(g_present_count.load()), atomic_sample);
                    ::OutputDebugStringA(line);
                }
            }
            if (stored_window) {
                stored_window.Dispatcher().ProcessEvents(
                    winrt::Windows::UI::Core::CoreProcessEventsOption::ProcessAllIfPresent);
            }
            if (g_window_closed.load(std::memory_order_relaxed)) break;
            if (bbx::bridge::QuitRequested()) {
                g_session.quit = true;
                break;
            }

            // Handle CoreWindow SizeChanged, DPI, or HDMI TV mode changes cleanly on ui-main.
            if (g_display_resize_pending.exchange(false, std::memory_order_acq_rel) &&
                g_session.gpu != nullptr) {
                std::uint32_t rw = g_pending_resize_w.exchange(0, std::memory_order_relaxed);
                std::uint32_t rh = g_pending_resize_h.exchange(0, std::memory_order_relaxed);
                if ((rw == 0 || rh == 0) && stored_window) {
                    try {
                        const auto bounds = stored_window.Bounds();
                        const float scale = bbx::platform::CompositionScale();
                        rw = static_cast<std::uint32_t>(std::round(bounds.Width * scale));
                        rh = static_cast<std::uint32_t>(std::round(bounds.Height * scale));
                    } catch (...) {
                    }
                }
                if (rw < 320u || rh < 240u) {
                    rw = 1920u;
                    rh = 1080u;
                }
                if (g_session.gpu->OnModeChanged(rw, rh) == bbx::d3d12::Status::kOk) {
                    force_redraw = true;
                    bbx::bridge::SetDisplayMetrics(static_cast<int>(g_session.gpu->OutputWidth()),
                                                   static_cast<int>(g_session.gpu->OutputHeight()),
                                                   g_session.gpu->RefreshHz());
                }
            }

            // Drain physical USB keyboard events collected on CoreWindow callbacks.
            std::vector<char> typed_chars;
            {
                std::lock_guard<std::mutex> lk(g_key_mu);
                while (!g_typed_chars.empty()) {
                    typed_chars.push_back(g_typed_chars.front());
                    g_typed_chars.pop_front();
                }
            }
            const bbx::platform::ButtonMask key_nav =
                g_key_nav_edges.exchange(0, std::memory_order_acq_rel);
            const bool key_back = g_key_backspace.exchange(false, std::memory_order_acq_rel);
            const bool key_enter = g_key_enter.exchange(false, std::memory_order_acq_rel);
            const bool key_esc = g_key_escape.exchange(false, std::memory_order_acq_rel);
            const bool key_quick_menu = g_key_quick_menu.exchange(false, std::memory_order_acq_rel);

            // The pad is WinRT's; ignore buttons while Xbox Guide or FolderPicker has focus.
            const bool active_win = g_window_active.load(std::memory_order_acquire);
            // #53: if a transition reset the latch, LATCH the currently-held bits
            // into `previous` so pressed = held & ~previous is 0 until the user
            // releases and re-presses. Clearing previous to 0 would make every
            // held button fire on every frame (60 Hz tab cycling).
            const bbx::platform::ButtonMask latch_reset =
                g_pad_latch_reset.exchange(0, std::memory_order_acq_rel);
            g_ui_loop_phase.store("MaskFromPad", std::memory_order_release);
            const bbx::platform::ButtonMask held = active_win ? MaskFromPad() : 0u;
            g_ui_loop_phase.store("BridgePoll", std::memory_order_release);
            if (latch_reset != 0) previous = held;
            const bbx::platform::ButtonMask pressed = active_win ? ((held & ~previous) | key_nav) : 0u;
            const bbx::platform::ButtonMask released = active_win ? (previous & ~held) : 0u;
            previous = held;
            if (g_controller_lost.load(std::memory_order_relaxed) && bbx::bridge::Running()) {
                // Re-asserted, not set once: the IME and the quick menu both write the
                // same suppression flag, and a disconnect has to win over both.
                bbx::bridge::SetGuestInputSuppressed(true);
            }
            if (!active_win) {
                emergency_holding = false;
                g_session.chords.Reset();
            }

            if (bbx::bridge::Running()) {
                // Keep the 3-second View+Menu emergency exit chord active at all times.
                if ((held & kEmergencyQuitMask) == kEmergencyQuitMask) {
                    const auto now = std::chrono::steady_clock::now();
                    if (!emergency_holding) {
                        emergency_holding = true;
                        emergency_hold_start = now;
                    } else if (now - emergency_hold_start >= std::chrono::seconds(3)) {
                        bbx::platform::LogMirroredMessage(
                            bbx::platform::Level::kInfo,
                            "launcher: View+Menu held for 3 s; exiting running guest");
                        g_session.quit = true;
                    }
                } else {
                    emergency_holding = false;
                }

                // Poll guest IME text-entry requests (Hunter Name, Chalice Glyph, Password).
                const bbx::bridge::TextEntryPrompt prompt = bbx::bridge::PollTextEntryPrompt();
                if (prompt.active && !g_session.ime_open) {
                    g_session.ime_open = true;
                    g_session.ime_label = prompt.label;
                    g_session.ime_hidden = prompt.hidden;
                    g_session.ime_max_chars = prompt.max_chars == 0 ? 16u : prompt.max_chars;
                    g_session.ime_keyboard.Reset(prompt.initial);
                    g_session.quick_menu_open = false;
                    g_session.debug_overlay_open = false;
                    bbx::bridge::SetGuestInputSuppressed(true);
                } else if (!prompt.active && g_session.ime_open) {
                    g_session.ime_open = false;
                    bbx::bridge::SetGuestInputSuppressed(g_session.quick_menu_open);
                }

                if (g_session.ime_open) {
                    for (char ch : typed_chars) {
                        if (g_session.ime_keyboard.Text().size() < g_session.ime_max_chars) {
                            g_session.ime_keyboard.Append(ch);
                        }
                    }
                    if (pressed & bbx::platform::Bit(Pad::kDpadUp)) g_session.ime_keyboard.Move(0, -1);
                    if (pressed & bbx::platform::Bit(Pad::kDpadDown)) g_session.ime_keyboard.Move(0, 1);
                    if (pressed & bbx::platform::Bit(Pad::kDpadLeft)) g_session.ime_keyboard.Move(-1, 0);
                    if (pressed & bbx::platform::Bit(Pad::kDpadRight)) g_session.ime_keyboard.Move(1, 0);
                    if ((pressed & bbx::platform::Bit(Pad::kEast)) || key_back) {
                        g_session.ime_keyboard.Backspace();
                    }
                    if ((pressed & bbx::platform::Bit(Pad::kMenu)) || key_enter) {
                        std::string result = g_session.ime_keyboard.Text();
                        if (result.size() > g_session.ime_max_chars) {
                            result.resize(g_session.ime_max_chars);
                        }
                        bbx::bridge::CompleteTextEntry(result, true);
                        g_session.ime_open = false;
                        bbx::bridge::SetGuestInputSuppressed(false);
                    } else if ((pressed & bbx::platform::Bit(Pad::kView)) || key_esc) {
                        bbx::bridge::CompleteTextEntry({}, false);
                        g_session.ime_open = false;
                        bbx::bridge::SetGuestInputSuppressed(false);
                    } else if (pressed & bbx::platform::Bit(Pad::kSouth)) {
                        if (!g_session.ime_keyboard.Accept()) {
                            std::string result = g_session.ime_keyboard.Text();
                            if (result.size() > g_session.ime_max_chars) {
                                result.resize(g_session.ime_max_chars);
                            }
                            bbx::bridge::CompleteTextEntry(result, true);
                            g_session.ime_open = false;
                            bbx::bridge::SetGuestInputSuppressed(false);
                        }
                    }
                } else if (g_session.debug_overlay_open) {
                    const bool close_debug =
                        ((held & kQuickMenuMask) == kQuickMenuMask && (pressed & kQuickMenuMask) != 0) ||
                        key_quick_menu || key_esc ||
                        (pressed & bbx::platform::Bit(Pad::kEast)) != 0 ||
                        (pressed & bbx::platform::Bit(Pad::kMenu)) != 0;
                    if (close_debug) {
                        g_session.debug_overlay_open = false;
                        bbx::bridge::SetGuestInputSuppressed(false);
                    } else if ((pressed & bbx::platform::Bit(Pad::kDpadUp)) != 0) {
                        OnAction(PadAction::kNavigateUp);
                    } else if ((pressed & bbx::platform::Bit(Pad::kDpadDown)) != 0) {
                        OnAction(PadAction::kNavigateDown);
                    } else if ((pressed & bbx::platform::Bit(Pad::kDpadLeft)) != 0) {
                        OnAction(PadAction::kNavigateLeft);
                    } else if ((pressed & bbx::platform::Bit(Pad::kDpadRight)) != 0) {
                        OnAction(PadAction::kNavigateRight);
                    } else if ((pressed & bbx::platform::Bit(Pad::kSouth)) != 0 || key_enter) {
                        OnAction(PadAction::kConfirm);
                    }
                } else {
                    // Toggle the in-game LS + RS Quick Menu (or F1 on USB keyboard).
                    if (((held & kQuickMenuMask) == kQuickMenuMask && (pressed & kQuickMenuMask) != 0) ||
                        key_quick_menu) {
                        g_session.quick_menu_open = !g_session.quick_menu_open;
                        bbx::bridge::SetGuestInputSuppressed(g_session.quick_menu_open);
                    } else if (g_session.quick_menu_open) {
                        const bool confirm =
                            (pressed & bbx::platform::Bit(Pad::kSouth)) != 0 || key_enter;
                        const bool step_left = (pressed & bbx::platform::Bit(Pad::kDpadLeft)) != 0;
                        const bool step_right = (pressed & bbx::platform::Bit(Pad::kDpadRight)) != 0;
                        if (pressed & bbx::platform::Bit(Pad::kDpadUp)) {
                            g_session.quick_menu_selected =
                                (g_session.quick_menu_selected + kQuickMenuCount - 1) % kQuickMenuCount;
                        } else if (pressed & bbx::platform::Bit(Pad::kDpadDown)) {
                            g_session.quick_menu_selected =
                                (g_session.quick_menu_selected + 1) % kQuickMenuCount;
                        } else if ((pressed & bbx::platform::Bit(Pad::kEast)) || key_esc) {
                            g_session.quick_menu_open = false;
                            bbx::bridge::SetGuestInputSuppressed(false);
                        } else if (confirm || step_left || step_right) {
                            bool settings_changed = false;
                            switch (g_session.quick_menu_selected) {
                            case 0:
                                if (confirm) {
                                    g_session.quick_menu_open = false;
                                    bbx::bridge::SetGuestInputSuppressed(false);
                                }
                                break;
                            case 1:
                                g_session.model.fps_cap = (g_session.model.fps_cap >= 60) ? 30 : 60;
                                settings_changed = true;
                                break;
                            case 2:
                                if (confirm) {
                                    g_session.model.render_res_mode =
                                        (g_session.model.render_res_mode + 1) % 4;
                                } else if (step_left) {
                                    g_session.model.render_res_mode =
                                        std::max(0, g_session.model.render_res_mode - 1);
                                } else if (step_right) {
                                    g_session.model.render_res_mode =
                                        std::min(3, g_session.model.render_res_mode + 1);
                                }
                                settings_changed = true;
                                break;
                            case 3:
                                g_session.model.vsync = !bbx::bridge::VsyncEnabled();
                                settings_changed = true;
                                break;
                            case 4:
                                g_session.model.sharp_upscale = !g_session.model.sharp_upscale;
                                SaveLayoutSettings();
                                break;
                            case 5:
                                g_session.model.performance_mode = !g_session.model.performance_mode;
                                settings_changed = true;
                                break;
                            case 6:
                                if (confirm) {
                                    g_session.model.shadow_resolution =
                                        (g_session.model.shadow_resolution + 1) % 4;
                                } else if (step_left) {
                                    g_session.model.shadow_resolution =
                                        std::max(0, g_session.model.shadow_resolution - 1);
                                } else if (step_right) {
                                    g_session.model.shadow_resolution =
                                        std::min(3, g_session.model.shadow_resolution + 1);
                                }
                                settings_changed = true;
                                break;
                            case 7:
                                g_session.model.dynamic_shadows = !g_session.model.dynamic_shadows;
                                settings_changed = true;
                                break;
                            case 8:
                                g_session.model.ssao = !g_session.model.ssao;
                                settings_changed = true;
                                break;
                            case 9:
                                g_session.model.anti_alias = !g_session.model.anti_alias;
                                settings_changed = true;
                                break;
                            case 10:
                                if (confirm) {
                                    g_session.model.lod_bias =
                                        (g_session.model.lod_bias >= 2) ? -2
                                                                        : (g_session.model.lod_bias + 1);
                                } else if (step_left) {
                                    g_session.model.lod_bias =
                                        std::max(-2, g_session.model.lod_bias - 1);
                                } else if (step_right) {
                                    g_session.model.lod_bias =
                                        std::min(2, g_session.model.lod_bias + 1);
                                }
                                settings_changed = true;
                                break;
                            case 11:
                                g_session.model.chromatic_aberration =
                                    !g_session.model.chromatic_aberration;
                                settings_changed = true;
                                break;
                            case 12:
                                g_session.model.motion_blur = !g_session.model.motion_blur;
                                settings_changed = true;
                                break;
                            case 13:
                                g_session.model.depth_of_field = !g_session.model.depth_of_field;
                                settings_changed = true;
                                break;
                            case 14:
                                g_session.model.vignette = !g_session.model.vignette;
                                settings_changed = true;
                                break;
                            case 15:
                                if (confirm) {
                                    g_session.model.fov_percent =
                                        (g_session.model.fov_percent >= 125)
                                            ? 100
                                            : (g_session.model.fov_percent + 5);
                                } else if (step_left) {
                                    g_session.model.fov_percent =
                                        std::max(100, g_session.model.fov_percent - 5);
                                } else if (step_right) {
                                    g_session.model.fov_percent =
                                        std::min(125, g_session.model.fov_percent + 5);
                                }
                                settings_changed = true;
                                break;
                            case 16:
                                if (confirm) {
                                    g_session.model.camera_distance_percent =
                                        (g_session.model.camera_distance_percent >= 130)
                                            ? 90
                                            : (g_session.model.camera_distance_percent + 10);
                                } else if (step_left) {
                                    g_session.model.camera_distance_percent =
                                        std::max(90, g_session.model.camera_distance_percent - 10);
                                } else if (step_right) {
                                    g_session.model.camera_distance_percent =
                                        std::min(130, g_session.model.camera_distance_percent + 10);
                                }
                                settings_changed = true;
                                break;
                            case 17:
                                if (confirm) {
                                    g_session.model.stick_deadzone_percent =
                                        (g_session.model.stick_deadzone_percent >= 20)
                                            ? 0
                                            : (g_session.model.stick_deadzone_percent + 5);
                                } else if (step_left) {
                                    g_session.model.stick_deadzone_percent =
                                        std::max(0, g_session.model.stick_deadzone_percent - 5);
                                } else if (step_right) {
                                    g_session.model.stick_deadzone_percent =
                                        std::min(20, g_session.model.stick_deadzone_percent + 5);
                                }
                                settings_changed = true;
                                break;
                            case 18:
                                if (confirm) {
                                    g_session.model.camera_sensitivity_percent =
                                        (g_session.model.camera_sensitivity_percent >= 150)
                                            ? 50
                                            : (g_session.model.camera_sensitivity_percent + 25);
                                } else if (step_left) {
                                    g_session.model.camera_sensitivity_percent = std::max(
                                        50, g_session.model.camera_sensitivity_percent - 25);
                                } else if (step_right) {
                                    g_session.model.camera_sensitivity_percent = std::min(
                                        150, g_session.model.camera_sensitivity_percent + 25);
                                }
                                settings_changed = true;
                                break;
                            case 19:
                                g_session.model.invert_camera_x = !g_session.model.invert_camera_x;
                                settings_changed = true;
                                break;
                            case 20:
                                g_session.model.invert_camera_y = !g_session.model.invert_camera_y;
                                settings_changed = true;
                                break;
                            case 21:
                                if (confirm) {
                                    g_session.model.master_volume_percent =
                                        (g_session.model.master_volume_percent >= 100)
                                            ? 0
                                            : std::min(100, g_session.model.master_volume_percent + 10);
                                } else if (step_left) {
                                    g_session.model.master_volume_percent = std::max(
                                        0, g_session.model.master_volume_percent - 10);
                                } else if (step_right) {
                                    g_session.model.master_volume_percent = std::min(
                                        100, g_session.model.master_volume_percent + 10);
                                }
                                settings_changed = true;
                                break;
                            case 22:
                                g_session.model.perf_hud = !g_session.model.perf_hud;
                                SaveLayoutSettings();
                                break;
                            case 23:
                                if (confirm) {
                                    g_session.quick_menu_open = false;
                                    g_session.debug_overlay_open = true;
                                    g_session.launcher_tab =
                                        static_cast<int>(bbx::platform::LauncherTab::kDebug);
                                    (void)g_session.model.SelectTab(bbx::platform::LauncherTab::kDebug);
                                    bbx::bridge::SetGuestInputSuppressed(true);
                                }
                                break;
                            case 24:
                                if (confirm) {
                                    g_session.quick_menu_open = false;
                                    bbx::bridge::SetGuestInputSuppressed(false);
                                    g_session.quit = true;
                                }
                                break;
                            default: break;
                            }
                            if (settings_changed) {
                                SyncBridgeSettings();
                                SaveLayoutSettings();
                            }
                        }
                    }
                }
            } else if (g_session.baking) {
                emergency_holding = false;
                if ((pressed & bbx::platform::Bit(Pad::kEast)) != 0 &&
                    !g_session.bake_progress.CancelRequested()) {
                    // Cancellation must not wait for the logger's disk/USB I/O.
                    // The independent 5s telemetry persists cancel=1 as well.
                    g_session.bake_progress.RequestCancel();
                    ::OutputDebugStringA("launcher: B pressed during shader bake; pause requested\n");
                }
                if (g_session.bake_finished.load(std::memory_order_acquire)) {
                    if (g_session.bake_thread.joinable()) g_session.bake_thread.join();
                    g_session.baking = false;
                    g_session.bake_finished.store(false, std::memory_order_relaxed);
                    g_session.model.status_banner = g_session.bake_result.summary;
                    bbx::platform::LogMirroredMessage(
                        g_session.bake_result.ok ? bbx::platform::Level::kInfo
                                                 : bbx::platform::Level::kWarn,
                        "launcher: shader bake finished (%s): %s",
                        g_session.bake_result.ok ? "ok" : "incomplete",
                        g_session.bake_result.summary.c_str());
                    RefreshLauncher(/*probe_storage=*/true);
                    if (g_session.start_after_bake && !g_session.bake_result.cancelled) {
                        g_session.start_after_bake = false;
                        if (!g_session.bake_result.ok) {
                            bbx::platform::LogMirroredMessage(
                                bbx::platform::Level::kWarn,
                                "launcher: shader bake incomplete (%s); attempting to launch Bloodborne anyway",
                                g_session.bake_result.summary.c_str());
                        }
                        SyncBridgeSettings();
                        LaunchGuestAsync(g_session.pending_guest_req, g_session.bake_result.ok);
                    } else {
                        g_session.start_after_bake = false;
                    }
                }
            } else if (g_session.launching) {
                emergency_holding = false;
                PollGuestLaunch(guest_ever_started);
            } else {
                emergency_holding = false;
                if (g_session.debug_overlay_open || g_session.quick_menu_open) {
                    g_session.debug_overlay_open = false;
                    g_session.quick_menu_open = false;
                    bbx::bridge::SetGuestInputSuppressed(false);
                }
                if (guest_ever_started && bbx::bridge::GuestExitedEarly() &&
                    g_session.model.status_banner.empty()) {
                    g_session.model.status_banner =
                        "Bloodborne exited during startup. Check bbxbox_logs\\loader.log and crash.log.";
                    RefreshLauncher();
                }
                if (g_session.keyboard_open) {
                    for (char ch : typed_chars) {
                        g_session.keyboard.Append(ch);
                    }
                    if (key_back) g_session.keyboard.Backspace();
                    if (key_enter) {
                        std::string name = g_session.keyboard.Text();
                        if (name.size() > 16u) name.resize(16u);
                        g_session.model.hunter_name = name;
                        bbx::platform::LogF("hunter name: \"%s\"", name.c_str());
                        if (!bbx::platform::WriteText(bbx::platform::Local("hunter-name.txt"), name)) {
                            bbx::platform::LogMessage(bbx::platform::Level::kWarn,
                                                      "could not write hunter-name.txt");
                        }
                        g_session.keyboard_open = false;
                        RefreshLauncher();
                    } else if (key_esc) {
                        g_session.keyboard_open = false;
                        RefreshLauncher();
                    }
                } else {
                    if (pressed & bbx::platform::Bit(Pad::kLeftBumper)) {
                        SwitchTab(-1);
                    } else if (pressed & bbx::platform::Bit(Pad::kRightBumper)) {
                        SwitchTab(1);
                    }
                }
                bbx::platform::PadEdges edges;
                edges.held = held;
                edges.pressed = pressed;
                if (!g_session.keyboard_open) {
                    if (key_enter) edges.pressed |= bbx::platform::Bit(Pad::kSouth);
                    if (key_esc) edges.pressed |= bbx::platform::Bit(Pad::kEast);
                }
                edges.released = released;
                const PadAction action = g_session.chords.Update(edges);
                if (action != PadAction::kNone) OnAction(action);
                PollDumpPick();
                PollUsbSync();
            }

            const bool running_now = bbx::bridge::Running();
            const std::uint32_t target_cap =
                running_now ? static_cast<std::uint32_t>(std::max(1, bbx::bridge::TargetFps()))
                            : bbx::d3d12::HostPresentPacer::kDefaultFpsCap;
            present_pacer.SetFpsCap(target_cap);
            // Drives content_dirty and the WaitForGuestFrame gate below (the
            // present-mode decision itself uses the flip-gap hysteresis only).
            const bool has_pending_guest =
                running_now && g_session.gpu != nullptr && g_session.gpu->HasPendingGuestFrame();

            const std::uint64_t guest_flips = bbx::bridge::Flips();
            const std::uint64_t loop_tick_ms =
                static_cast<std::uint64_t>(::GetTickCount64());
            if (guest_flips != prev_guest_flips) {
                prev_guest_flips = guest_flips;
                last_guest_flip_ms = loop_tick_ms;
            }
            // Present pacing mode, evaluated EVERY loop iteration and logged
            // unconditionally on first use, then on every change (the 71.563 s
            // run's loader.log had no `present mode:` line at all - a state
            // logged only on a flip-change can stay silent forever). Idle
            // enters when the guest flip stream is silent >=150 ms (menu and
            // loading gaps run 100-500 ms) and exits below 75 ms (30 fps
            // gameplay flips every ~33 ms), so the mode cannot flap once per
            // flip inside the hysteresis band.
            bool idle_now = prev_idle_vs;
            if (running_now) {
                const std::uint64_t flip_gap_ms =
                    last_guest_flip_ms != 0 && loop_tick_ms >= last_guest_flip_ms
                        ? loop_tick_ms - last_guest_flip_ms
                        : ~0ull;
                if (flip_gap_ms >= 150u) {
                    idle_now = true;
                } else if (flip_gap_ms < 75u) {
                    idle_now = false;
                }
            } else {
                idle_now = false;  // DrawFrame forces SyncInterval=1 via !Running
            }
            g_present_idle_vsync.store(idle_now, std::memory_order_relaxed);
            if (!present_mode_logged || idle_now != prev_idle_vs) {
                present_mode_logged = true;
                prev_idle_vs = idle_now;
                const char* mode =
                    !running_now
                        ? "boot/launcher - SyncInterval=1, tearing off (guest not running)"
                        : (idle_now ? "idle/loading - SyncInterval=1, tearing off (compositor-paced)"
                                    : "guest frames flowing - configured vsync/VRR restored");
                bbx::platform::LogMirroredMessage(bbx::platform::Level::kInfo,
                                                  "present mode: %s", mode);
            }
            const bool ctrl_lost_now = g_controller_lost.load(std::memory_order_relaxed);
            const std::string toast_now =
                running_now ? bbx::bridge::ActiveToastMessage() : std::string{};
            const bool state_changed =
                (running_now != prev_running) ||
                (g_session.quick_menu_open != prev_quick_menu) ||
                (g_session.ime_open != prev_ime) ||
                (g_session.keyboard_open != prev_keyboard) ||
                (ctrl_lost_now != prev_controller_lost) ||
                (g_session.baking != prev_baking) ||
                (g_session.launching != prev_launching) ||
                (g_session.usb_sync_running != prev_usb_sync) ||
                (toast_now != prev_toast);
            const bool ui_input =
                (pressed != 0u) || (released != 0u) || !typed_chars.empty() ||
                key_back || key_enter || key_esc || key_quick_menu;
            if (ui_input || state_changed) {
                force_redraw = true;
            }
            const bool active_animation =
                g_session.baking || g_session.launching || g_session.usb_sync_running ||
                emergency_holding;
            const bool content_dirty =
                force_redraw || has_pending_guest || active_animation;

            // Strictly enforce fps_cap (30 FPS = 33.3 ms default, 60 FPS = 16.7 ms)
            // and skip redundant host presents when no new guest frame arrived and
            // no UI animation/input is active (retaining a 4 Hz heartbeat so
            // StallWatchdog and the Xbox compositor stay healthy).
            const std::uint64_t loop_now_ns = SteadyNowNs();
            const bbx::d3d12::HostPresentDecision pace =
                present_pacer.Evaluate(loop_now_ns, content_dirty, prev_present_paced);
            if (pace.should_present) {
                DrawFrame();
                const bool was_paced =
                    g_session.gpu != nullptr && g_session.gpu->LastFramePaced();
                present_pacer.RecordPresent(SteadyNowNs(), was_paced);
                prev_present_paced = was_paced;
                if (!was_paced) {
                    force_redraw = false;
                    prev_running = running_now;
                    prev_quick_menu = g_session.quick_menu_open;
                    prev_ime = g_session.ime_open;
                    prev_keyboard = g_session.keyboard_open;
                    prev_controller_lost = ctrl_lost_now;
                    prev_baking = g_session.baking;
                    prev_launching = g_session.launching;
                    prev_usb_sync = g_session.usb_sync_running;
                    prev_toast = toast_now;
                }
            } else {
                present_pacer.RecordSkip();
            }

            if (g_session.start_requested && !g_session.baking && !g_session.usb_sync_running &&
                !g_session.launching) {
                bbx::platform::LogF("launcher: start requested (version %s)",
                                    g_session.layout.EffectiveVersion().c_str());
                g_session.start_requested = false;
                const bool force_unverified = g_session.start_force_unverified;
                g_session.start_force_unverified = false;
                // The guest boots on its own thread and the launcher keeps
                // drawing: `_start` runs until the game exits, and the window
                // that presents it is this one (platform/bbhost_bridge.cpp).
                bbx::bridge::GuestRequest req;
                req.app0 = g_session.layout.base_path;
                req.update = g_session.layout.CanRunPatched() ? g_session.layout.patch_path : "";
                req.explicit_update = true;
                req.data = bbx::platform::Local("data");
                req.tmp = bbx::platform::Local("tmp");
                (void)bbx::hostfs::MkDir(req.data, true);
                (void)bbx::hostfs::MkDir(req.tmp, true);
                const std::string& eboot_dir =
                    g_session.layout.CanRunPatched() ? g_session.layout.patch_path : g_session.layout.base_path;
                req.eboot = eboot_dir + "\\eboot.bin";
                if (g_session.model.mods_enabled && g_session.model.mods_present) {
                    req.mods = g_session.layout.base_path + "\\mods";
                }
                req.hunter_name = g_session.model.hunter_name;
                req.modded_eboot_ok = g_session.model.modded_eboot_ok || force_unverified;
                SyncBridgeSettings();

                std::string found_cache_dir;
                std::string found_cache_report;
                if (bbx::platform::HasValidConsoleCache(CacheSearchDirs(), &found_cache_dir,
                                                        &found_cache_report)) {
                    bbx::platform::LogF(
                        "launcher: valid DXIL 6.4 cache found in %s (%s); skipping DXC load",
                        found_cache_dir.c_str(), found_cache_report.c_str());
                    LaunchGuestAsync(std::move(req), /*clear_banner_on_ok=*/true);
                } else {
                    g_session.pending_guest_req = req;
                    StartShaderBake(/*start_after=*/true, /*force_rebuild=*/false);
                }
            }
            if (!pace.should_present) {
                const std::uint32_t wait_ms = pace.sleep_ms > 0u ? pace.sleep_ms : 1u;
                // Only WaitForGuestFrame when awaiting a *new* guest flip; if a
                // guest frame is already pending (ahead of fps_cap) or we are in
                // WAS_STILL_DRAWING backoff, sleep directly so we never busy-spin.
                if (running_now && !has_pending_guest && !prev_present_paced &&
                    !g_session.quick_menu_open && !g_session.ime_open &&
                    g_session.gpu != nullptr) {
                    g_ui_loop_phase.store("WaitForGuestFrame", std::memory_order_release);
                    (void)g_session.gpu->WaitForGuestFrame(wait_ms);
                } else {
                    g_ui_loop_phase.store("PaceSleep", std::memory_order_release);
                    ::Sleep(wait_ms);
                }
            } else {
                // Immediately yield/sleep after a present (or paced backoff) when
                // ahead of the next fps_cap deadline to leave CPU headroom for the
                // Xbox OS shell, compositor, audio, and guest threads.
                const std::uint64_t post_ns = SteadyNowNs();
                const bbx::d3d12::HostPresentDecision next_pace =
                    present_pacer.Evaluate(post_ns, /*content_dirty=*/false, prev_present_paced);
                if (!next_pace.should_present && next_pace.sleep_ms > 0u) {
                    if (running_now && !prev_present_paced &&
                        !g_session.quick_menu_open && !g_session.ime_open &&
                        g_session.gpu != nullptr) {
                        const std::uint32_t half_period_ms = static_cast<std::uint32_t>(
                            std::max<std::uint64_t>(
                                1ull, present_pacer.frame_period_ns() / 2'000'000ull));
                        g_ui_loop_phase.store("WaitForGuestFrame", std::memory_order_release);
                        (void)g_session.gpu->WaitForGuestFrame(
                            std::min<std::uint32_t>(next_pace.sleep_ms, half_period_ms));
                    } else {
                        g_ui_loop_phase.store("PaceSleep", std::memory_order_release);
                        ::Sleep(next_pace.sleep_ms);
                    }
                } else {
                    g_ui_loop_phase.store("PaceSleep", std::memory_order_release);
                    ::SwitchToThread();
                }
            }
        }
        bbx::bridge::StopPadRumble();
        if (g_session.launch_thread.joinable()) {
            g_session.launch_thread.join();
        }
        if (g_session.bake_thread.joinable()) {
            g_session.bake_progress.RequestCancel();
            g_session.bake_thread.join();
        }
        if (g_session.usb_sync_thread.joinable()) {
            g_session.usb_sync_thread.join();
        }
        bbx::platform::LogF("launcher: exit; self-test %s", self_test.Passed() ? "PASS" : "FAIL");
        if (guest_ever_started || bbx::bridge::Running()) {
            if (g_session.model.auto_backup_saves && !g_session.layout.base_path.empty()) {
                std::string detail;
                const bool synced = bbx::platform::BackupSavesAndLogsToUsb(
                    bbx::platform::Paths().local_state, bbx::platform::Local("data"),
                    g_session.layout.base_path, &detail);
                bbx::platform::LogMirroredMessage(
                    synced ? bbx::platform::Level::kInfo : bbx::platform::Level::kWarn,
                    "usb: exit auto-backup %s (%s)", synced ? "ok" : "skipped", detail.c_str());
            }
            LaunchReturnFrontendUri();
            // Normal UWP exit runs static destructors and DLL teardown while
            // detached guest threads are still running, hanging the console on
            // the last frame for minutes. Flush logs and terminate cleanly.
            Steps().Shutdown("guest exit");
            bbx::platform::LogFlush();
            bbx::platform::LogClose();
            ::TerminateProcess(::GetCurrentProcess(), 0);
        }
        LaunchReturnFrontendUri();
        acquire_watch.Stop();
        gpu_sampler.Stop();
        watchdog_thread.Stop();
        deadman_thread.Stop();
        telemetry.Stop();
        ShutdownDisplay();
        Steps().UnregisterThread(ui_tid);
        bbx::platform::LogFlush();
    }

    void Uninitialize() {
        // The socket closes before the log does: the worker thread may be reading
        // loader.log when the close would truncate its view of it.
        g_wifi_log.Stop();
        Steps().LogUninitialize();
        bbx::platform::Guard().Clear();
    }
};

}  // namespace

namespace bbxbox {

// The activation object: the view-provider factory. This is what the manifest's
// EntryPoint="bbxbox.App" names.
struct App : winrt::implements<App, winrt::Windows::ApplicationModel::Core::IFrameworkViewSource> {
    ~App() noexcept {
        try {
            Steps().Shutdown("App destructor");
            bbx::platform::LogFlush();
        } catch (...) {
        }
    }

    winrt::Windows::ApplicationModel::Core::IFrameworkView CreateView() {
        (void)bbx::platform::StorageInit();
        (void)bbx::platform::LogOpen(bbx::platform::Paths().local_state);
        StartBootInstrumentation();
        Steps().LauncherViewCreated();
        return winrt::make<LauncherView>();
    }
};

// The factory the platform activates through the EntryPoint name. A packaged UWP
// process is started by activating its entry point, which for a C++ executable
// means the runtime calls DllGetActivationFactory (exported by bbxbox.def);
// wWinMain below is the other half, for the paths that run the image directly.
struct AppFactory : winrt::implements<AppFactory, winrt::Windows::Foundation::IActivationFactory> {
    winrt::hstring GetRuntimeClassName() const { return L"bbxbox.App"; }
    winrt::Windows::Foundation::IInspectable ActivateInstance() const {
        return winrt::make<App>();
    }
};

}  // namespace bbxbox

// Exported as DllGetActivationFactory by bbxbox.def: the packaged launch path
// asks for "bbxbox.App" and gets the IFrameworkViewSource above. The symbol is
// port-owned rather than C++/WinRT's WINRT_GetActivationFactory, whose declared
// signature in winrt/base.h differs (it takes an opaque class id).
extern "C" HRESULT WINAPI BbxGetActivationFactory(HSTRING class_id, void** factory) noexcept {
    try {
        *factory = nullptr;
        const wchar_t* const name = ::WindowsGetStringRawBuffer(class_id, nullptr);
        if (name != nullptr && std::wcscmp(name, L"bbxbox.App") == 0) {
            *factory = winrt::detach_abi(winrt::make<bbxbox::AppFactory>());
            return S_OK;
        }
        return winrt::hresult_class_not_available().to_abi();
    } catch (...) {
        return winrt::to_hresult();
    }
}

// Exported as DllCanUnloadNow by bbxbox.def: a packaged app's image is never
// unloaded, so the answer is always S_FALSE.
extern "C" HRESULT WINAPI BbxCanUnloadNow() noexcept { return S_FALSE; }

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    // The order here is the whole point of the function, and it is the order the
    // console taught: the app that was installed on a Series X left LocalState
    // empty because the *loader* failed (0xC0000135, VCRUNTIME140_APP.dll), and
    // nothing this file can do sees that. What it can do is guarantee that every
    // failure from the first instruction that *does* run onwards leaves a
    // `loader.log` behind, so the next launch is a file on the player's stick
    // instead of a black screen.
    //
    // The apartment comes first out of necessity, not preference: StorageInit
    // asks ApplicationData for LocalState, and a WinRT call without an apartment
    // fails with CO_E_NOTINITIALIZED. StorageInit records each probe into its
    // static list (with a kernel32-only fallback when LocalState is missing),
    // LogOpen opens loader.log on that path, and ReplayStorageResults writes the
    // recorded lines into it before anything else runs.
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (const winrt::hresult_error&) {
        // An apartment already on this thread is not a launch failure.
    }
    const bbx::platform::StorageInitResult& storage_early = bbx::platform::StorageInit();
    const bool log_early = bbx::platform::LogOpen(bbx::platform::Paths().local_state);
    if (log_early) {
        if (storage_early.ok) {
            bbx::platform::LogMessage(bbx::platform::Level::kInfo,
                                      "wWinMain: localstate %s, storage ok",
                                      bbx::platform::Paths().local_state.c_str());
        } else {
            bbx::platform::LogMessage(
                bbx::platform::Level::kError,
                "wWinMain: localstate %s, %s (log open on a derived path)",
                bbx::platform::Paths().local_state.c_str(),
                bbx::platform::FormatStorageFailureLine(storage_early).c_str());
        }
    }
    StartBootInstrumentation();
    bbx::platform::InstallLastChanceLogger();
    // The crash-loop guard, before anything else that can stop the process. The
    // marker it writes is the only thing that survives a launch that never gets a
    // frame out (see boot_guard.h); the decision it returns is what makes the
    // second such launch behave differently from the first.
    {
        const bbx::platform::BootGuardDecision guard =
            bbx::platform::BootGuardStart(bbx::platform::Paths().local_state);
        if (guard.safe_mode) {
            bbx::platform::LogMirroredMessage(
                bbx::platform::Level::kWarn,
                "boot guard: SAFE MODE - %d consecutive launches stopped before a healthy "
                "frame (last stage: %s); shader cache warm start and prewarm are off",
                guard.previous_crashes,
                guard.last_stage.empty() ? "unknown" : guard.last_stage.c_str());
        } else if (guard.previous_crashes > 0) {
            bbx::platform::LogMirroredMessage(
                bbx::platform::Level::kWarn,
                "boot guard: the previous launch stopped at stage '%s'; one more and the "
                "next launch runs in safe mode",
                guard.last_stage.empty() ? "unknown" : guard.last_stage.c_str());
        } else {
            bbx::platform::LogMessage(bbx::platform::Level::kInfo,
                                      "boot guard: armed (%s)",
                                      bbx::platform::Guard().Path().c_str());
        }
    }
    try {
        winrt::Windows::ApplicationModel::Core::CoreApplication::Run(winrt::make<bbxbox::App>());
    } catch (const winrt::hresult_error& error) {
        // Before this existed, a launch that failed to activate was a window
        // that closed: the reason went to the debugger output and nowhere else.
        ReplayStorageOnce();
        bbx::platform::LogMessage(bbx::platform::Level::kError, "wWinMain: activation failed (0x%08x)",
                                  static_cast<unsigned>(error.code().value));
        Steps().Shutdown("return from wWinMain");
        bbx::platform::LogFlush();
        return 1;
    }
    Steps().Shutdown("return from wWinMain");
    bbx::platform::LogFlush();
    return 0;
}
