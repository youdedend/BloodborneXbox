// SPDX-License-Identifier: GPL-3.0-or-later
// tests/guest_mem_test.cpp -- the guest's page table and slab table (bbx_guest_mem).
//
// What a wrong answer here costs: a shader that reads a page it has no business
// in is supposed to hit the guard page, and if the table is off by one it
// instead reads the title's memory and the corruption shows up minutes later in
// a level nobody connected to it. The tests therefore check the tables twice:
// once through the builder's own accessors, and once by repeating the *shader's*
// arithmetic (hlsl.cpp console_memory_prelude: l1[min(hi, 4095)] -> an 8-byte
// entry index, (l2_base + ((lo >> 16) & 0xffff)) * 8) over the serialized bytes.
// A builder that agrees with itself but not with the shader is the bug this file
// exists to catch.

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "harness.h"
#include "host/d3d12/bbx_guest_mem.h"
#include "host/d3d12/bbx_guest_root.h"

using namespace bbx::d3d12;

namespace {

std::uint32_t U32At(const std::vector<std::uint8_t>& bytes, std::uint64_t at) {
    std::uint32_t v = 0;
    std::memcpy(&v, bytes.data() + at, 4);
    return v;
}

// The shader's walk, over the page table's bytes, exactly as HLSL spells it:
//   l2_base = g_page_table.Load(min(va_hi, kL1Entries - 1) * 4)
//   slot    = g_page_table.Load2((l2_base + ((va_lo >> 16) & 0xffff)) * 8)
GuestSlot ShaderWalk(const std::vector<std::uint8_t>& table, std::uint64_t va) {
    const std::uint32_t lo = static_cast<std::uint32_t>(va);
    const std::uint32_t hi = static_cast<std::uint32_t>(va >> 32);
    const std::uint32_t l1_at = (hi < kPageL1Entries ? hi : kPageL1Entries - 1) * 4;
    const std::uint32_t l2_base = U32At(table, l1_at);
    const std::uint32_t entry = (l2_base + ((lo >> kPageShift) & (kPageL2Entries - 1))) * 8;
    return GuestSlot{U32At(table, entry), U32At(table, entry + 4)};
}

}  // namespace

// An empty table reads the guard page everywhere: slab 0, offset 0, for every
// address a shader could name - including one past the last L1 entry, which the
// shader clamps to the last region rather than reading out of the buffer.
TEST(GuestMem_EmptyTableIsTheGuardPage) {
    const GuestPageTable table;
    const std::uint64_t probes[] = {0, 0x1000, 0x40000000ull, 0x100000000ull, 0xff00000000ull, 0xffffffffffffffffull};
    for (const std::uint64_t va : probes) {
        CHECK(table.SlotAt(va).guard());
        CHECK(!table.IsMapped(va));
    }
    CHECK_EQ(table.L2Tables(), 0u);
    CHECK_EQ(table.MappedBytes(), 0ull);

    const std::vector<std::uint8_t> bytes = table.Bytes();
    CHECK_EQ(static_cast<std::uint64_t>(bytes.size()), kPageL1Bytes + kPageL2Bytes);
    for (const std::uint64_t va : probes) CHECK(ShaderWalk(bytes, va).guard());
    // Every L1 dword points at the zero table, and every zero entry is the guard.
    for (std::uint32_t r = 0; r < kPageL1Entries; ++r) CHECK_EQ(U32At(bytes, std::uint64_t{r} * 4), static_cast<std::uint32_t>(kPageL1Bytes / 8));
    CHECK(ShaderWalk(bytes, 0xff00000000ull).guard());
}

// A mapped page reads back where it was put, and the page next to it does not:
// the guard is what an unmapped page means.
TEST(GuestMem_MapOnePage) {
    GuestPageTable table;
    CHECK(table.MapRange(kPageBytes, kPageBytes, 3, 4 * kPageBytes));
    CHECK_EQ(table.SlotAt(kPageBytes).slab, 3u);
    CHECK_EQ(table.SlotAt(kPageBytes).offset, 4 * kPageBytes);
    CHECK(table.IsMapped(kPageBytes));
    CHECK(table.SlotAt(0x0000).guard());
    CHECK(table.SlotAt(2 * kPageBytes).guard());
    CHECK_EQ(table.MappedBytes(), kPageBytes);

    const std::vector<std::uint8_t> bytes = table.Bytes();
    CHECK(ShaderWalk(bytes, kPageBytes) == (GuestSlot{3, 4 * kPageBytes}));
    CHECK(ShaderWalk(bytes, 0x0000).guard());
    // The L1's dword for the region names the table's first entry: a dword index
    // that the shader turns into a byte offset by multiplying by 8.
    CHECK_EQ(U32At(bytes, 0), static_cast<std::uint32_t>(kPageL1Bytes / 8 + kPageL2Bytes / 8));
}

// A range has to stay inside one 4 GiB region: the shader's VA is two dwords,
// so a range that crosses means the second half would be read through the first
// region's table.
TEST(GuestMem_RangeMayNotCrossFourGiB) {
    GuestPageTable table;
    CHECK(!table.MapRange(0xffff0000ull, 0x20000, 1, 0));
    CHECK(table.MapRange(0xffff0000ull, 0x10000, 1, 0));
    CHECK(table.SlotAt(0xffff0000ull).slab == 1u);
    CHECK_EQ(table.SlotAt(0xffff0000ull).offset, 0u);
}

// The slab is bounded, slab 0 is the guard's and never data, and a page maps
// once: each of those is a refusal, not a clamp.
TEST(GuestMem_Refusals) {
    GuestPageTable table;
    CHECK(!table.MapRange(0, kGuestSlabBytes + kPageBytes, 1, 0));  // past the slab
    CHECK(!table.MapRange(0, kPageBytes, 1, kGuestSlabBytes));      // offset at the end
    CHECK(!table.MapRange(0, kPageBytes, kGuestSlabCount, 0));      // no such slab
    CHECK(!table.MapRange(0, kPageBytes, kGuestGuardSlab, 0));      // the guard page's own slab
    CHECK(!table.MapRange(1, kPageBytes, 1, 0));                    // not page aligned
    CHECK(!table.MapRange(0, 4, 1, 0));                             // a partial page
    CHECK(table.MapRange(0, 2 * kPageBytes, 1, 0));                 // 0x0 and 0x10000
    CHECK(!table.MapRange(0x10000, kPageBytes, 2, 0));              // already mapped
    CHECK(table.SlotAt(0x20000).guard());
}

// The alias is the same memory, not a copy: both addresses read the same slab and
// offset, so a write through either is seen through the other.
TEST(GuestMem_GpuAliasMirrorsTheSamePages) {
    GuestPageTable table;
    CHECK(table.MapRange(0, 4 * kPageBytes, 2, 0x10000));
    CHECK(table.MapAlias(kGuestGpuAliasBase, 0, 4 * kPageBytes));
    for (std::uint64_t at = 0; at < 4 * kPageBytes; at += kPageBytes) {
        CHECK(table.SlotAt(kGuestGpuAliasBase + at) == table.SlotAt(at));
        CHECK(!table.SlotAt(kGuestGpuAliasBase + at).guard());
    }
    // ... and a range whose source is unmapped has nothing to mirror.
    CHECK(!table.MapAlias(kGuestGpuAliasBase + 0x100000, 0x100000, kPageBytes));
    // ... and the alias may not cross 4 GiB either.
    CHECK(!table.MapAlias(kL1RegionBytes - kPageBytes, 0, 2 * kPageBytes));
}

// The boot's own plan: 5 GiB of RAM in slabs 1..21, the alias over its first
// 4 GiB, the guard page reserved, and every probe -- including the last page of
// RAM and the last page of the alias -- reading a real slot through the shader's
// arithmetic.
TEST(GuestMem_PlanFiBvGiB) {
    const GuestPlan plan = PlanGuestMemory();
    CHECK(plan.ok());
    CHECK_MSG(plan.refused.empty(), plan.refused);
    CHECK_EQ(plan.slabs_resident, 161u);
    CHECK_EQ(plan.windows.size(), 3u);  // RAM below 4 GiB, RAM above, the alias
    CHECK_EQ(plan.table.MappedBytes(), 5ull * (1ull << 30) + 4ull * (1ull << 30));

    const std::vector<std::uint8_t> bytes = plan.table.Bytes();
    // The first page of RAM is slab 1, offset 0; 256 MiB in is slab 2's start;
    // the page at 4 GiB is the second region's first; 5 GiB - 64 KiB is the last
    // page of the 20th slab.
    CHECK(ShaderWalk(bytes, 0) == (GuestSlot{1, 0}));
    CHECK(ShaderWalk(bytes, kGuestSlabBytes) == (GuestSlot{2, 0}));
    CHECK(ShaderWalk(bytes, kL1RegionBytes) == (GuestSlot{129, 0}));  // page 65536: 1 + 65536/4096
    CHECK(ShaderWalk(bytes, (5ull << 30) - kPageBytes) == (GuestSlot{160, kGuestSlabBytes - kPageBytes}));
    // The alias reads the very same slots as RAM below 4 GiB.
    for (std::uint64_t at = 0; at < 4ull << 30; at += (64ull << 20)) {
        CHECK(ShaderWalk(bytes, kGuestGpuAliasBase + at) == ShaderWalk(bytes, at));
    }
    // Nothing is mapped past 5 GiB, and nothing between 5 GiB and the alias.
    CHECK(ShaderWalk(bytes, 5ull << 30).guard());
    CHECK(ShaderWalk(bytes, 0x1000000000ull).guard());
}

// The plan is bounded by the guest's own 5 GiB (hle/kernel.cpp's dmem size) and
// refuses a plan with nothing in it rather than map an empty table.
TEST(GuestMem_PlanStaysInsideTheSlabTable) {
    const GuestPlan capped = PlanGuestMemory(kGuestRamBytes * 2, kGuestGpuAliasBytes * 2);
    CHECK(capped.ok());
    CHECK_EQ(capped.table.MappedBytes(), 5ull * (1ull << 30) + 4ull * (1ull << 30));  // clamped, not refused
    CHECK(capped.slabs_resident <= kGuestSlabCount);
    const GuestPlan none = PlanGuestMemory(0, 0);
    CHECK(!none.ok());
    CHECK(none.refused.find("RAM") != std::string::npos);
}

TEST(GuestMem_PlanConsoleDmemAndAliasShareSlabs) {
    const GuestPlan plan = PlanConsoleGuestMemory();
    CHECK(plan.ok());
    CHECK_EQ(plan.slabs_resident, kGuestSlabCount);
    const std::vector<std::uint8_t> bytes = plan.table.Bytes();
    // Direct memory at 0x100000000..0x240000000 maps to slabs 1..20, and the GPU
    // alias at 0xff00000000..0x1000000000 mirrors the first 4 GiB (slabs 1..16).
    CHECK(ShaderWalk(bytes, 0x100000000ull) == (GuestSlot{1, 0}));
    CHECK(ShaderWalk(bytes, 0x142c00000ull) == ShaderWalk(bytes, kGuestGpuAliasBase + 0x42c00000ull));
    CHECK(ShaderWalk(bytes, 0x200000000ull) == (GuestSlot{129, 0}));
    CHECK(ShaderWalk(bytes, 0x23fff0000ull) == (GuestSlot{160, kGuestSlabBytes - kPageBytes}));
    // Low window [0, 2.75 GiB) maps to slabs 21..31.
    CHECK(ShaderWalk(bytes, 0x0ull) == (GuestSlot{161, 0}));
}

// host_gpu_mem_write's input: the range cut where it moves to another slab, with
// byte offsets inside the buffer's own coordinates. An unmapped page is not a
// write target, and neither is a run that would run off the end of a slab.
TEST(GuestMem_SlabRuns) {
    GuestPageTable table;
    CHECK(table.MapLinear(0, 2 * kGuestSlabBytes, 0));  // a whole slab, then the next
    std::vector<GuestRun> runs;
    CHECK(SlabRuns(table, 0, 16, &runs));
    CHECK_EQ(runs.size(), 1u);
    CHECK_EQ(runs[0].slab, kGuestFirstDataSlab);
    CHECK_EQ(runs[0].offset, 0u);
    CHECK_EQ(runs[0].bytes, 16u);

    // Across the 256 MiB line: two runs, the second in slab 2 at offset 0.
    CHECK(SlabRuns(table, kGuestSlabBytes - 8, 16, &runs));
    CHECK_EQ(runs.size(), 2u);
    CHECK_EQ(runs[0].slab, kGuestFirstDataSlab);
    CHECK_EQ(runs[0].offset, kGuestSlabBytes - 8);
    CHECK_EQ(runs[0].bytes, 8u);
    CHECK_EQ(runs[1].slab, kGuestFirstDataSlab + 1);
    CHECK_EQ(runs[1].offset, 0u);

    // A page boundary inside one slab is not a new run: the offsets are contiguous.
    CHECK(SlabRuns(table, kPageBytes - 4, 8, &runs));
    CHECK_EQ(runs.size(), 1u);
    CHECK_EQ(runs[0].offset, kPageBytes - 4);

    // Unmapped: refused, so nothing writes the guard page "successfully".
    CHECK(!SlabRuns(table, 2 * kGuestSlabBytes, 4, &runs));
    CHECK(!SlabRuns(table, 0, 0, &runs));
}

// The tables are a function of what is mapped, not of the order it was mapped in:
// two plans built in different orders serialize to the same bytes, or a boot's
// layout would move with its mapping history.
TEST(GuestMem_TableLayoutIsDeterministic) {
    GuestPageTable a;
    CHECK(a.MapRange(0, kPageBytes, 1, 0));
    CHECK(a.MapRange(kL1RegionBytes, kPageBytes, 2, 0));
    GuestPageTable b;
    CHECK(b.MapRange(kL1RegionBytes, kPageBytes, 2, 0));
    CHECK(b.MapRange(0, kPageBytes, 1, 0));
    CHECK(a.Bytes() == b.Bytes());
    CHECK_EQ(a.BufferBytes(), b.BufferBytes());
    CHECK_EQ(a.BufferBytes(), kPageL1Bytes + 3 * kPageL2Bytes);  // L1, the zero table, two regions
    CHECK_EQ(a.TableOffset(0), kPageL1Bytes + kPageL2Bytes);
    CHECK_EQ(a.TableOffset(1), kPageL1Bytes + 2 * kPageL2Bytes);
    CHECK_EQ(a.TableOffset(2), kPageL1Bytes);  // unmapped: the zero table
}

// ---- the guest root signature (bbx_guest_root) ------------------------------------

// The signature fits the console's 64 DWORDs, and it names the registers the
// baked shaders name: b0 space1 for StageParams, t0 and u0..u31 in space3.
TEST(GuestRoot_FitsAndNamesTheShadersRegisters) {
    const GuestRootLayout layout = GuestRoot(GuestStage::kCompute);
    CHECK(layout.Valid());
    CHECK(layout.Dwords() <= GuestRootLayout::kMaxDwords);
    // Two root descriptors' worth: a CBV (2) and three tables (3). The samplers
    // have a table of their own, which is D3D12's rule, not a packing choice.
    CHECK_EQ(layout.Dwords(), 5u);

    bool params_seen = false;
    for (const GuestRootParam& p : layout.params) {
        if (p.kind == GuestRootParamKind::kParamsCbv) params_seen = true;
    }
    CHECK(params_seen);

    GuestBindingSlot slot{};
    CHECK(GuestBinding(layout, GuestRangeKind::kSrv, kGuestPageTableRegister, kGuestSpace, &slot));
    CHECK(slot.param == GuestRootParamKind::kGuestMemory);
    CHECK_EQ(slot.offset, 0u);  // the page table is the table's first range
    CHECK(GuestBinding(layout, GuestRangeKind::kUav, kGuestSlabRegister + kGuestSlabCount - 1, kGuestSpace, &slot));
    CHECK(slot.param == GuestRootParamKind::kGuestMemory);
    CHECK_EQ(slot.offset, 1u + (kGuestSlabCount - 1));  // after the page table's one SRV

    // A guest shader's own resources live in the console's descriptor set, and
    // the page table is not reachable there: the two spaces must not overlap.
    CHECK(GuestBinding(layout, GuestRangeKind::kSrv, 0, kGuestParamsSpace, &slot));
    CHECK(slot.param == GuestRootParamKind::kStageResources);
    CHECK_EQ(slot.offset, kGuestCbvCount);  // after b1..b63
    CHECK(GuestBinding(layout, GuestRangeKind::kUav, 0, kGuestParamsSpace, &slot));
    CHECK_EQ(slot.offset, kGuestCbvCount + kGuestSrvCount);
    // Rule 1: a sampler is in its own table, so its offset is the sampler
    // table's, not the resources table's.
    CHECK(GuestBinding(layout, GuestRangeKind::kSampler, 3, kGuestParamsSpace, &slot));
    CHECK(slot.param == GuestRootParamKind::kStageSamplers);
    CHECK_EQ(slot.offset, 3u);
    // And b0 is the root CBV: a table that carried it would be a second view.
    CHECK(!GuestBinding(layout, GuestRangeKind::kCbv, 0, kGuestParamsSpace, &slot));
    CHECK(GuestBinding(layout, GuestRangeKind::kCbv, 1, kGuestParamsSpace, &slot));
    CHECK_EQ(slot.offset, 0u);
}

// The sampler heap is not the CBV/SRV/UAV heap (rule 1), and a table is all
// samplers or no samplers: a layout that mixed them must not validate.
TEST(GuestRoot_KeepsSamplersOutOfTheResourceTable) {
    const GuestRootLayout layout = GuestRoot(GuestStage::kCompute);
    CHECK(layout.Valid());
    for (const GuestRootParam& p : layout.params) {
        bool sampler = false, other = false;
        for (const GuestRange& r : p.ranges) {
            if (GuestRangeIsSampler(r.kind)) {
                sampler = true;
            } else {
                other = true;
            }
        }
        CHECK(!(sampler && other));
    }
    // A hand-built table that mixes them is refused by name.
    GuestRootLayout broken = layout;
    for (GuestRootParam& p : broken.params) {
        if (p.kind == GuestRootParamKind::kStageSamplers) {
            p.ranges.push_back(GuestRange{GuestRangeKind::kSrv, 0, 1, kGuestParamsSpace});
        }
    }
    CHECK(!broken.Valid());
}

// The graphics signature is the same ranges twice - once per stage - plus the
// shared guest memory: 4 + 4 + 1. Two stages' t0 are two resources, so a shared
// table would bind one to both.
TEST(GuestRoot_GivesEachGraphicsStageItsOwnTables) {
    const GuestRootLayout layout = GuestRoot(GuestStage::kGraphics);
    CHECK(layout.Valid());
    CHECK_EQ(layout.Dwords(), 9u);
    GuestBindingSlot vs{}, ps{};
    CHECK(GuestBinding(layout, GuestRangeKind::kSrv, 0, kGuestParamsSpace, &vs, GuestVisibility::kVertex));
    CHECK(GuestBinding(layout, GuestRangeKind::kSrv, 0, kGuestParamsSpace, &ps, GuestVisibility::kPixel));
    CHECK(vs.param_index != ps.param_index);
    // The pixel stage's lookup must not find the vertex stage's table.
    GuestBindingSlot only_ps{};
    CHECK(GuestBinding(layout, GuestRangeKind::kSrv, 0, kGuestParamsSpace, &only_ps, GuestVisibility::kPixel));
    CHECK(only_ps.param_index == ps.param_index);
    CHECK_EQ(only_ps.offset, kGuestCbvCount);
    // The compute signature has no vertex/pixel visibility at all: a VS binding
    // asked of it is refused rather than served by a table it does not have.
    const GuestRootLayout compute = GuestRoot(GuestStage::kCompute);
    GuestBindingSlot none{};
    CHECK(!GuestBinding(compute, GuestRangeKind::kSrv, 0, kGuestParamsSpace, &none, GuestVisibility::kVertex) ||
          none.param_index == 1u);
    CHECK(compute.Describe().find("compute") != std::string::npos);
}

// The arena's offsets are the descriptors' identities (rule 4): a copy moves a
// view from the CPU heap to the shader-visible one by keeping the same slot, so
// two bindings can never share one and the regions never overlap.
TEST(GuestRoot_HeapLayoutDoesNotOverlap) {
    using H = GuestHeapLayout;
    CHECK_EQ(H::kSpace3Count, (1u + kGuestSlabCount) * GuestTableVersions::kCount);
    CHECK_EQ(H::kSrvOffset, H::kCbvOffset + kGuestCbvCount);
    CHECK_EQ(H::kUavOffset, H::kSrvOffset + kGuestSrvCount);
    CHECK_EQ(H::kSpace1Count, H::kUavOffset + kGuestUavCount);
    CHECK_EQ(H::StageRegion(0), H::kSpace3Count);  // the first stage's region starts after space 3
    CHECK_EQ(H::StageRegion(1), H::StageRegion(0) + H::kSpace1Count);
    CHECK_EQ(H::StageRegion(2) + H::kSpace1Count, H::kCbvSrvUavDescriptors);

    GuestHeapSlot page{}, slab{}, srv{}, uav{}, cbv{}, sampler{};
    CHECK(GuestHeapSlotFor(GuestStage::kCompute, GuestRangeKind::kSrv, 0, kGuestSpace, &page));
    CHECK(!page.sampler);
    CHECK_EQ(page.index, H::kSpace3Base);
    CHECK(GuestHeapSlotFor(GuestStage::kCompute, GuestRangeKind::kUav, 31, kGuestSpace, &slab));
    CHECK_EQ(slab.index, H::kSpace3Base + 1u + 31u);
    CHECK(GuestHeapSlotFor(GuestStage::kCompute, GuestRangeKind::kSrv, 7, kGuestParamsSpace, &srv));
    CHECK_EQ(srv.index, H::kSrvOffset + 7u);
    CHECK(GuestHeapSlotFor(GuestStage::kCompute, GuestRangeKind::kUav, 7, kGuestParamsSpace, &uav));
    CHECK_EQ(uav.index, H::kUavOffset + 7u);
    CHECK(GuestHeapSlotFor(GuestStage::kCompute, GuestRangeKind::kCbv, 7, kGuestParamsSpace, &cbv));
    CHECK_EQ(cbv.index, H::kCbvOffset + 6u);  // b1 is the class's first slot
    CHECK(GuestHeapSlotFor(GuestStage::kCompute, GuestRangeKind::kSampler, 7, kGuestParamsSpace, &sampler));
    CHECK(sampler.sampler);
    CHECK_EQ(sampler.index, 7u);
    // Out of range in both directions: b0 is the root CBV, and the classes stop
    // where the shaders' registers do.
    CHECK(!GuestHeapSlotFor(GuestStage::kCompute, GuestRangeKind::kCbv, 0, kGuestParamsSpace, &cbv));
    CHECK(!GuestHeapSlotFor(GuestStage::kCompute, GuestRangeKind::kSrv, kGuestSrvCount, kGuestParamsSpace, &srv));
    CHECK(!GuestHeapSlotFor(GuestStage::kCompute, GuestRangeKind::kUav, kGuestSlabCount, kGuestSpace, &uav));
    CHECK(!GuestHeapSlotFor(GuestStage::kCompute, GuestRangeKind::kSampler, kGuestSamplerCount, kGuestParamsSpace,
                            &sampler));
}

// A binding outside every range is refused, not clamped: a stale descriptor read
// as a texture is a picture that is wrong in a way no log explains.
TEST(GuestRoot_RefusesABindingItDoesNotCarry) {
    const GuestRootLayout layout = GuestRoot(GuestStage::kCompute);
    GuestBindingSlot slot{};
    // gcn/translate.h assigns samplers at 48+, storage images at 80+, and
    // storage/constant buffers at 112..127; all must fit inside space 1.
    CHECK(GuestBinding(layout, GuestRangeKind::kSampler, 64, kGuestParamsSpace, &slot));
    CHECK(GuestBinding(layout, GuestRangeKind::kUav, 80, kGuestParamsSpace, &slot));
    CHECK(GuestBinding(layout, GuestRangeKind::kSrv, 112, kGuestParamsSpace, &slot));
    CHECK(GuestBinding(layout, GuestRangeKind::kUav, 112, kGuestParamsSpace, &slot));
    CHECK(!GuestBinding(layout, GuestRangeKind::kSrv, kGuestSrvCount, kGuestParamsSpace, &slot));
    CHECK(!GuestBinding(layout, GuestRangeKind::kUav, kGuestUavCount, kGuestParamsSpace, &slot));
    CHECK(!GuestBinding(layout, GuestRangeKind::kSampler, kGuestSamplerCount, kGuestParamsSpace, &slot));
    CHECK(!GuestBinding(layout, GuestRangeKind::kUav, kGuestSlabRegister, kGuestSpace + 1, &slot));
    CHECK(layout.Describe().find("space 3") != std::string::npos);
}

// ---- one range, one view ----------------------------------------------------
//
// A D3D12 buffer view names one resource, so a guest range a shader reads through
// one descriptor has to live in one slab, contiguous. These cases decide when a
// binding may be written at all; the wrong answer binds another buffer's bytes.

namespace {
constexpr std::uint64_t kWindowBase = 0;
}  // namespace

TEST(GuestMem_OnePageIsOneSlabRange) {
    GuestPageTable table;
    CHECK(table.MapLinear(kWindowBase, kPageBytes, 0));
    std::uint32_t slab = 0;
    std::uint64_t offset = 0;
    CHECK(table.ContiguousSlab(kWindowBase, 16, &slab, &offset));
    CHECK_EQ(slab, kGuestFirstDataSlab);
    CHECK_EQ(offset, 0ull);
}

TEST(GuestMem_APageMidRangeStartsAtItsOwnOffset) {
    GuestPageTable table;
    CHECK(table.MapLinear(kWindowBase, kPageBytes, 0));
    std::uint32_t slab = 0;
    std::uint64_t offset = 0;
    CHECK(table.ContiguousSlab(kWindowBase + 0x100, 0x200, &slab, &offset));
    CHECK_EQ(offset, 0x100ull);
}

TEST(GuestMem_AdjacentPagesInOneSlabAreOneRange) {
    GuestPageTable table;
    CHECK(table.MapLinear(kWindowBase, 4 * kPageBytes, 0));
    std::uint32_t slab = 0;
    std::uint64_t offset = 0;
    CHECK(table.ContiguousSlab(kWindowBase + kPageBytes, 2 * kPageBytes, &slab, &offset));
    CHECK_EQ(slab, kGuestFirstDataSlab);
    CHECK_EQ(offset, kPageBytes);
}

TEST(GuestMem_ARangeThatSpansTwoSlabsIsRefused) {
    // Two separate mappings: the second range starts a new slab.
    GuestPageTable table;
    CHECK(table.MapLinear(kWindowBase, kPageBytes, 0));
    CHECK(table.MapLinear(kWindowBase + kPageBytes, kPageBytes, kSlabPages));
    std::uint32_t slab = 0;
    std::uint64_t offset = 0;
    CHECK(!table.ContiguousSlab(kWindowBase, 2 * kPageBytes, &slab, &offset));
}

TEST(GuestMem_ARangeThatStraddlesPagesOutOfOrderIsRefused) {
    // The second VA maps the *first* slab's page 0 again: adjacent in the guest's
    // address space, not adjacent in the slab.
    GuestPageTable table;
    CHECK(table.MapRange(kWindowBase, kPageBytes, kGuestFirstDataSlab, 0));
    CHECK(table.MapRange(kWindowBase + kPageBytes, kPageBytes, kGuestFirstDataSlab, 0));
    std::uint32_t slab = 0;
    std::uint64_t offset = 0;
    CHECK(!table.ContiguousSlab(kWindowBase, 2 * kPageBytes, &slab, &offset));
}

TEST(GuestMem_UnmappedAndEmptyRangesAreRefused) {
    GuestPageTable table;
    CHECK(table.MapLinear(kWindowBase, kPageBytes, 0));
    std::uint32_t slab = 0;
    std::uint64_t offset = 0;
    CHECK(!table.ContiguousSlab(kWindowBase, 0, &slab, &offset));            // empty
    CHECK(!table.ContiguousSlab(kWindowBase + kPageBytes, 16, &slab, &offset));  // unmapped: the guard
    CHECK(!table.ContiguousSlab(kWindowBase + 2, 16, &slab, &offset));       // unaligned
}

TEST(GuestMem_ARangeThatRunsPastTheSlabIsRefused) {
    GuestPageTable table;
    CHECK(table.MapLinear(kWindowBase, kPageBytes, kSlabPages - 1));  // the last page of a slab
    std::uint32_t slab = 0;
    std::uint64_t offset = 0;
    CHECK(table.ContiguousSlab(kWindowBase, 16, &slab, &offset));  // fits
    CHECK(!table.ContiguousSlab(kWindowBase, kPageBytes + 16, &slab, &offset));
}

TEST(GuestMem_MapRefusesWrappedSlabOffsetsWithoutChangingTable) {
    GuestPageTable table;
    const auto before = table.Bytes();
    CHECK(!table.MapRange(0, 2 * kPageBytes, 1, 0xffffffffffff0000ull));
    CHECK(!table.MapRange(0, kPageBytes, 1, kGuestSlabBytes));
    CHECK(!table.MapLinear(0, 2 * kPageBytes, ~0ull));
    CHECK(!table.MapLinear(0, kPageBytes, kGuestAddressableBytes / kPageBytes));
    CHECK(table.Bytes() == before);
    CHECK_EQ(table.MappedBytes(), 0ull);
}

TEST(GuestMem_OutOfCoverageAddressesNeverAliasLastRegion) {
    GuestPageTable table;
    const std::uint64_t last_region = kGuestTableVaBytes - kL1RegionBytes;
    CHECK(table.MapRange(last_region, kPageBytes, 1, 0));
    CHECK(table.SlotAt(kGuestTableVaBytes).guard());
    CHECK(table.SlotAt(kGuestTableVaBytes + last_region).guard());
    const auto before = table.Bytes();
    CHECK(!table.MapRange(kGuestTableVaBytes, kPageBytes, 2, 0));
    CHECK(!table.MapLinear(kGuestTableVaBytes, kPageBytes, 0));
    CHECK(!table.MapAlias(kGuestTableVaBytes, last_region, kPageBytes));
    CHECK(!table.MapAlias(0, kGuestTableVaBytes, kPageBytes));
    CHECK(table.Bytes() == before);
}

TEST(GuestMem_WrappedVirtualRangesAreRejectedAtomically) {
    GuestPageTable table;
    const auto before = table.Bytes();
    CHECK(!table.MapRange(0xffffffffffff0000ull, 2 * kPageBytes, 1, 0));
    CHECK(!table.MapLinear(0xffffffffffff0000ull, 2 * kPageBytes, 0));
    CHECK(!table.MapAlias(0, 0xffffffffffff0000ull, 2 * kPageBytes));
    CHECK(!table.MapAlias(0xffffffffffff0000ull, 0, 2 * kPageBytes));
    CHECK(table.Bytes() == before);
    std::vector<GuestRun> runs{{1, 0, 4}};
    CHECK(!SlabRuns(table, 0xfffffffffffffffcul, 8, &runs));
    CHECK(runs.empty());
    CHECK(!SlabRuns(table, 0, 4, nullptr));
}

TEST(GuestMem_LastCoveredPageStillMapsAndMirrors) {
    GuestPageTable table;
    const std::uint64_t last_page = kGuestTableVaBytes - kPageBytes;
    CHECK(table.MapRange(last_page, kPageBytes, kGuestSlabCount - 1, kGuestSlabBytes - kPageBytes));
    CHECK(table.MapAlias(0, last_page, kPageBytes));
    CHECK(table.SlotAt(0) == table.SlotAt(last_page));
    CHECK(ShaderWalk(table.Bytes(), last_page) == table.SlotAt(last_page));
    std::vector<GuestRun> runs;
    CHECK(SlabRuns(table, last_page, kPageBytes, &runs));
    CHECK_EQ(runs.size(), 1u);
    CHECK(!SlabRuns(table, last_page, kPageBytes + 1, &runs));
    std::uint32_t slab = 0;
    std::uint64_t offset = 0;
    CHECK(table.ContiguousSlab(last_page, kPageBytes, &slab, &offset));
    CHECK(!table.ContiguousSlab(last_page, kPageBytes + 1, &slab, &offset));
}

// The allocation callback is also the production CreateCommittedResource seam:
// it receives 32 MiB, not a 256 MiB logical resource with smaller bookkeeping.
TEST(GuestMem_CompactSparseFourGiBActualRequests) {
    Budget budget;
    BudgetAccount account(budget, Owner::kGuest);
    const auto plan = PlanConsoleGuestMemory();
    std::array<bool, kGuestSlabCount> resident{};
    std::uint64_t allocated = 0;
    std::uint32_t allocations = 0;
    for (std::uint64_t region = 0; region < 16; ++region) {
        // Both ends and interior offsets of the old 256 MiB windows.
        const auto physical = (region << 28) + ((region * 7919 % 4096) << 16);
        const auto slot = plan.table.SlotAt(0x100000000ull + physical);
        CHECK(slot == plan.table.SlotAt(kGuestGpuAliasBase + physical));
        for (auto alias : std::array<std::uint64_t, 2>{0x100000000ull + physical, kGuestGpuAliasBase + physical}) {
            const auto slab = plan.table.SlotAt(alias).slab;
            if (resident[slab]) continue;
            CHECK(CommitGuestSlab(slab, kGuestSlabBytes, account, [&](std::uint64_t bytes) {
                CHECK_EQ(bytes, 32ull << 20); allocated += bytes; ++allocations; return true;
            }));
            resident[slab] = true;
        }
    }
    CHECK_EQ(allocations, 16u); // aliases never duplicate the resource
    CHECK_EQ(allocated, 512ull << 20);
    CHECK_EQ(account.bytes(), allocated);
    const auto old = 16ull * (256ull << 20);
    CHECK_EQ(old / allocated, 8u);
    // Retain all other planned owners and the OS reserve: sparse backing fits
    // where the old 4 GiB commitment plus those owners exceeded Series S mode.
    const auto other = kGameModeLimit - budget.cap(Owner::kGuest);
    CHECK(allocated + other <= 5120ull << 20);
    CHECK(old + other > 5120ull << 20);
}

TEST(GuestMem_CompactBudgetRefusesBeforeDriverAndRollsBack) {
    Budget budget;
    BudgetAccount account(budget, Owner::kGuest);
    std::uint32_t calls = 0;
    auto allocate = [&](std::uint64_t bytes) { ++calls; return bytes == (32ull << 20); };
    const auto max = budget.cap(Owner::kGuest) / kGuestSlabBytes;
    for (std::uint32_t i = 1; i <= max; ++i) CHECK(CommitGuestSlab(i, kGuestSlabBytes, account, allocate));
    CHECK(!CommitGuestSlab(static_cast<std::uint32_t>(max + 1), kGuestSlabBytes, account, allocate));
    CHECK_EQ(calls, max);
    CHECK_EQ(account.bytes(), budget.cap(Owner::kGuest));
    account.Reset();
    account.Bind(budget, Owner::kGuest);
    CHECK(!CommitGuestSlab(1, kGuestSlabBytes, account, [](auto) { return false; }));
    CHECK_EQ(account.bytes(), 0u);
    CHECK_EQ(budget.used_by(Owner::kGuest), 0u);
    CHECK(!CommitGuestSlab(0, kGuestSlabBytes, account, allocate));
    CHECK(!CommitGuestSlab(kGuestSlabCount, kGuestSlabBytes, account, allocate));
    CHECK(!CommitGuestSlab(1, kFenceDeviceRemoved, account, allocate));
    CHECK(!CommitGuestSlab(1, kPageBytes, account, allocate));
    CHECK_EQ(calls, max);
    // Driver allocation footprint, not payload width, is what the cap sees.
    CHECK(CommitGuestSlab(1, kGuestSlabBytes + kPageBytes, account, allocate));
    CHECK_EQ(account.bytes(), kGuestSlabBytes + kPageBytes);
}

TEST(GuestMem_VersionedTablePinsRecordedAndSubmittedReaders) {
    GuestTableVersions versions;
    versions.Reference();
    CHECK_EQ(versions.Writable(0, false), 1u);
    // Old table cannot be overwritten while a command list is only recorded.
    versions.Publish(1);
    versions.Reference();
    versions.Submitted(7);
    CHECK_EQ(versions.Writable(6, false), 2u);
    CHECK_EQ(versions.Writable(7, false), 1u);
    CHECK_EQ(versions.Writable(kFenceDeviceRemoved, false), GuestTableVersions::kUnavailable);
    CHECK_EQ(versions.Writable(99, true), GuestTableVersions::kUnavailable);
    CHECK_EQ(versions.LastFence(), 7u);
}

TEST(GuestMem_VersionExhaustionRequiresProvenFenceCompletion) {
    GuestTableVersions versions;
    for (std::uint32_t i = 0; i < GuestTableVersions::kCount; ++i) {
        CHECK_EQ(versions.Writable(0, false), i);
        versions.Publish(i);
        versions.Reference();
        versions.Submitted(i + 1);
    }
    CHECK_EQ(versions.Writable(0, false), GuestTableVersions::kUnavailable);
    CHECK_EQ(versions.Writable(1, false), 0u);
    versions.Publish(0);
    versions.Reference();
    CHECK_EQ(versions.Writable(1, false), GuestTableVersions::kUnavailable);
    versions.Submitted(9);
    CHECK_EQ(versions.Writable(2, false), 1u);
}

TEST(GuestMem_DeferredSlabTableDescriptorAndChargeRetirement) {
    Budget budget;
    struct Lifetime {
        BudgetAccount charge;
        std::shared_ptr<int> slab, page_table, descriptor;
    };
    auto slab = std::make_shared<int>(1), table = std::make_shared<int>(2), descriptor = std::make_shared<int>(3);
    std::weak_ptr<int> ws = slab, wt = table, wd = descriptor;
    BudgetAccount account(budget, Owner::kGuest);
    CHECK(account.Acquire(kGuestSlabBytes));
    FenceRetirement<Lifetime> retired;
    retired.Retire(12, Lifetime{std::move(account), std::move(slab), std::move(table), std::move(descriptor)});
    CHECK_EQ(retired.Collect(11), 0u);
    CHECK(!ws.expired() && !wt.expired() && !wd.expired());
    CHECK_EQ(budget.used_by(Owner::kGuest), kGuestSlabBytes);
    CHECK_EQ(retired.Collect(kFenceDeviceRemoved), 0u);
    CHECK_EQ(retired.Collect(999, true), 0u);
    CHECK_EQ(budget.used_by(Owner::kGuest), kGuestSlabBytes);
    CHECK_EQ(retired.Collect(12), 1u);
    CHECK(ws.expired() && wt.expired() && wd.expired());
    CHECK_EQ(budget.used_by(Owner::kGuest), 0u);
    CHECK(retired.empty());
}

TEST(GuestMem_DeferredRetirementHandlesOutOfOrderFences) {
    FenceRetirement<std::shared_ptr<int>> retired;
    auto late = std::make_shared<int>(1), early = std::make_shared<int>(2);
    std::weak_ptr<int> wl = late, we = early;
    retired.Retire(20, std::move(late));
    retired.Retire(3, std::move(early));
    CHECK_EQ(retired.Collect(3), 1u);
    CHECK(we.expired() && !wl.expired());
    CHECK_EQ(retired.Collect(19), 0u);
    CHECK_EQ(retired.Collect(20), 1u);
    CHECK(wl.expired());
}

TEST(GuestMem_DescriptorRegionCannotRecreateBeforeRetirement) {
    struct Region { std::uint32_t base, count; std::shared_ptr<int> heap; };
    FenceRetirement<Region> retired;
    retired.Retire(17, Region{4, 2000, std::make_shared<int>(7)});
    const auto conflicts = [&](std::uint32_t base, std::uint32_t count) {
        return retired.Any([&](const auto& r) { return DescriptorRegionsOverlap(base, count, r.base, r.count); });
    };
    CHECK(conflicts(4, 2000));
    CHECK(conflicts(2003, 1));
    CHECK(!conflicts(2004, 191));
    CHECK(!conflicts(4, 0));
    CHECK_EQ(retired.Collect(kFenceDeviceRemoved), 0u);
    CHECK(conflicts(4, 2000));
    CHECK_EQ(retired.Collect(16), 0u);
    CHECK(conflicts(4, 2000));
    CHECK_EQ(retired.Collect(17), 1u);
    CHECK(!conflicts(4, 2000));
    CHECK(DescriptorRegionsOverlap(~0u - 8, 16, ~0u, 1));
    CHECK_EQ(kGuestBufferHeaderOffset, 512u);
    CHECK_EQ(kStageParamsBytes, 768u);
    CHECK_EQ(kGuestBufferHeaderOffset % kGuestBufferHeaderBytes, 0u);
}
