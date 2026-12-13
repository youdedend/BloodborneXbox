// SPDX-License-Identifier: GPL-3.0-or-later
// Logging that survives a crash: everything is unbuffered, timestamped, and
// also reachable from the last-chance logger.
//
// Two pairs of files in LocalState, rotated at startup: `loader.log` /
// `loader.prev.log` (the full run) and `errors.log` / `errors.prev.log` (errors,
// faults, boot steps, the 100 ms heartbeat, and shutdown paths). A crash report
// that says "bbxbox.exe+0x2A1F30, last line: compile shader 0x9A3C..." is
// actionable; one that says "the app closed" is not.
#pragma once

#include <cstdarg>
#include <cstdint>
#include <string>
#include <vector>

namespace bbx::platform {

enum class Level : std::uint8_t { kDebug = 0, kInfo, kWarn, kError };

// Opens the logs. `local_state` is the absolute LocalState path (UTF-8).
bool LogOpen(const std::string& local_state);
void LogClose();
void LogSetLevel(Level level);

// Publishes the Xbox CPU partition `guest_core_mask` (disjoint from OS/UI cores
// 0-1) so background log/prewarm/storage workers pin off UI/watchdog cores.
void LogSetGuestCoreMask(std::uint64_t mask);
[[nodiscard]] std::uint64_t LogGuestCoreMask();

// Gate A boot milestones (step 0..6) run synchronously (`async == false`). Once
// the guest starts (`LogSetAsyncMode(true)`), `kDebug`/`kInfo`/`kWarn` enqueue
// into a 256 KiB ring buffer drained by a dedicated `guest_core_mask` writer
// thread (`THREAD_PRIORITY_BELOW_NORMAL`, <=300 ms flush cadence), while
// `kError`, `LogEmergencyWriteLocal`, and `LastChance` flush synchronously.
void LogSetAsyncMode(bool enabled);
[[nodiscard]] bool LogAsyncMode();

void LogMessage(Level level, const char* format, ...);
void LogVF(Level level, const char* format, std::va_list args);

// Synchronous milestone logger for low-frequency frame/draw/PSO/boot transitions:
// drains any queued async ring bytes first, then writes and flushes immediately
// to `loader.log` (and opportunistically to USB `loader.log` under try_to_lock)
// so a subsequent OS/TDR kill can never hide the last frame/draw/PSO transition.
void LogMilestone(Level level, const char* format, ...);

// Drains the async ring to the local handles and FlushFileBuffers them (plus
// the mirrors under try-lock) WITHOUT writing anything of its own. One-shot
// transition markers in bbhost (`host_log(...); host_log_flush();`) use it so
// the line is on disk before the next call can wedge - the 71.563 s freeze
// lost everything enqueued behind the wedge.
void LogFlushNow();

// Writes one line at `level` to both `loader.log` and `errors.log` (plus their
// USB mirrors when active) and flushes immediately.
void LogMirroredMessage(Level level, const char* format, ...);

// Writes a pre-formatted multi-line block (e.g. the 8-entry GPU submit ring) to
// both `loader.log` and `errors.log` (plus USB mirrors) in a single write+flush
// per handle without the 1024-byte single-line truncation limit.
void LogMirroredBlock(const char* text);

// Enqueue-only twins of the Mirrored pair: same content, both files (the ring's
// also_errors flag), but the calling thread never performs disk or USB I/O.
// For per-frame paths (LogFrameDiag on ui-main): a synchronous mirror write
// wedged the UI 3.6 s behind a stalled USB drive and the 3 s watchdog killed
// the run. Hang survival moves to the sampler's stall-time dump (device.cpp).
void LogEnqueue(Level level, const char* format, ...);
void LogEnqueueBlock(const char* text);

// Runtime USB-mirror gate (xbox.log_mirror, default 0 = OFF). Every mirrored
// write lands in <dump>\bbxbox_logs on the same USB device the game reads its
// dump from; log-8's UI wedge died inside one of those writes. LocalState is
// the log home. Boot-time mirror banners in LogOpen are unaffected.
void LogSetMirrorEnabled(bool enabled);

// Emergency hang/watchdog exit helpers: zero `g_mutex`, zero heap allocation,
// zero `OutputDebugStringA`, single `WriteFile` + `FlushFileBuffers` per handle.
// `LogEmergencyHalt()` stops all non-emergency log writes from other threads so
// guest threads cannot race on file/USB handles before TerminateProcess().
void LogEmergencyHalt();
// Monotonic GetTickCount64() stamp (low bit set, 0 while not halted) recorded
// by the first LogEmergencyHalt() call so the lock-free watchdog thread can
// hard-terminate if FatalFlushAndTerminate() stalls inside a USB flush.
[[nodiscard]] std::uint64_t LogEmergencyStartedMs();
void LogEmergencyWriteLocal(const char* text);
void LogEmergencyWriteMirror(const char* text);
void LogEmergencyWriteCrash(const char* text);

// Independent append handles for the 5s bake sampler: never acquires the
// normal logger/recent-line/mirror mutexes. Called OFF the UI thread because
// storage itself can block. Debug output precedes any disk operation.
void LogIndependentTelemetry(const char* line);

// One heartbeat line straight to `<LocalState>\heartbeat.log` through its own
// handle: no async ring, no `g_mutex`, no mirror - the witness that keeps
// ticking when every other log path has gone silent, so a run that freezes
// ends with a line naming the live subsystems (1 Hz, telemetry thread only).
void LogHeartbeatDirect(const char* text);

// Elapsed milliseconds since LogOpen, matching the `[seconds.ms]` prefix.
[[nodiscard]] std::uint64_t LogElapsedMs();

// Shorthands: the log is written from guest threads too, so these are
// internally locked and never throw.
template <class... Args>
void LogF(const char* format, Args... args) {
    LogMessage(Level::kInfo, format, args...);
}

// The address of the faulting instruction and the module base, as
// `uwp_last_chance_logger` prints them; CI resolves the RVA with
// xbox/scripts/symbolicate.py against the build's .map.
void LogLastChance(const char* what, std::uintptr_t address, std::uintptr_t module_base);

// Installs the vectored exception handler and the terminate/unhandled hooks.
// Called once, first thing in main.
void InstallLastChanceLogger();

// The last line logged, for the crash handler (no allocation on that path).
const char* LastLine();

// Snapshot of the most recent formatted log lines (chronological, up to 64),
// used by the stall detector and the scrollable Xbox Debug menu.
[[nodiscard]] std::vector<std::string> LogRecentLines();

// --- the black box on the player's stick -----------------------------------
//
// `LogMirrorToUsb` is called as soon as a dump folder is granted (the same
// folder the picker handed out): it creates `<dump>\bbxbox_logs\`, mirrors
// every line that follows there unbuffered, and keeps `crash.log` open beside
// it for the fault report. False (and a logged reason) when the folder cannot
// be written. Safe to call twice; the folder does not change mid-run.
bool LogMirrorToUsb(const std::string& dump_root);
bool LogMirrorActive();

// The backend's breadcrumb: the last command replayed, the PSO or shader that
// was being built. Written into the crash report, so a device hang says what
// the GPU was asked to do rather than "it crashed". No lock, no allocation.
void LogCrumb(const char* what);
// A removed device and its GetDeviceRemovedReason(); part of the same report.
void LogDeviceRemoved(long reason);
long LogDeviceReason();

// Flushes both the log and the crash breadcrumb. Called on suspend and on
// present failures.
void LogFlush();

}  // namespace bbx::platform
