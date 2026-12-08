// SPDX-License-Identifier: GPL-3.0-or-later
// Regression tests for Landmine #62: 4/8-byte `host_gpu_mem_write_ordered` /
// `host_gpu_mem_write_serial` label & counter writes must record into
// GuestMemory's open command list WITHOUT calling `ExecuteCommandLists()` per
// write, coalescing into <= 1 WDDM submission until `FenceWait`, `Present`, or
// `kMaxBatchOps` (256).
#include "harness.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "host/gpu.h"
#include "src/host/d3d12/host_gpu_d3d12.h"

namespace {

struct MockSession {
    static constexpr std::uint32_t kMaxBatchOps = 256;

    std::uint64_t submitted = 10;
    std::uint64_t completed = 10;
    bool batch_open = false;
    bool gfx_open = false;
    std::uint32_t batch_ops = 0;
    std::size_t batch_bytes = 0;
    std::uint64_t execute_command_lists_calls = 0;

    void FlushAllLocked() {
        if (!batch_open && !gfx_open) return;
        batch_open = false;
        gfx_open = false;
        batch_ops = 0;
        batch_bytes = 0;
        ++execute_command_lists_calls;
        ++submitted;
    }

    static std::uint64_t FenceSubmitted(void* user) {
        return static_cast<MockSession*>(user)->submitted;
    }
    static std::uint64_t FenceCompleted(void* user) {
        return static_cast<MockSession*>(user)->completed;
    }
    static std::uint64_t FenceSignal(void* user) {
        auto& s = *static_cast<MockSession*>(user);
        s.FlushAllLocked();
        return s.submitted;
    }
    static bool FenceWait(void* user, std::uint64_t value, std::uint64_t /*timeout_ms*/) {
        auto& s = *static_cast<MockSession*>(user);
        if (s.completed >= value) return true;
        if (value > s.submitted) {
            s.FlushAllLocked();
        }
        const std::uint64_t target = std::min(value, s.submitted);
        s.completed = std::max(s.completed, target);
        return true;
    }
    static bool MemWriteSerial(void* user, std::uint64_t va, const void* data, std::size_t bytes,
                               std::uint64_t* out_serial) {
        if (va == 0 || data == nullptr || bytes == 0 || bytes % 4 != 0) return false;
        auto& s = *static_cast<MockSession*>(user);
        s.batch_open = true;
        ++s.batch_ops;
        s.batch_bytes += bytes;
        if (s.batch_ops >= kMaxBatchOps) {
            s.FlushAllLocked();
        }
        if (out_serial != nullptr) {
            *out_serial = s.batch_open ? s.submitted : (s.submitted > 0 ? s.submitted - 1 : 0);
        }
        return true;
    }
    static bool MemWrite(void* user, std::uint64_t va, const void* data, std::size_t bytes) {
        return MemWriteSerial(user, va, data, bytes, nullptr);
    }
    static bool MemHasPending(void* user) {
        return static_cast<MockSession*>(user)->batch_open;
    }
    static bool HasPending(void* user) {
        const auto& s = *static_cast<MockSession*>(user);
        return s.batch_open || s.gfx_open;
    }

    bbx::d3d12::GuestGpuBinding MakeBinding() {
        bbx::d3d12::GuestGpuBinding b{};
        b.ready = true;
        b.user = this;
        b.fence_submitted = &FenceSubmitted;
        b.fence_completed = &FenceCompleted;
        b.fence_signal = &FenceSignal;
        b.fence_wait = &FenceWait;
        b.mem_write = &MemWrite;
        b.mem_write_serial = &MemWriteSerial;
        b.mem_has_pending = &MemHasPending;
        b.has_pending = &HasPending;
        return b;
    }
};

struct ScopedBinding {
    explicit ScopedBinding(const bbx::d3d12::GuestGpuBinding* b) {
        bbx::d3d12::SetGuestGpuBinding(b);
    }
    ~ScopedBinding() { bbx::d3d12::SetGuestGpuBinding(nullptr); }
};

}  // namespace

TEST(HostGpuOrderedWrites32CoalesceIntoSingleSubmitOnFenceWait) {
    MockSession mock{};
    const auto binding = mock.MakeBinding();
    ScopedBinding guard(&binding);

    std::uint64_t cp_writes_need = 0;
    for (std::uint32_t i = 0; i < 32; ++i) {
        const std::uint64_t payload = 0x1000ull + i;
        const std::size_t bytes = (i % 2 == 0) ? 4u : 8u;
        std::uint64_t serial = 0;
        CHECK(host_gpu_mem_write_ordered(0x100000ull + i * 8ull, &payload, bytes, &serial));
        CHECK_EQ(serial, std::uint64_t{10});
        cp_writes_need = std::max(cp_writes_need, serial + 1);
    }

    // Zero ExecuteCommandLists calls while recording all 32 4/8-byte writes.
    CHECK_EQ(mock.execute_command_lists_calls, std::uint64_t{0});
    CHECK(mock.batch_open);
    CHECK_EQ(mock.batch_ops, 32u);
    CHECK_EQ(cp_writes_need, std::uint64_t{11});

    // FenceWait flushes the open batch in ONE coalesced submission (#11).
    CHECK(host_gpu_wait_completed(cp_writes_need, 2'000'000'000ull));
    CHECK_EQ(mock.execute_command_lists_calls, std::uint64_t{1});
    CHECK(!mock.batch_open);
    CHECK_EQ(mock.submitted, std::uint64_t{11});
    CHECK_EQ(mock.completed, std::uint64_t{11});
}

TEST(HostGpuOrderedWrites32CoalesceIntoPresentFlushAndRespectMaxBatchOps) {
    MockSession mock{};
    const auto binding = mock.MakeBinding();
    ScopedBinding guard(&binding);

    std::uint64_t cp_writes_need = 0;
    for (std::uint32_t i = 0; i < 32; ++i) {
        const std::uint32_t word = 0xCAFE0000u + i;
        std::uint64_t serial = 0;
        CHECK(host_gpu_mem_write_ordered(0x200000ull + i * 4ull, &word, sizeof(word), &serial));
        cp_writes_need = std::max(cp_writes_need, serial + 1);
    }
    CHECK_EQ(mock.execute_command_lists_calls, std::uint64_t{0});

    // Present / explicit submit flushes once; subsequent FenceWait sees
    // `cp_writes_need <= SubmittedValue()` and issues zero extra submissions.
    host_gpu_submit();
    CHECK_EQ(mock.submitted, std::uint64_t{11});
    CHECK_EQ(mock.execute_command_lists_calls, std::uint64_t{1});
    CHECK(host_gpu_wait_completed(cp_writes_need, 2'000'000'000ull));
    CHECK_EQ(mock.execute_command_lists_calls, std::uint64_t{1});

    // 256th write hits kMaxBatchOps auto-flush: serial must still name fence 12
    // (`serial == 11`, `need == 12`), never an unrecorded fence 13.
    std::uint64_t boundary_need = 0;
    for (std::uint32_t i = 0; i < MockSession::kMaxBatchOps; ++i) {
        const std::uint32_t word = i;
        std::uint64_t serial = 0;
        CHECK(host_gpu_mem_write_ordered(0x300000ull + i * 4ull, &word, sizeof(word), &serial));
        CHECK_EQ(serial, std::uint64_t{11});
        boundary_need = std::max(boundary_need, serial + 1);
    }
    CHECK_EQ(mock.execute_command_lists_calls, std::uint64_t{2});
    CHECK(!mock.batch_open);
    CHECK_EQ(mock.submitted, std::uint64_t{12});
    CHECK_EQ(boundary_need, std::uint64_t{12});
    CHECK(host_gpu_wait_completed(boundary_need, 2'000'000'000ull));
    CHECK_EQ(mock.execute_command_lists_calls, std::uint64_t{2});
    CHECK_EQ(mock.completed, std::uint64_t{12});
}

TEST(HostGpuWorkNeedsAndSubmitForFlipFlushOpenGraphicsBatch) {
    MockSession mock{};
    const auto binding = mock.MakeBinding();
    ScopedBinding guard(&binding);

    // No open work -> need equals already-submitted fence 10; submit_for_flip is a no-op.
    CHECK_EQ(host_gpu_work_needs(), std::uint64_t{10});
    host_gpu_submit_for_flip(10);
    CHECK_EQ(mock.execute_command_lists_calls, std::uint64_t{0});

    // Open GuestGraphics draw list (`gfx_open = true`, `batch_open = false`):
    // `host_gpu_work_needs()` must return `submitted + 1` (11), and
    // `host_gpu_submit_for_flip(11)` must flush the graphics batch before flip!
    mock.gfx_open = true;
    const std::uint64_t need = host_gpu_work_needs();
    CHECK_EQ(need, std::uint64_t{11});
    host_gpu_submit_for_flip(need);
    CHECK_EQ(mock.execute_command_lists_calls, std::uint64_t{1});
    CHECK(!mock.gfx_open);
    CHECK_EQ(mock.submitted, std::uint64_t{11});
}

