// SPDX-License-Identifier: GPL-3.0-or-later
// Bounded lock-minimal async ring buffer for runtime gameplay logging (#63).
//
// Early boot milestones (Gate A, step 0..6) run synchronously so pre-launch
// crashes flush line-by-line. Once the guest starts, `kDebug`, `kInfo`, and
// `kWarn` route through `AsyncLogRing::Enqueue`:
//   - Callers copy formatted bytes into a fixed circular RAM buffer under a
//     short mutex that is NEVER held across `WriteFile` or `FlushFileBuffers`.
//   - If the ring fills during an extreme burst while USB I/O is slow, excess
//     bytes are counted and dropped rather than ever blocking `ui-main` or CP.
//   - A dedicated background worker thread (pinned to `guest_core_mask` at
//     `THREAD_PRIORITY_BELOW_NORMAL` via `WorkerInitFn`) batches writes and
//     calls `FlushFileBuffers` at most once every `flush_interval_ms` (300 ms).
//   - `EmergencyHaltAndDrain` atomically halts the worker and drains 100% of
//     buffered bytes in RAM without waiting on a potentially stalled USB handle.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace bbx::core {

class AsyncLogRing {
public:
    static constexpr std::size_t kDefaultCapacity = 256u * 1024u;
    static constexpr std::size_t kDefaultErrorsCapacity = 64u * 1024u;
    static constexpr std::uint32_t kDefaultFlushIntervalMs = 300u;

    using WorkerInitFn = void (*)(void* user);
    using WriteBatchFn = void (*)(void* user, const char* loader_data, std::size_t loader_len,
                                  const char* errors_data, std::size_t errors_len, bool flush_now);

    AsyncLogRing() = default;
    ~AsyncLogRing() { Stop(/*flush_remaining=*/false); }

    AsyncLogRing(const AsyncLogRing&) = delete;
    AsyncLogRing& operator=(const AsyncLogRing&) = delete;

    void Start(WriteBatchFn write_batch, void* user, WorkerInitFn worker_init = nullptr,
               std::size_t capacity = kDefaultCapacity,
               std::uint32_t flush_interval_ms = kDefaultFlushIntervalMs) {
        std::unique_lock<std::mutex> lk(mu_);
        if (running_) return;
        write_batch_ = write_batch;
        user_ = user;
        worker_init_ = worker_init;
        capacity_ = std::max<std::size_t>(4096u, capacity);
        errors_capacity_ = std::max<std::size_t>(1024u, std::min<std::size_t>(capacity_, kDefaultErrorsCapacity));
        flush_interval_ms_ = std::max<std::uint32_t>(1u, flush_interval_ms);
        loader_buf_.assign(capacity_, '\0');
        errors_buf_.assign(errors_capacity_, '\0');
        loader_head_ = 0;
        loader_used_ = 0;
        errors_head_ = 0;
        errors_used_ = 0;
        in_flight_pending_ = false;
        in_flight_loader_.clear();
        in_flight_errors_.clear();
        dropped_bytes_ = 0;
        stop_ = false;
        halted_.store(false, std::memory_order_release);
        flush_req_gen_ = 0;
        flush_done_gen_ = 0;
        running_ = true;
        lk.unlock();

        worker_ = std::thread([this]() { WorkerLoop(); });
    }

    void Stop(bool flush_remaining = true) {
        std::thread to_join;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!running_) return;
            if (flush_remaining && !halted_.load(std::memory_order_acquire)) {
                ++flush_req_gen_;
            }
            stop_ = true;
            to_join = std::move(worker_);
        }
        cv_.notify_all();
        if (to_join.joinable()) {
            to_join.join();
        }
        std::lock_guard<std::mutex> lk(mu_);
        running_ = false;
    }

    [[nodiscard]] bool IsRunning() const {
        std::lock_guard<std::mutex> lk(mu_);
        return running_ && !halted_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool IsHalted() const {
        return halted_.load(std::memory_order_acquire);
    }

    // Non-blocking enqueue: copies `data[0..len)` into the 256 KiB RAM ring and
    // returns immediately without touching disk or USB handles.
    bool Enqueue(const char* data, std::size_t len, bool also_errors = false) {
        if (data == nullptr || len == 0) return true;
        if (halted_.load(std::memory_order_acquire)) return false;

        bool should_wake = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!running_ || stop_ || halted_.load(std::memory_order_relaxed)) return false;

            const bool was_empty = (loader_used_ == 0 && errors_used_ == 0);
            if (dropped_bytes_ > 0) {
                char note[96];
                const int n = std::snprintf(
                    note, sizeof(note), "[async-log: ring overflow dropped %llu bytes]\n",
                    static_cast<unsigned long long>(dropped_bytes_));
                if (n > 0 && static_cast<std::size_t>(n) + len <= (capacity_ - loader_used_)) {
                    AppendRing(loader_buf_, capacity_, loader_head_, loader_used_, note,
                               static_cast<std::size_t>(n));
                    dropped_bytes_ = 0;
                }
            }

            if (len <= (capacity_ - loader_used_)) {
                AppendRing(loader_buf_, capacity_, loader_head_, loader_used_, data, len);
            } else {
                dropped_bytes_ += len;
                dropped_total_.fetch_add(len, std::memory_order_relaxed);
                should_wake = true;
            }

            if (also_errors && len <= (errors_capacity_ - errors_used_)) {
                AppendRing(errors_buf_, errors_capacity_, errors_head_, errors_used_, data, len);
            }

            if (was_empty || loader_used_ >= (capacity_ / 4u)) {
                should_wake = true;
            }
        }
        if (should_wake) {
            cv_.notify_one();
        }
        return true;
    }

    // Synchronously drains and flushes all currently queued bytes (used by
    // `LogFlush()`, `Level::kError`, and clean guest shutdown).
    void FlushSync() {
        std::unique_lock<std::mutex> lk(mu_);
        if (!running_ || halted_.load(std::memory_order_acquire)) return;
        const std::uint64_t target = ++flush_req_gen_;
        cv_.notify_all();
        done_cv_.wait(lk, [this, target]() {
            return flush_done_gen_ >= target || !running_ ||
                   halted_.load(std::memory_order_acquire);
        });
    }

    // Non-blocking, zero-heap-allocation drain into caller-supplied scratch
    // buffers. Safe to call from a crash handler / VEH (`halt = false` so a
    // caught SEH exception leaves async logging alive) or from
    // `EmergencyExitOnGpuHang` / `FatalFlushAndTerminate` (`halt = true`).
    // Never blocks on `mu_` (`try_to_lock`) or `worker_.join()`.
    bool TryDrainBuffers(bool halt, char* loader_out, std::size_t loader_cap,
                         std::size_t* loader_len, char* errors_out = nullptr,
                         std::size_t errors_cap = 0, std::size_t* errors_len = nullptr) noexcept {
        if (loader_len != nullptr) *loader_len = 0;
        if (errors_len != nullptr) *errors_len = 0;
        if (halt) {
            halted_.store(true, std::memory_order_release);
        }
        {
            std::unique_lock<std::mutex> lk(mu_, std::try_to_lock);
            if (!lk.owns_lock()) {
                return false;
            }
            if (loader_out != nullptr && loader_cap > 0 && loader_len != nullptr) {
                std::size_t written = 0;
                if (in_flight_pending_ && !in_flight_loader_.empty()) {
                    written += CopyClipped(loader_out + written, loader_cap - written,
                                           in_flight_loader_.data(), in_flight_loader_.size());
                }
                written += DrainRingToBuffer(loader_buf_, capacity_, loader_head_, loader_used_,
                                             loader_out + written, loader_cap - written);
                *loader_len = written;
            } else {
                loader_head_ = 0;
                loader_used_ = 0;
            }
            if (errors_out != nullptr && errors_cap > 0 && errors_len != nullptr) {
                std::size_t written = 0;
                if (in_flight_pending_ && !in_flight_errors_.empty()) {
                    written += CopyClipped(errors_out + written, errors_cap - written,
                                           in_flight_errors_.data(), in_flight_errors_.size());
                }
                written += DrainRingToBuffer(errors_buf_, errors_capacity_, errors_head_,
                                             errors_used_, errors_out + written,
                                             errors_cap - written);
                *errors_len = written;
            } else {
                errors_head_ = 0;
                errors_used_ = 0;
            }
            in_flight_pending_ = false;
            in_flight_loader_.clear();
            in_flight_errors_.clear();
        }
        if (halt) {
            cv_.notify_all();
            done_cv_.notify_all();
        }
        return true;
    }

    // Emergency halt for watchdog / crash exit: immediately stops the background
    // worker from starting new I/O and drains 100% of remaining RAM ring bytes
    // into `out_loader` / `out_errors` WITHOUT waiting on `worker_.join()` (so a
    // wedged USB drive can never block LocalState crash-log flushing).
    void EmergencyHaltAndDrain(std::string* out_loader, std::string* out_errors = nullptr) {
        halted_.store(true, std::memory_order_release);
        {
            std::unique_lock<std::mutex> lk(mu_, std::try_to_lock);
            if (lk.owns_lock()) {
                if (out_loader != nullptr) {
                    out_loader->clear();
                    if (in_flight_pending_ && !in_flight_loader_.empty()) {
                        *out_loader += in_flight_loader_;
                    }
                    std::string tail;
                    DrainRingToString(loader_buf_, capacity_, loader_head_, loader_used_, tail);
                    *out_loader += tail;
                } else {
                    loader_head_ = 0;
                    loader_used_ = 0;
                }
                if (out_errors != nullptr) {
                    out_errors->clear();
                    if (in_flight_pending_ && !in_flight_errors_.empty()) {
                        *out_errors += in_flight_errors_;
                    }
                    std::string tail;
                    DrainRingToString(errors_buf_, errors_capacity_, errors_head_, errors_used_,
                                      tail);
                    *out_errors += tail;
                } else {
                    errors_head_ = 0;
                    errors_used_ = 0;
                }
                in_flight_pending_ = false;
                in_flight_loader_.clear();
                in_flight_errors_.clear();
            }
        }
        cv_.notify_all();
        done_cv_.notify_all();
    }

    // Called at the start of `WriteBatchFn` before writing to LocalState:
    // atomically claims the popped batch if `EmergencyHaltAndDrain` has not
    // already drained it.
    [[nodiscard]] bool ClaimInFlightForWorker() {
        std::lock_guard<std::mutex> lk(mu_);
        if (halted_.load(std::memory_order_acquire)) {
            in_flight_pending_ = false;
            return false;
        }
        in_flight_pending_ = false;
        in_flight_loader_.clear();
        in_flight_errors_.clear();
        return true;
    }

    [[nodiscard]] std::uint64_t DroppedBytesTotal() const {
        return dropped_total_.load(std::memory_order_relaxed);
    }

private:
    static void AppendRing(std::vector<char>& buf, std::size_t cap, std::size_t& head,
                           std::size_t& used, const char* src, std::size_t len) {
        const std::size_t tail = (head + used) % cap;
        const std::size_t first = std::min(len, cap - tail);
        std::memcpy(buf.data() + tail, src, first);
        if (len > first) {
            std::memcpy(buf.data(), src + first, len - first);
        }
        used += len;
    }

    static std::size_t CopyClipped(char* dst, std::size_t dst_cap, const char* src,
                                   std::size_t len) noexcept {
        if (dst == nullptr || dst_cap == 0 || src == nullptr || len == 0) return 0;
        const std::size_t n = std::min(len, dst_cap);
        std::memcpy(dst, src, n);
        return n;
    }

    static std::size_t DrainRingToBuffer(const std::vector<char>& buf, std::size_t cap,
                                         std::size_t& head, std::size_t& used, char* dst,
                                         std::size_t dst_cap) noexcept {
        if (used == 0 || cap == 0) return 0;
        const std::size_t total = used;
        const std::size_t old_head = head;
        head = 0;
        used = 0;
        if (dst == nullptr || dst_cap == 0) return 0;
        // Keep the newest tail if `dst_cap < total` so the last log lines right
        // before a crash or hang are never truncated away.
        const std::size_t skip = total > dst_cap ? (total - dst_cap) : 0;
        const std::size_t copy_len = total - skip;
        const std::size_t start = (old_head + skip) % cap;
        const std::size_t first = std::min(copy_len, cap - start);
        std::memcpy(dst, buf.data() + start, first);
        if (copy_len > first) {
            std::memcpy(dst + first, buf.data(), copy_len - first);
        }
        return copy_len;
    }

    static void DrainRingToString(const std::vector<char>& buf, std::size_t cap,
                                  std::size_t& head, std::size_t& used, std::string& out) {
        if (used == 0) return;
        out.resize(used);
        const std::size_t first = std::min(used, cap - head);
        std::memcpy(out.data(), buf.data() + head, first);
        if (used > first) {
            std::memcpy(out.data() + first, buf.data(), used - first);
        }
        head = 0;
        used = 0;
    }

    void WorkerLoop() {
        if (worker_init_ != nullptr) {
            worker_init_(user_);
        }

        std::string loader_batch;
        std::string errors_batch;
        loader_batch.reserve(16u * 1024u);
        errors_batch.reserve(4u * 1024u);

        const auto interval = std::chrono::milliseconds(flush_interval_ms_);
        auto last_flush = std::chrono::steady_clock::now();
        bool dirty_unflushed = false;

        std::unique_lock<std::mutex> lk(mu_);
        for (;;) {
            if (halted_.load(std::memory_order_acquire)) break;

            if (loader_used_ == 0 && errors_used_ == 0 && flush_done_gen_ >= flush_req_gen_ &&
                !stop_) {
                if (dirty_unflushed) {
                    const auto deadline = last_flush + interval;
                    (void)cv_.wait_until(lk, deadline, [this]() {
                        return stop_ || halted_.load(std::memory_order_acquire) ||
                               flush_done_gen_ < flush_req_gen_ || loader_used_ > 0 ||
                               errors_used_ > 0;
                    });
                } else {
                    cv_.wait(lk, [this]() {
                        return stop_ || halted_.load(std::memory_order_acquire) ||
                               flush_done_gen_ < flush_req_gen_ || loader_used_ > 0 ||
                               errors_used_ > 0;
                    });
                }
            }

            if (halted_.load(std::memory_order_acquire)) break;

            // Coalesce burst writes up to `flush_interval_ms_` unless an explicit
            // sync flush, shutdown, or >=25% high-water mark was reached.
            if (!stop_ && flush_done_gen_ >= flush_req_gen_ &&
                loader_used_ < (capacity_ / 4u) && (loader_used_ > 0 || errors_used_ > 0)) {
                const auto deadline = last_flush + interval;
                const auto now = std::chrono::steady_clock::now();
                if (now < deadline) {
                    (void)cv_.wait_until(lk, deadline, [this]() {
                        return stop_ || halted_.load(std::memory_order_acquire) ||
                               flush_done_gen_ < flush_req_gen_ ||
                               loader_used_ >= (capacity_ / 4u);
                    });
                }
            }

            if (halted_.load(std::memory_order_acquire)) break;

            const std::uint64_t req_gen = flush_req_gen_;
            const bool explicit_flush = (req_gen > flush_done_gen_) || stop_;
            loader_batch.clear();
            errors_batch.clear();
            DrainRingToString(loader_buf_, capacity_, loader_head_, loader_used_, loader_batch);
            DrainRingToString(errors_buf_, errors_capacity_, errors_head_, errors_used_,
                              errors_batch);

            const auto now = std::chrono::steady_clock::now();
            const bool interval_due = (now - last_flush) >= interval;
            const bool has_bytes = !loader_batch.empty() || !errors_batch.empty();
            const bool do_flush =
                explicit_flush || (interval_due && (has_bytes || dirty_unflushed));

            if (has_bytes || do_flush) {
                if (has_bytes) {
                    in_flight_loader_ = loader_batch;
                    in_flight_errors_ = errors_batch;
                    in_flight_pending_ = true;
                }
                WriteBatchFn fn = write_batch_;
                void* cb_user = user_;
                lk.unlock();
                if (fn != nullptr) {
                    if (!has_bytes) {
                        if (!halted_.load(std::memory_order_acquire)) {
                            fn(cb_user, nullptr, 0, nullptr, 0, do_flush);
                        }
                    } else if (ClaimInFlightForWorker()) {
                        fn(cb_user, loader_batch.data(), loader_batch.size(), errors_batch.data(),
                           errors_batch.size(), do_flush);
                    }
                }
                lk.lock();
                if (do_flush) {
                    last_flush = std::chrono::steady_clock::now();
                    dirty_unflushed = false;
                } else if (has_bytes) {
                    dirty_unflushed = true;
                }
            }

            if (req_gen > flush_done_gen_) {
                flush_done_gen_ = req_gen;
                done_cv_.notify_all();
            }

            if (stop_ && loader_used_ == 0 && errors_used_ == 0 &&
                flush_done_gen_ >= flush_req_gen_) {
                break;
            }
        }
        done_cv_.notify_all();
    }

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable done_cv_;
    WriteBatchFn write_batch_ = nullptr;
    WorkerInitFn worker_init_ = nullptr;
    void* user_ = nullptr;
    std::size_t capacity_ = kDefaultCapacity;
    std::size_t errors_capacity_ = kDefaultErrorsCapacity;
    std::uint32_t flush_interval_ms_ = kDefaultFlushIntervalMs;
    std::vector<char> loader_buf_;
    std::vector<char> errors_buf_;
    std::size_t loader_head_ = 0;
    std::size_t loader_used_ = 0;
    std::size_t errors_head_ = 0;
    std::size_t errors_used_ = 0;
    bool in_flight_pending_ = false;
    std::string in_flight_loader_;
    std::string in_flight_errors_;
    std::uint64_t dropped_bytes_ = 0;
    std::atomic<std::uint64_t> dropped_total_{0};
    std::uint64_t flush_req_gen_ = 0;
    std::uint64_t flush_done_gen_ = 0;
    bool running_ = false;
    bool stop_ = false;
    std::atomic<bool> halted_{false};
    std::thread worker_;
};

// Drains any queued RAM log lines from `ring` into caller-provided static
// scratch buffers (zero heap allocation, `try_to_lock` on `ring`), writes them
// unconditionally to `local_sink`, and opportunistically mirrors them to
// `mirror_sink` under `try_to_lock(mirror_mu)` so a wedged USB stick can never
// block `LocalState` crash/hang persistence while healthy USB drives receive
// 100% of the final pre-crash / pre-hang log tail.
inline bool EmergencyDrainAndMirror(AsyncLogRing& ring, bool halt, char* loader_scratch,
                                    std::size_t loader_cap, char* errors_scratch,
                                    std::size_t errors_cap, AsyncLogRing::WriteBatchFn local_sink,
                                    void* local_user, std::mutex& mirror_mu,
                                    AsyncLogRing::WriteBatchFn mirror_sink,
                                    void* mirror_user) noexcept {
    std::size_t loader_len = 0;
    std::size_t errors_len = 0;
    const bool drained = ring.TryDrainBuffers(halt, loader_scratch, loader_cap, &loader_len,
                                              errors_scratch, errors_cap, &errors_len);
    if (!drained || (loader_len == 0 && errors_len == 0)) {
        return drained;
    }
    const char* lptr = loader_len > 0 ? loader_scratch : nullptr;
    const char* eptr = errors_len > 0 ? errors_scratch : nullptr;
    if (local_sink != nullptr) {
        local_sink(local_user, lptr, loader_len, eptr, errors_len, true);
    }
    if (mirror_sink != nullptr) {
        std::unique_lock<std::mutex> mlk(mirror_mu, std::try_to_lock);
        if (mlk.owns_lock()) {
            mirror_sink(mirror_user, lptr, loader_len, eptr, errors_len, true);
        }
    }
    return true;
}

}  // namespace bbx::core
