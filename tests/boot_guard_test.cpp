// SPDX-License-Identifier: GPL-3.0-or-later
// The crash-loop guard. Two halves, tested where each lives:
//
//   * the policy is `DecideFromRecord` over a record, so a crash loop is a table
//     of cases here rather than two launches on a console;
//   * the file half runs over the same `bbx::hostfs` seam the console links, in a
//     temporary directory, so "the marker survives a kill" is checked as a file
//     that is read back after the writer is gone.
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>
#include <vector>

#include "harness.h"

#include "xbox/platform/boot_guard.h"
#include "xbox/platform/host_fs.h"

namespace {

namespace fsx = bbx::hostfs;
using namespace bbx::platform;

class ScratchDir {
public:
    explicit ScratchDir(const char* tag) {
        const char* base = std::getenv("TMPDIR");
        if (base == nullptr || base[0] == '\0') base = "/tmp";
        static unsigned counter = 0;
        char buffer[96];
        std::snprintf(buffer, sizeof(buffer), "bbx_guard_%s_%u_%u", tag,
                      static_cast<unsigned>(std::time(nullptr)), ++counter);
        root_ = fsx::JoinPath(base, buffer);
        (void)fsx::MkDir(root_, true);
    }
    ~ScratchDir() { RemoveTree(root_); }
    [[nodiscard]] const std::string& path() const { return root_; }

    static void RemoveTree(const std::string& root) {
        std::vector<fsx::DirEntry> entries;
        if (fsx::ListDir(root, &entries)) {
            for (const fsx::DirEntry& entry : entries) {
                const std::string child = fsx::JoinPath(root, entry.name);
                if (entry.is_dir) {
                    RemoveTree(child);
                } else {
                    (void)fsx::Unlink(child);
                }
            }
        }
        (void)fsx::RmDir(root);
    }

private:
    std::string root_;
};

// A guard of its own: the process-wide one is a singleton, and a test that binds
// it twice would leak its decision into the next case. Bound in place - the guard
// owns a mutex, so it is neither copyable nor movable, which is the point.
void BindGuard(BootGuard& guard, const std::string& dir) { guard.Bind(dir); }

std::string ReadMarker(const std::string& dir) {
    const std::string path = fsx::JoinPath(dir, kBootGuardFlagName);
    const int handle = fsx::Open(path, fsx::kRead);
    if (handle < 0) return {};
    char buffer[512] = {};
    const std::int64_t got = fsx::Read(handle, buffer, sizeof(buffer) - 1);
    (void)fsx::Close(handle);
    return got > 0 ? std::string(buffer, static_cast<std::size_t>(got)) : std::string();
}

}  // namespace

TEST(BootGuardParsesARecordItWrote) {
    const BootGuardRecord written{true, 3, "display-acquire"};
    const BootGuardRecord read = BootGuardRecord::Parse(written.Serialize());
    CHECK(read.armed);
    CHECK_EQ(read.crashes, 3);
    CHECK_EQ(read.stage, std::string("display-acquire"));
}

TEST(BootGuardParsesGarbageAsNoRecord) {
    for (const char* text : {"", "\n\n", "garbage", "armed=1\n", "crashes=7\n",
                             "armed=1\ncrashes=notanumber\nstage=\n"}) {
        const BootGuardRecord record = BootGuardRecord::Parse(text);
        // A truncated file must not put a launch into safe mode on its own: with
        // no stage there is no evidence a launch even started.
        CHECK(!record.armed);
    }
}

TEST(BootGuardPolicyCountsConsecutiveCrashes) {
    // Clean previous run: nothing to see, counter zero.
    const BootGuardDecision clean = DecideFromRecord(BootGuardRecord{});
    CHECK(!clean.safe_mode);
    CHECK_EQ(clean.crashes, 0);

    // One launch that armed and never cleared: a crash, but not yet a loop.
    const BootGuardDecision first = DecideFromRecord(BootGuardRecord{true, 0, "d3d12-device"});
    CHECK(!first.safe_mode);
    CHECK_EQ(first.crashes, 1);
    CHECK_EQ(first.last_stage, std::string("d3d12-device"));

    // Two: the launch that is starting runs the minimal boot path. The threshold
    // is what makes safe mode reachable: a build that cannot create a device
    // crashes too fast to be rescued by anything else.
    const BootGuardDecision second = DecideFromRecord(BootGuardRecord{true, 1, "first-present"});
    CHECK(second.safe_mode);
    CHECK_EQ(second.crashes, 2);
    CHECK(second.crashes >= kBootGuardCrashThreshold);

    // A launch that cleared its marker and then crashed later is a different bug
    // and must not inherit the loop's decision.
    const BootGuardDecision late = DecideFromRecord(BootGuardRecord{false, 0, "healthy"});
    CHECK(!late.safe_mode);
    CHECK_EQ(late.crashes, 0);
}

TEST(BootGuardFirstLaunchArmsTheMarker) {
    ScratchDir dir("first");
    BootGuard guard;
    BindGuard(guard, dir.path());
    const BootGuardDecision decision = guard.Begin(boot_stage::kBoot);
    CHECK(!decision.safe_mode);
    CHECK(guard.Bound());
    CHECK(guard.Armed());
    CHECK(guard.Path() == fsx::JoinPath(dir.path(), kBootGuardFlagName));
    const BootGuardRecord written = BootGuardRecord::Parse(ReadMarker(dir.path()));
    CHECK(written.armed);
    CHECK_EQ(written.crashes, 0);
    CHECK_EQ(written.stage, std::string(boot_stage::kBoot));
}

TEST(BootGuardSecondLaunchAfterAKillEntersSafeMode) {
    ScratchDir dir("loop");
    {
        BootGuard first;
        BindGuard(first, dir.path());
        (void)first.Begin(boot_stage::kBoot);
        first.SetStage(boot_stage::kDisplay);
        // No Clear(): this is the process being killed. The marker stays armed.
    }
    {
        BootGuard second;
        BindGuard(second, dir.path());
        const BootGuardDecision decision = second.Begin(boot_stage::kBoot);
        CHECK(!decision.safe_mode);  // one crash: still the normal path
        CHECK_EQ(decision.crashes, 1);
        CHECK_EQ(decision.last_stage, std::string(boot_stage::kDisplay));
    }
    {
        BootGuard third;
        BindGuard(third, dir.path());
        const BootGuardDecision decision = third.Begin(boot_stage::kBoot);
        CHECK(decision.safe_mode);  // two: safe mode, and the log says where
        CHECK_EQ(decision.previous_crashes, 1);
        CHECK_EQ(decision.last_stage, std::string(boot_stage::kBoot));
        CHECK(InSafeMode() == false);  // the singleton was never bound in this test
    }
}

TEST(BootGuardHealthyFrameClearsTheMarker) {
    ScratchDir dir("healthy");
    BootGuard guard;
    BindGuard(guard, dir.path());
    (void)guard.Begin(boot_stage::kBoot);

    // Frames before the threshold change nothing, and do not write to the disk.
    CHECK(!guard.FramePresented(0.0));
    CHECK(!guard.FramePresented(kBootGuardHealthySeconds - 0.5));
    CHECK(guard.Armed());
    CHECK(fsx::Exists(guard.Path()));

    CHECK(guard.FramePresented(kBootGuardHealthySeconds));
    CHECK(!guard.Armed());
    CHECK(!fsx::Exists(guard.Path()));
    // Only once: the present loop calls this every frame, so the second call must
    // be a no-op rather than a second unlink.
    CHECK(!guard.FramePresented(kBootGuardHealthySeconds + 1.0));

    // And the next launch starts from zero.
    BootGuard next;
    BindGuard(next, dir.path());
    const BootGuardDecision decision = next.Begin(boot_stage::kBoot);
    CHECK(!decision.safe_mode);
    CHECK_EQ(decision.crashes, 0);
}

TEST(BootGuardStageWritesAreBoundedAndSanitised) {
    ScratchDir dir("stage");
    BootGuard guard;
    BindGuard(guard, dir.path());
    (void)guard.Begin(boot_stage::kBoot);
    // A stage is a name, not a record: the newline and the '=' are what would let
    // a stage string forge an `armed=0` line, so both become '_'.
    guard.SetStage("guest/launch\narmed=1");
    const BootGuardRecord written = BootGuardRecord::Parse(ReadMarker(dir.path()));
    CHECK_EQ(written.stage, std::string("guest_launch_armed_1"));
    CHECK(written.armed);
    CHECK_EQ(written.crashes, 0);

    // A very long stage name is truncated rather than written whole: the file is
    // read with a fixed buffer at the next launch.
    guard.SetStage(std::string(200, 'x'));
    const BootGuardRecord long_stage = BootGuardRecord::Parse(ReadMarker(dir.path()));
    CHECK_EQ(long_stage.stage.size(), static_cast<std::size_t>(64));
}

TEST(BootGuardUnboundDoesNothingAndSaysSo) {
    BootGuard guard;  // never bound: LocalState was not available
    const BootGuardDecision decision = guard.Begin(boot_stage::kBoot);
    CHECK(!decision.safe_mode);
    CHECK(!guard.Bound());
    CHECK(!guard.Armed());
    guard.SetStage(boot_stage::kGuest);   // must not fault
    CHECK(!guard.FramePresented(1000.0));
    guard.Clear();                        // must not fault either
    CHECK(guard.Path().empty());
}
