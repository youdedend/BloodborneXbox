// SPDX-License-Identifier: GPL-3.0-or-later
// Bounded handoff and independent, non-waiting diagnostics for console baking.
#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#include "host/d3d12/bbx_shader_bake.h"

namespace bbx::d3d12 {
inline std::uint64_t BakeNowMs() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
enum class BakeThreadPhase : std::uint32_t {
    idle, setup, wait, drain, merge, snapshot, submit, progress, logging, quarantine,
    breadcrumb_lock, breadcrumb_snapshot, breadcrumb_serialize, breadcrumb_io,
    decode, translate, lift, hlsl, dxc_wait, dxc_compile, signing, validate, compress,
    completion_wait, serialize, open, write, flush, close, rename, cleanup, join,
    final_write, done, exception
};
inline const char* BakeThreadPhaseName(BakeThreadPhase phase) noexcept {
#define BBX_BAKE_PHASE(x) case BakeThreadPhase::x: return #x
    switch (phase) {
    BBX_BAKE_PHASE(idle); BBX_BAKE_PHASE(setup); BBX_BAKE_PHASE(wait);
    BBX_BAKE_PHASE(drain); BBX_BAKE_PHASE(merge); BBX_BAKE_PHASE(snapshot);
    BBX_BAKE_PHASE(submit); BBX_BAKE_PHASE(progress); BBX_BAKE_PHASE(logging);
    BBX_BAKE_PHASE(quarantine); BBX_BAKE_PHASE(breadcrumb_lock);
    BBX_BAKE_PHASE(breadcrumb_snapshot); BBX_BAKE_PHASE(breadcrumb_serialize);
    BBX_BAKE_PHASE(breadcrumb_io); BBX_BAKE_PHASE(decode); BBX_BAKE_PHASE(translate);
    BBX_BAKE_PHASE(lift); BBX_BAKE_PHASE(hlsl); BBX_BAKE_PHASE(dxc_wait);
    BBX_BAKE_PHASE(dxc_compile); BBX_BAKE_PHASE(signing); BBX_BAKE_PHASE(validate);
    BBX_BAKE_PHASE(compress); BBX_BAKE_PHASE(completion_wait); BBX_BAKE_PHASE(serialize);
    BBX_BAKE_PHASE(open); BBX_BAKE_PHASE(write); BBX_BAKE_PHASE(flush);
    BBX_BAKE_PHASE(close); BBX_BAKE_PHASE(rename); BBX_BAKE_PHASE(cleanup);
    BBX_BAKE_PHASE(join); BBX_BAKE_PHASE(final_write); BBX_BAKE_PHASE(done);
    BBX_BAKE_PHASE(exception);
    }
#undef BBX_BAKE_PHASE
    return "unknown";
}
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
struct BakeThreadTrace {
    std::atomic<BakeThreadPhase> phase{BakeThreadPhase::idle};
    std::atomic<std::uint64_t> since_ms{0}, ticks{0}, shader_key{0}, bytes{0};
    std::atomic<std::uint32_t> item_index{0};
    void Set(BakeThreadPhase next) noexcept {
        // Single writer per trace. Readers take one bounded, advisory sample;
        // never a seqlock/retry loop that could spin on a frozen producer.
        if (phase.load(std::memory_order_relaxed) != next) {
            since_ms.store(BakeNowMs(), std::memory_order_relaxed);
            phase.store(next, std::memory_order_release);
        }
    }
    void Reset() noexcept {
        since_ms.store(BakeNowMs()); ticks.store(0); shader_key.store(0);
        bytes.store(0); item_index.store(0); phase.store(BakeThreadPhase::idle);
    }
};
struct BakeTelemetry {
    std::atomic<bool> active{false}, cancel_requested{false};
    BakeThreadTrace coordinator, io;
    std::array<BakeThreadTrace, 2> worker;
    std::atomic<std::uint64_t> ui_ticks{0};
    void Reset() noexcept {
        active.store(false); cancel_requested.store(false); coordinator.Reset(); io.Reset();
        for (auto& w : worker) w.Reset();
        ui_ticks.store(0);
    }
    void Format(char* out, std::size_t capacity) const noexcept {
        const auto now = BakeNowMs();
        const auto age = [now](std::uint64_t since) { return now >= since ? now - since : 0; };
        const auto cs = coordinator.since_ms.load();
        const auto is = io.since_ms.load();
        const auto a = worker[0].since_ms.load();
        const auto b = worker[1].since_ms.load();
        std::snprintf(out, capacity,
            "bake cancel=%u coord=%s coord_phase_since_ms=%llu age=%llums coord_ticks=%llu "
            "io=%s io_since_ms=%llu age=%llums io_bytes=%llu ui_ticks=%llu "
            "w0=%s since_ms=%llu age=%llums key=%016llx item=%u "
            "w1=%s since_ms=%llu age=%llums key=%016llx item=%u",
            static_cast<unsigned>(cancel_requested.load()),
            BakeThreadPhaseName(coordinator.phase.load()), (unsigned long long)cs,
            (unsigned long long)age(cs), (unsigned long long)coordinator.ticks.load(),
            BakeThreadPhaseName(io.phase.load()), (unsigned long long)is,
            (unsigned long long)age(is), (unsigned long long)io.bytes.load(),
            (unsigned long long)ui_ticks.load(),
            BakeThreadPhaseName(worker[0].phase.load()), (unsigned long long)a,
            (unsigned long long)age(a), (unsigned long long)worker[0].shader_key.load(),
            worker[0].item_index.load(), BakeThreadPhaseName(worker[1].phase.load()),
            (unsigned long long)b, (unsigned long long)age(b),
            (unsigned long long)worker[1].shader_key.load(), worker[1].item_index.load());
    }
};

// No callbacks, serialization, allocation, I/O or destruction of payloads under
// this mutex. Each worker has one slot; a stalled consumer cannot grow memory.
template<class T, std::size_t N = 2> class BakeMailbox {
public:
    bool TryPut(std::size_t slot, std::unique_ptr<T>& value) {
        std::lock_guard<std::mutex> lock(mu_);
        if (slots_[slot]) return false;
        slots_[slot] = std::move(value);
        return true;
    }
    std::unique_ptr<T> Take(std::size_t slot) {
        std::lock_guard<std::mutex> lock(mu_);
        return std::move(slots_[slot]);
    }
private:
    std::mutex mu_;
    std::array<std::unique_ptr<T>, N> slots_;
};

struct BakeCheckpointJob {
    BakeCheckpoint data;
    std::uint32_t signed_count = 0, processed = 0, quarantine_generation = 0;
    std::string quarantine_text;
};
struct BakeCheckpointCompletion {
    bool ok = false;
    std::uint32_t signed_count = 0, processed = 0, quarantine_generation = 0;
    int error = 0;
};

// Exactly one immutable snapshot in flight, no unbounded write queue. The
// coordinator MUST poll Busy() rather than join a possibly stalled disk call.
// Lifetime remains joined: never detach a writer that refers to bake state.
class BakeCheckpointWriter {
public:
    using Write = std::function<void(const BakeCheckpointJob&, BakeCheckpointCompletion&)>;
    explicit BakeCheckpointWriter(Write write, BakeThreadTrace* trace = nullptr)
        : write_(std::move(write)), trace_(trace), thread_([this] { Run(); }) {}
    ~BakeCheckpointWriter() {
        { std::lock_guard<std::mutex> lock(mu_); stop_ = true; }
        cv_.notify_one();
        thread_.join();
    }
    bool Busy() const noexcept { return busy_.load(std::memory_order_acquire); }
    bool Ready() const {
        std::lock_guard<std::mutex> lock(mu_);
        return !busy_.load() && !completion_ && !stop_;
    }
    bool TrySubmit(std::unique_ptr<BakeCheckpointJob>& job) {
        if (!job) return false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (busy_.load() || completion_ || stop_) return false;
            pending_ = std::move(job);
            busy_.store(true, std::memory_order_release);
        }
        cv_.notify_one();
        return true;
    }
    bool Poll(BakeCheckpointCompletion& completion) {
        std::lock_guard<std::mutex> lock(mu_);
        if (!completion_) return false;
        completion = *completion_;
        completion_.reset();
        return true;
    }
private:
    void Run() {
        for (;;) {
            std::unique_ptr<BakeCheckpointJob> job;
            {
                std::unique_lock<std::mutex> lock(mu_);
                cv_.wait(lock, [&] { return stop_ || pending_; });
                if (!pending_) return;
                job = std::move(pending_);
            }
            BakeCheckpointCompletion result;
            result.signed_count = job->signed_count;
            result.processed = job->processed;
            result.quarantine_generation = job->quarantine_generation;
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
            try { write_(*job, result); }
            catch (...) { result.ok = false; result.error = -1; }
#else
            write_(*job, result);
#endif
            if (trace_) trace_->Set(BakeThreadPhase::cleanup);
            job.reset();  // free large snapshots with no lock held
            if (trace_) trace_->Set(BakeThreadPhase::done);
            {
                std::lock_guard<std::mutex> lock(mu_);
                completion_ = result;
                busy_.store(false, std::memory_order_release);
            }
        }
    }
    Write write_;
    BakeThreadTrace* trace_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::unique_ptr<BakeCheckpointJob> pending_;
    std::optional<BakeCheckpointCompletion> completion_;
    std::atomic<bool> busy_{false};
    std::thread thread_;
};
} // namespace bbx::d3d12
