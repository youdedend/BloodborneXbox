// Portable sub-range protection tracking and 64 KiB granularity planning for
// core/win_vm.cpp and hle/kernel.cpp (BBX_UWP / Windows placeholder views).
//
// Why this exists:
//   On Xbox Series X|S (BBX_UWP), guest direct and flexible memory views are
//   backed by large SEC_RESERVE file mappings demand-committed on fault in
//   64 KiB chunks by sec_reserve_veh. Storing a single (noaccess, prot) pair
//   per View caused any sub-range sceKernelMprotect(..., PROT_NONE / PROT_READ)
//   to clobber the protection of the entire multi-hundred-MiB view, so the
//   next demand-commit across a 64 KiB boundary in an unrelated writable region
//   was wrongly rejected with 0xC0000005.
//
//   Likewise, Orbis pages are 16 KiB (0x4000) while Windows view granularity is
//   64 KiB (0x10000). Rounding a partial munmap up to 64 KiB destroys live
//   adjacent guest pages sharing the same 64 KiB block unless we check whether
//   any sibling mapping remains in that block.
//
// Kept header-only with zero Win32 includes so host unit tests exercise the
// exact production interval logic.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

struct WinVmProtSpan {
    std::uint64_t lo = 0;
    std::uint64_t hi = 0;
    std::uint32_t prot = 0;
};

class WinVmProtMap {
public:
    WinVmProtMap() = default;

    WinVmProtMap(std::uint64_t base, std::uint64_t len, std::uint32_t initial_prot)
        : base_(base), end_(base + len) {
        if (len > 0 && end_ > base_) {
            spans_.push_back(WinVmProtSpan{base_, end_, initial_prot});
        } else {
            end_ = base_;
        }
    }

    std::uint64_t base() const { return base_; }
    std::uint64_t end() const { return end_; }
    std::size_t size() const { return spans_.size(); }
    const std::vector<WinVmProtSpan>& spans() const { return spans_; }

    // Replaces the tracked protection on [lo, hi) (clipped to [base_, end_)),
    // splitting existing spans as needed and coalescing adjacent identical
    // protections. Bytes outside [lo, hi) are never modified.
    void set_range(std::uint64_t lo, std::uint64_t hi, std::uint32_t prot) {
        if (lo >= hi || base_ >= end_) return;
        const std::uint64_t clo = (std::max)(lo, base_);
        const std::uint64_t chi = (std::min)(hi, end_);
        if (clo >= chi) return;

        std::vector<WinVmProtSpan> out;
        out.reserve(spans_.size() + 2);
        auto push = [&](std::uint64_t slo, std::uint64_t shi, std::uint32_t sprot) {
            if (slo >= shi) return;
            if (!out.empty() && out.back().hi == slo && out.back().prot == sprot) {
                out.back().hi = shi;
            } else {
                out.push_back(WinVmProtSpan{slo, shi, sprot});
            }
        };

        bool inserted = false;
        for (const WinVmProtSpan& s : spans_) {
            if (s.hi <= clo) {
                push(s.lo, s.hi, s.prot);
            } else if (s.lo >= chi) {
                if (!inserted) {
                    push(clo, chi, prot);
                    inserted = true;
                }
                push(s.lo, s.hi, s.prot);
            } else {
                if (s.lo < clo) {
                    push(s.lo, clo, s.prot);
                }
                if (!inserted) {
                    push(clo, chi, prot);
                    inserted = true;
                }
                if (s.hi > chi) {
                    push(chi, s.hi, s.prot);
                }
            }
        }
        if (!inserted) {
            push(clo, chi, prot);
        }
        spans_.swap(out);
    }

    // Returns the span covering `addr`, or false if `addr` is outside the map.
    bool lookup(std::uint64_t addr, WinVmProtSpan* out) const {
        if (spans_.empty() || addr < base_ || addr >= end_) return false;
        auto it = std::upper_bound(
            spans_.begin(), spans_.end(), addr,
            [](std::uint64_t a, const WinVmProtSpan& s) { return a < s.lo; });
        if (it == spans_.begin()) return false;
        --it;
        if (addr >= it->lo && addr < it->hi) {
            if (out != nullptr) *out = *it;
            return true;
        }
        return false;
    }

    // Extracts a sub-map covering [lo, lo + len) for a kept slice after a
    // partial view unmap. Any uncovered gap (should not happen) uses `fallback`.
    WinVmProtMap slice(std::uint64_t lo, std::uint64_t len, std::uint32_t fallback = 0) const {
        WinVmProtMap result;
        if (len == 0) return result;
        const std::uint64_t hi = lo + len;
        if (hi <= lo) return result;
        result.base_ = lo;
        result.end_ = hi;
        auto push = [&](std::uint64_t slo, std::uint64_t shi, std::uint32_t sprot) {
            if (slo >= shi) return;
            if (!result.spans_.empty() && result.spans_.back().hi == slo &&
                result.spans_.back().prot == sprot) {
                result.spans_.back().hi = shi;
            } else {
                result.spans_.push_back(WinVmProtSpan{slo, shi, sprot});
            }
        };
        std::uint64_t cursor = lo;
        for (const WinVmProtSpan& s : spans_) {
            if (s.hi <= lo) continue;
            if (s.lo >= hi) break;
            const std::uint64_t slo = (std::max)(s.lo, lo);
            const std::uint64_t shi = (std::min)(s.hi, hi);
            if (slo > cursor) {
                push(cursor, slo, fallback);
            }
            push(slo, shi, s.prot);
            cursor = shi;
        }
        if (cursor < hi) {
            push(cursor, hi, fallback);
        }
        return result;
    }

private:
    std::uint64_t base_ = 0;
    std::uint64_t end_ = 0;
    std::vector<WinVmProtSpan> spans_;
};

struct WinVmRange {
    std::uint64_t lo = 0;
    std::uint64_t hi = 0;
    std::uint64_t len() const { return hi > lo ? hi - lo : 0; }
};

// Computes the demand-commit chunk [lo, hi) for a fault at `addr`, bounded to:
//   - one `gran` (64 KiB) aligned chunk around `addr`,
//   - the view bounds [view_lo, view_hi),
//   - the matching protection span [span_lo, span_hi) rounded out to host `page`,
//   - the contiguous MEM_RESERVE VirtualQuery region [mbi_lo, mbi_hi).
// So committing a writable page never commits an adjacent NOACCESS/RO guard
// sub-range or straddles a mixed MEM_COMMIT/MEM_RESERVE boundary.
inline WinVmRange win_vm_compute_commit_window(std::uint64_t addr,
                                               std::uint64_t view_lo,
                                               std::uint64_t view_hi,
                                               std::uint64_t span_lo,
                                               std::uint64_t span_hi,
                                               std::uint64_t mbi_lo,
                                               std::uint64_t mbi_hi,
                                               std::uint64_t gran = 0x10000ull,
                                               std::uint64_t page = 0x1000ull) {
    if (gran == 0 || page == 0 || (gran & (gran - 1)) != 0 || (page & (page - 1)) != 0) {
        return {};
    }
    const std::uint64_t page_mask = ~(page - 1);
    const std::uint64_t page_lo = addr & page_mask;
    const std::uint64_t page_hi = page_lo + page;
    if (page_hi <= page_lo) return {};

    const std::uint64_t chunk_lo = addr & ~(gran - 1);
    const std::uint64_t chunk_hi =
        (chunk_lo <= UINT64_MAX - gran) ? (chunk_lo + gran) : UINT64_MAX;

    const std::uint64_t aligned_span_lo = span_lo & page_mask;
    const std::uint64_t aligned_span_hi =
        (span_hi <= UINT64_MAX - (page - 1)) ? ((span_hi + (page - 1)) & page_mask) : UINT64_MAX;

    std::uint64_t lo = (std::max)((std::max)(chunk_lo, view_lo),
                                  (std::max)(aligned_span_lo, mbi_lo));
    std::uint64_t hi = (std::min)((std::min)(chunk_hi, view_hi),
                                  (std::min)(aligned_span_hi, mbi_hi));
    lo &= page_mask;
    hi &= page_mask;
    if (lo > page_lo || hi < page_hi || lo >= hi) {
        return {};
    }
    return WinVmRange{lo, hi};
}

struct WinVmUnmapPlan {
    std::vector<WinVmRange> unmap_blocks;       // 64 KiB-aligned runs safe to unmap
    std::vector<WinVmRange> protect_noaccess;   // exact sub-64-KiB ranges sharing a live block
};

// Plans Windows 64 KiB view unmaps for an already-cut guest range [lo, hi).
// `block_has_live(blk_lo, blk_hi)` returns true when any still-live guest
// mapping remains inside that 64 KiB block.
template <typename Fn>
WinVmUnmapPlan win_vm_plan_unmap_64k(std::uint64_t lo, std::uint64_t hi, Fn&& block_has_live,
                                     std::uint64_t gran = 0x10000ull) {
    WinVmUnmapPlan plan;
    if (lo >= hi || gran == 0 || (gran & (gran - 1)) != 0) return plan;
    const std::uint64_t mask = ~(gran - 1);
    const std::uint64_t first_blk = lo & mask;
    const std::uint64_t last_blk = (hi - 1) & mask;

    auto append_merged = [](std::vector<WinVmRange>& vec, std::uint64_t rlo, std::uint64_t rhi) {
        if (rlo >= rhi) return;
        if (!vec.empty() && vec.back().hi == rlo) {
            vec.back().hi = rhi;
        } else {
            vec.push_back(WinVmRange{rlo, rhi});
        }
    };

    for (std::uint64_t blk = first_blk;; blk += gran) {
        const std::uint64_t blk_hi = blk + gran;
        const std::uint64_t sub_lo = (std::max)(lo, blk);
        const std::uint64_t sub_hi = (std::min)(hi, blk_hi);
        if (block_has_live(blk, blk_hi)) {
            append_merged(plan.protect_noaccess, sub_lo, sub_hi);
        } else {
            append_merged(plan.unmap_blocks, blk, blk_hi);
        }
        if (blk == last_blk) break;
    }
    return plan;
}

// Per-thread lock-free guard against infinite VEH page-fault retry storms.
// Allows at most kMaxConsecutiveRetries (2) consecutive retries at the exact
// same (rip, fault_addr) — enough to survive benign concurrent partial-unmap
// remap or mprotect races — and rejects the 3rd consecutive fault so the
// exception reaches SetUnhandledExceptionFilter, logs diagnostics, and exits
// cleanly instead of locking up Xbox OS in a kernel page-fault loop.
struct WinVmFaultRetryTracker {
    static constexpr std::uint32_t kMaxConsecutiveRetries = 2u;

    std::uint64_t last_rip = 0;
    std::uint64_t last_addr = 0;
    std::uint32_t consecutive = 0;

    bool would_exceed(std::uint64_t rip, std::uint64_t addr) const {
        return consecutive >= kMaxConsecutiveRetries && rip == last_rip && addr == last_addr;
    }

    bool allow_retry(std::uint64_t rip, std::uint64_t addr) {
        if (rip == last_rip && addr == last_addr) {
            if (consecutive >= kMaxConsecutiveRetries) {
                if (consecutive < UINT32_MAX) ++consecutive;
                return false;
            }
            ++consecutive;
            return true;
        }
        last_rip = rip;
        last_addr = addr;
        consecutive = 1u;
        return true;
    }

    void reset() {
        last_rip = 0;
        last_addr = 0;
        consecutive = 0;
    }
};
