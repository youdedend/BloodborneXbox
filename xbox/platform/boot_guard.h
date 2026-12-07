// SPDX-License-Identifier: GPL-3.0-or-later
// The crash-loop guard: "did the last launch get far enough to believe it?"
//
// The problem this exists for is the one that has no error message. A launch that
// faults before the present loop is a black screen, and on a console there is no
// task manager to fall back to: the player relaunches, gets the same black
// screen, and concludes the build is broken. Two of those in a row are enough to
// make the third launch behave differently on purpose.
//
// So every launch writes a small marker file into LocalState before it does
// anything that can fail, and updates it at each stage it reaches:
//
//   boot_guard.flag     armed=1
//                       crashes=1
//                       stage=display-acquire
//
// At the next launch the file is read before it is rewritten:
//
//   * armed and never cleared  -> the previous launch died. `crashes` counts one.
//   * crashes >= 2             -> the launch that is starting now runs in SAFE
//                                 MODE: the boot path is the minimal one (no
//                                 shader prewarm, no cached PSOs trusted, no
//                                 in-game overlay), so the console gets a
//                                 launcher instead of a second black screen.
//   * a frame presented, and 20 seconds in, still presenting -> clear the file.
//     `Clear()` deletes it, so the next launch starts from zero.
//
// The write is write-through (`hostfs::Flush`) and happens on a handful of stage
// changes, never per frame: a guard that does disk I/O in the present loop would
// be the freeze it is meant to prevent.
//
// Everything the policy decides is a pure function of the record, so the tests
// pin the policy without a file, a console or a clock; the file half is tested
// against a temporary directory through the same `bbx::hostfs` seam the console
// uses.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace bbx::platform {

// The marker file, inside LocalState. Named in the playbook's landmines doc
// (Gate B / AAA: "crash-loop safe mode"), so it is spelled the same here.
inline constexpr char kBootGuardFlagName[] = "boot_guard.flag";

// Two launches that both died before a healthy frame are a loop, not bad luck.
inline constexpr int kBootGuardCrashThreshold = 2;

// How long the app has to keep presenting before the launch counts as healthy.
// Long enough to cover device creation, the first pipeline compiles and the
// first second of guest code; short enough that a player who opens the launcher
// and walks away is not punished for it.
inline constexpr double kBootGuardHealthySeconds = 20.0;

// What the marker file holds. Parse is total: a truncated, empty or garbage file
// reads as "no record", which is the same answer as a clean previous launch.
struct BootGuardRecord {
    bool armed = false;   // a launch started and never reached healthy
    int crashes = 0;      // consecutive launches that never reached healthy
    std::string stage;    // the last stage a launch reported

    [[nodiscard]] static BootGuardRecord Parse(std::string_view text);
    [[nodiscard]] std::string Serialize() const;
};

// What the guard decides for the launch that is starting.
struct BootGuardDecision {
    bool safe_mode = false;      // run the minimal boot path
    int previous_crashes = 0;    // what the file said
    int crashes = 0;             // what the new record carries
    std::string last_stage;      // where the previous launch stopped
};

// The whole policy, as one pure function of the previous record.
[[nodiscard]] inline BootGuardDecision DecideFromRecord(const BootGuardRecord& previous) {
    BootGuardDecision decision;
    decision.last_stage = previous.stage;
    decision.previous_crashes = previous.crashes;
    // `armed` is the load-bearing bit: a launch that cleared the file and then
    // died (a crash after 20 healthy seconds, on exit) is a different bug from a
    // launch that never got a frame out, and only the second one is a loop.
    decision.crashes = previous.armed ? previous.crashes + 1 : 0;
    decision.safe_mode = decision.crashes >= kBootGuardCrashThreshold;
    return decision;
}

class BootGuard {
public:
    // Where the marker lives. Call once, as early as LocalState is known.
    void Bind(std::string local_state);

    // Reads the marker, decides, and re-arms it for this launch. Idempotent:
    // a second call in the same process returns the first decision.
    BootGuardDecision Begin(std::string_view stage);

    // Records where this launch is, write-through. Best effort: a guard that
    // cannot write is a guard with no memory, never a launch that does not start.
    void SetStage(std::string_view stage);

    // One presented frame. Clears the marker once `seconds_running` has passed
    // the healthy threshold. Returns true on the call that cleared it.
    bool FramePresented(double seconds_running);

    // Forget the record (a clean shutdown, or a test).
    void Clear();

    [[nodiscard]] bool Bound() const;
    [[nodiscard]] bool SafeMode() const;
    [[nodiscard]] bool Armed() const;
    [[nodiscard]] int Crashes() const;
    [[nodiscard]] std::string Stage() const;
    [[nodiscard]] std::string Path() const { return path_; }

private:
    void WriteLocked(bool armed, int crashes, std::string_view stage);

    mutable std::mutex mutex_;
    std::string local_state_;
    std::string path_;
    bool bound_ = false;
    bool begun_ = false;
    bool armed_ = false;
    int crashes_ = 0;
    std::string stage_;
    std::atomic<bool> safe_mode_{false};
    std::atomic<bool> cleared_{false};
};

// The process-wide guard. A function-local static, like the log: it outlives
// every use and never races static destruction.
[[nodiscard]] BootGuard& Guard();

// --- the thin facade main.cpp uses -----------------------------------------
// Same shape as LogOpen/LogMessage: one call at the top of the launch, then a
// stage marker at each step and a tick per presented frame.
BootGuardDecision BootGuardStart(const std::string& local_state);
void BootGuardStage(std::string_view stage);
bool BootGuardHealthyTick(double seconds_running);
[[nodiscard]] bool InSafeMode();

// The stages this app reports, in launch order. Named here so the tests and the
// docs agree with the code, and so a log reader knows what a stale stage means.
namespace boot_stage {
inline constexpr char kBoot[] = "boot";
inline constexpr char kStorage[] = "storage";
inline constexpr char kDisplay[] = "display-acquire";
inline constexpr char kDevice[] = "d3d12-device";
inline constexpr char kPresent[] = "first-present";
inline constexpr char kLauncher[] = "launcher";
inline constexpr char kGuest[] = "guest-launch";
inline constexpr char kHealthy[] = "healthy";
}  // namespace boot_stage

}  // namespace bbx::platform
