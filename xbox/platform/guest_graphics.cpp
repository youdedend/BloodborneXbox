// SPDX-License-Identifier: GPL-3.0-or-later
// Native Xbox D3D12 graphics draw executor (Slice 5B-2b).
//
// Translates decoded Bloodborne draw calls (`DrawIdentity` + `GpuDraw`) into
// native Xbox Series D3D12 graphics commands backed by pre-baked vs_6_4 and
// ps_6_4 DXIL shaders:
//
//   1. Exact bake-identical VS/PS cache key matching: when the guest creates a
//      shader from a Sony Shdr container (`NoteShaderCreated`), we run the
//      exact same `ReadConsoleContainerStage` + `shader_patch_apply` +
//      `gcn::decode` + `gcn::translate` + `predict_image_dims` +
//      `ConsolePsInputMap` + `ConsoleStageKeyOf` pipeline as `bbx_bake_cache`,
//      caching the key by patched program hash. If a draw references a program
//      never seen through `NoteShaderCreated`, a register-derived fallback key
//      is computed so standalone draws can still hit the cache.
//   2. Guard-G4-compliant graphics PSO caching: builds `D3D12_GRAPHICS_PIPELINE_STATE_DESC`
//      from `DrawIdentity`'s decoded blend, depth/stencil, rasterizer, MRT
//      formats (preserving slot gaps with DXGI_FORMAT_UNKNOWN), DSV format,
//      topology class, and VS input layout (`IN0..IN15` matching `gcn/hlsl.cpp`),
//      keyed by 128-bit `GraphicsPsoKey` in a budget-bounded `PsoCache` with
//      fence-gated deferred release (no pipeline library object).
//   3. Native 2D RTV/DSV pools: allocates bounded `DEFAULT`-heap render target
//      and depth-stencil textures tracked in `Device::Memory()` under
//      `Owner::kHeaps` with private non-shader-visible RTV/DSV heaps and
//      fence-deferred reclamation on eviction.
//   4. Space-1 `u#`/`t#` resource binding & index/indirect staging: resolves
//      VS and PS space-1 plans from `bbx_shaders.paths`, snapshots read-only
//      `t#` slices into `GuestCompute`'s GPU SRV snapshot ring, stages indexed
//      and indirect draw buffers cleanly so space-3 guest slabs never alias
//      between `UNORDERED_ACCESS` and `INDEX_BUFFER`/`INDIRECT_ARGUMENT`/SRV,
//      and submits using a fence-tracked command allocator pool.
#include "xbox/platform/guest_graphics.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <array>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "gcn/container.h"
#include "gcn/isa.h"
#include "gcn/translate.h"
#include "hle/modules.h"
#include "host/shader_patch.h"
#include "src/host/core/bbx_self.h"
#include "src/host/d3d12/bbx_cache.h"
#include "src/host/d3d12/bbx_descriptors.h"
#include "src/host/d3d12/bbx_format.h"
#include "src/host/d3d12/bbx_guest_binding.h"
#include "src/host/d3d12/bbx_guest_path.h"
#include "src/host/d3d12/bbx_guest_root.h"
#include "src/host/d3d12/bbx_path_table.h"
#include "src/host/d3d12/bbx_psocache.h"
#include "src/host/d3d12/bbx_shader_bake.h"
#include "src/host/d3d12/bbx_shader_cache.h"
#include "src/host/d3d12/device.h"
#include "src/host/d3d12/pipeline.h"
#include "xbox/platform/guest_compute.h"
#include "xbox/platform/host_fs.h"
#include "xbox/platform/hostfs_extra.h"
#include "xbox/platform/log.h"

#if defined(BBX_HAVE_ZLIB)
#include <zlib.h>
#endif

namespace bbx::platform {
namespace {

using bbx::d3d12::ComPtr;
using bbx::d3d12::GpuHealthName;
using bbx::d3d12::GpuHealthSample;
using bbx::d3d12::ConsoleContainerStage;
using bbx::d3d12::ConsoleStageKey;
using bbx::d3d12::DrawBlendFactor;
using bbx::d3d12::DrawBlendOp;
using bbx::d3d12::DrawCompareOp;
using bbx::d3d12::DrawIdentity;
using bbx::d3d12::DrawStencilFace;
using bbx::d3d12::DrawStencilOp;
using bbx::d3d12::DrawTarget;
using bbx::d3d12::DrawTopology;
using bbx::d3d12::DrawTopologyInfo;
using bbx::d3d12::DrawTopologyType;
using bbx::d3d12::GuestHeapLayout;
using bbx::d3d12::GuestStage;
using bbx::d3d12::PsoKey;
using bbx::d3d12::Stage;

struct ImagePlan {
    std::uint32_t binding = 0;
    bbx::d3d12::PathPlan path{};
    bool storage = false;
    bool r128 = false;
    bool arrayed = false;
    bool cube = false;
    std::uint32_t dim = 1;
    std::uint32_t kind = 0;
};

struct FetchElement {
    std::uint8_t slot = 0;
    std::uint8_t vdata = 0;
    std::uint8_t count = 0;
    std::uint32_t byte_offset = 0;
};

struct FetchProgram {
    std::vector<std::uint32_t> words;
    std::uint64_t hash = 0;
};

struct ExtractedProgram {
    std::vector<std::uint32_t> words;
    std::string name;
    std::uint64_t hash = 0;
    int fetch_sgpr = -2;  // -2 unknown, -1 none
};

struct NotedShader {
    int stage = 0;
    std::uint64_t key = 0;
    std::uint32_t element_count = 0;
    bool formats_from_params = false;
    std::uint16_t cb_ranged_mask = 0;
    std::uint16_t cb_indexed_mask = 0;
    std::array<std::uint8_t, 16> elem_vdata{};
    std::array<std::uint8_t, 16> elem_comps{};
    std::vector<ImagePlan> images;
};

void BuildBufferMasks(const gcn::TranslateResult& tr, std::uint16_t* out_ranged, std::uint16_t* out_indexed) {
    std::uint16_t ranged = 0;
    std::uint16_t indexed = 0;
    for (std::size_t i = 0; i < tr.buffers.size() && i < 16; ++i) {
        if (tr.buffers[i].ranged) ranged = static_cast<std::uint16_t>(ranged | (1u << i));
        if (tr.buffers[i].indexed) indexed = static_cast<std::uint16_t>(indexed | (1u << i));
    }
    *out_ranged = ranged;
    *out_indexed = indexed;
}

int FindFetchUserSgpr(const gcn::Program& vs) {
    for (const gcn::Inst& in : vs.insts) {
        if (in.enc == gcn::Enc::SOP1 && in.op == 33) {  // s_swappc_b64
            return in.src0 < 16 ? static_cast<int>(in.src0) : -1;
        }
    }
    return -1;
}

std::vector<ImagePlan> BuildImagePlans(const gcn::TranslateResult& tr) {
    std::vector<ImagePlan> out;
    out.reserve(tr.images.size());
    for (const gcn::ImageBinding& b : tr.images) {
        ImagePlan p{};
        p.binding = b.binding;
        p.path.user_sgpr = b.path.user_sgpr;
        p.path.final_offset_dw = b.path.final_offset_dw;
        p.path.final_vsharp = b.path.final_vsharp;
        p.path.immediate = b.path.immediate;
        for (const gcn::ResourceStep& s : b.path.loads) {
            p.path.loads.push_back(bbx::d3d12::PathStep{s.offset_dw, s.vsharp});
        }
        p.storage = b.storage;
        p.r128 = b.r128;
        p.arrayed = b.arrayed;
        p.cube = b.cube;
        p.dim = b.dim;
        p.kind = b.kind;
        out.push_back(std::move(p));
    }
    return out;
}

bool ExtractFetchProgram(std::uint64_t va, FetchProgram* out) {
    if (va == 0 || !hle_kernel_va_mapped(va, 4)) return false;
    const auto* p = reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(va));
    std::size_t limit = 0;
    while (limit < 4096 && hle_kernel_va_mapped(va + limit * 4, 4)) limit += 256;
    while (limit > 0 && !hle_kernel_va_mapped(va, limit * 4)) --limit;
    if (limit == 0) return false;
    gcn::Inst in{};
    for (std::size_t i = 0; i < limit && gcn::decode_one(p, limit, i, in); i += in.size) {
        if (in.enc == gcn::Enc::SOP1 && in.op == 32) {  // s_setpc_b64
            out->words.assign(p, p + i + in.size);
            out->hash = bbx::Fnv1a64(std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t*>(out->words.data()),
                out->words.size() * sizeof(std::uint32_t)));
            return true;
        }
        if (in.enc == gcn::Enc::SOPP && in.op == 1) break;  // s_endpgm
    }
    return false;
}

bool ParseFetchElements(const std::vector<std::uint32_t>& words, std::uint32_t table_ud,
                        std::vector<FetchElement>* out) {
    out->clear();
    const gcn::Program p = gcn::decode(words.data(), words.size());
    if (!p.errors.empty()) return false;
    std::array<std::int16_t, 108> record_at{};
    record_at.fill(-1);
    bool returned = false;
    for (const gcn::Inst& in : p.insts) {
        if (returned) return false;
        const char* name = gcn::mnemonic(in);
        if (in.enc == gcn::Enc::SMRD && std::strcmp(name, "s_load_dwordx4") == 0) {
            const std::uint32_t dwords =
                in.imm_flag ? static_cast<std::uint32_t>(in.imm) : (in.has_literal ? in.literal : ~0u);
            if (in.src0 != table_ud || dwords == ~0u || (dwords % 4) != 0 || (dwords / 4) >= 16 ||
                in.sdst + 4 > 104) {
                return false;
            }
            record_at[in.sdst] = static_cast<std::int16_t>(dwords / 4);
        } else if (std::strcmp(name, "s_waitcnt") == 0) {
            // Wait on SMRD loads.
        } else if (in.enc == gcn::Enc::MUBUF && in.op <= 3) {
            if (in.srsrc >= record_at.size() || record_at[in.srsrc] < 0 ||
                in.vaddr != 0 || !in.idxen || in.offen || in.addr64 ||
                in.soffset < 128 || in.soffset > 192) {
                return false;
            }
            out->push_back(FetchElement{
                static_cast<std::uint8_t>(record_at[in.srsrc]),
                static_cast<std::uint8_t>(in.vdata),
                static_cast<std::uint8_t>(in.op + 1),
                static_cast<std::uint32_t>(in.offset12) + (in.soffset - 128u),
            });
        } else if (in.enc == gcn::Enc::SOP1 && in.op == 32) {
            returned = true;
        } else {
            return false;
        }
    }
    return returned && !out->empty() && out->size() <= 16;
}

bool VertexTableFromMemory(const std::vector<std::uint32_t>& fetch_words, const std::uint32_t vs_user[16],
                           std::uint8_t* out_ud, std::uint16_t* out_valid,
                           std::uint32_t out_rec[16][4]) {
    const gcn::Program p = gcn::decode(fetch_words.data(), fetch_words.size());
    if (!p.errors.empty()) return false;
    int ud = -1;
    std::uint16_t slots = 0;
    for (const gcn::Inst& in : p.insts) {
        if (in.enc != gcn::Enc::SMRD || std::strcmp(gcn::mnemonic(in), "s_load_dwordx4") != 0) continue;
        const std::uint32_t dwords =
            in.imm_flag ? static_cast<std::uint32_t>(in.imm) : (in.has_literal ? in.literal : ~0u);
        if (in.src0 >= 15 || (ud >= 0 && ud != static_cast<int>(in.src0)) ||
            dwords == ~0u || (dwords % 4) != 0 || (dwords / 4) >= 16) {
            return false;
        }
        ud = static_cast<int>(in.src0);
        slots |= static_cast<std::uint16_t>(1u << (dwords / 4));
    }
    if (ud < 0 || slots == 0) return false;
    const std::uint64_t table =
        (static_cast<std::uint64_t>(vs_user[ud]) | (static_cast<std::uint64_t>(vs_user[ud + 1]) << 32)) &
        ((1ull << 48) - 1ull);
    if (table == 0) return false;
    *out_ud = static_cast<std::uint8_t>(ud);
    *out_valid = 0;
    for (std::uint32_t slot = 0; slot < 16; ++slot) {
        if (((slots >> slot) & 1u) == 0) continue;
        const std::uint64_t at = table + 16ull * slot;
        if (!hle_kernel_va_mapped(at, 16)) return false;
        std::memcpy(out_rec[slot], reinterpret_cast<const void*>(static_cast<std::uintptr_t>(at)), 16);
        *out_valid |= static_cast<std::uint16_t>(1u << slot);
    }
    return true;
}

const std::uint8_t* GxObjectRecord(const GxStageRecords& st, std::uint32_t type, std::uint32_t slot) {
    switch (type) {
    case 0x0: case 0x1: case 0xd: case 0xe: case 0x8:
        return (slot < 64 && ((st.obj_tex_set >> slot) & 1ull) != 0)
                   ? (st.obj_tex + static_cast<std::size_t>(slot) * 32)
                   : nullptr;
    case 0x2: case 0x3: case 0xf: case 0x10: case 0x9:
        return (slot < 16 && ((st.obj_smp_set >> slot) & 1u) != 0)
                   ? (st.obj_smp + static_cast<std::size_t>(slot) * 32)
                   : nullptr;
    case 0x4: case 0x11: case 0xa:
        return (slot < 16 && (((st.obj_smp_set | st.obj_smp_default) >> slot) & 1u) != 0)
                   ? (st.obj_smp + static_cast<std::size_t>(slot) * 32)
                   : nullptr;
    case 0x5: case 0x12: case 0xb:
        return (slot < 14 && ((st.obj_cb_set >> slot) & 1u) != 0)
                   ? (st.obj_cb + static_cast<std::size_t>(slot) * 16)
                   : nullptr;
    default:
        return nullptr;
    }
}

void ApplyGxImmediateUserData(const GxStageRecords& st, std::uint32_t user[16]) {
    const std::uint32_t count = st.ndesc < 64u ? st.ndesc : 64u;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t d = st.desc[i];
        const std::uint32_t type = d & 0xffu;
        const std::uint32_t ud = (d >> 8) & 0xffu;
        const std::uint32_t slot = (d >> 16) & 0xffu;
        if (ud >= 16u) continue;
        if (type <= 0x5u) {
            const std::uint32_t n = (type == 0x1u || type == 0x3u) ? 8u : 4u;
            if (ud + n > 16u) continue;
            std::uint32_t w[8] = {};
            if (const std::uint8_t* rec = GxObjectRecord(st, type, slot)) {
                std::memcpy(w, rec, n * 4u);
            }
            std::memcpy(user + ud, w, n * 4u);
        } else if (type == 0x6u) {
            user[ud] = st.compute ? 0x00200020u : 0x20u;
        }
    }
}

bool ResolveGxRecord(const bbx::d3d12::PathPlan& path, const GxStageRecords& st, int ndw, std::uint32_t* out) {
    if (path.user_sgpr < 0 || ndw <= 0) return false;
    const auto find_desc = [&st](std::uint32_t ud) -> const std::uint32_t* {
        const std::uint32_t n = st.ndesc < 64u ? st.ndesc : 64u;
        for (std::uint32_t i = 0; i < n; ++i) {
            if (((st.desc[i] >> 8) & 0xffu) == ud) return &st.desc[i];
        }
        return nullptr;
    };
    const std::uint32_t* d = find_desc(static_cast<std::uint32_t>(path.user_sgpr));
    if (d == nullptr) return false;
    std::uint32_t type = *d & 0xffu;
    std::uint32_t slot = (*d >> 16) & 0xffu;
    if (path.immediate) {
        if ((type >= 0x8u && type <= 0xbu) || type >= 0x15u) return false;
    } else {
        if (!path.loads.empty() || path.final_vsharp || path.final_offset_dw < 0) return false;
        const std::uint32_t off = static_cast<std::uint32_t>(path.final_offset_dw);
        if ((type == 0x8u || type == 0x9u) && (off % 8u) == 0u) {
            slot = off / 8u;
        } else if ((type == 0xau || type == 0xbu) && (off % 4u) == 0u) {
            slot = off / 4u;
        } else if (type == 0x1au) {
            const std::uint32_t* e = find_desc(16u + off);
            if (e == nullptr) return false;
            type = *e & 0xffu;
            slot = (*e >> 16) & 0xffu;
        } else {
            return false;
        }
    }
    std::uint32_t dw = 0;
    switch (type) {
    case 0x0: case 0xd: case 0x2: case 0xf: case 0x4: case 0x11: case 0xa: case 0x5: case 0x12: case 0xb:
        dw = 4u;
        break;
    case 0x1: case 0xe: case 0x8: case 0x3: case 0x10: case 0x9:
        dw = 8u;
        break;
    default:
        return false;
    }
    if (static_cast<std::uint32_t>(ndw) > dw) return false;
    const std::uint8_t* rec = GxObjectRecord(st, type, slot);
    if (rec == nullptr) return false;
    std::memcpy(out, rec, static_cast<std::size_t>(ndw) * sizeof(std::uint32_t));
    return true;
}

UINT GcnSwizzleMapping(std::uint32_t dst_sel, bool rb_swap) {
    auto map_comp = [rb_swap](std::uint32_t sel, D3D12_SHADER_COMPONENT_MAPPING identity) -> D3D12_SHADER_COMPONENT_MAPPING {
        switch (sel & 7u) {
        case 0: return D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
        case 1: return D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1;
        case 4: return rb_swap ? D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2
                               : D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0;
        case 5: return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1;
        case 6: return rb_swap ? D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0
                               : D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2;
        case 7: return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3;
        default: return identity;
        }
    };
    const auto c0 = map_comp(dst_sel >> 0, rb_swap ? D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2
                                                   : D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0);
    const auto c1 = map_comp(dst_sel >> 3, D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1);
    const auto c2 = map_comp(dst_sel >> 6, rb_swap ? D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0
                                                   : D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2);
    const auto c3 = map_comp(dst_sel >> 9, D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3);
    return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(c0, c1, c2, c3);
}

std::uint64_t TSharpBase(const std::uint32_t w[8]) {
    const std::uint64_t full =
        (static_cast<std::uint64_t>(w[0]) | (static_cast<std::uint64_t>(w[1] & 0xffu) << 32)) << 8;
    if (full != 0 && hle_kernel_va_mapped(full, 16)) return full;
    const std::uint64_t low = static_cast<std::uint64_t>(w[0]) << 8;
    if (low != 0 && hle_kernel_va_mapped(low, 16)) return low;
    return full;
}

inline std::uint32_t ThinMicroIndex(std::uint32_t x, std::uint32_t y) {
    return (x & 1u) | ((y & 1u) << 1) | ((x & 2u) << 1) | ((y & 2u) << 2) | ((x & 4u) << 2) | ((y & 4u) << 3);
}

struct GcnMacroMode {
    std::uint32_t bank_height = 1;
    std::uint32_t aspect = 1;
    std::uint32_t banks = 8;
};

GcnMacroMode MacroModeFor(std::uint32_t esize) {
    const std::uint32_t split = std::min<std::uint32_t>(1024u, 64u * esize);
    switch (split / 64u) {
    case 1: return {4u, 4u, 16u};
    case 2: return {2u, 2u, 16u};
    case 4:
    case 8: return {1u, 2u, 16u};
    default: return {1u, 1u, 8u};
    }
}

std::size_t Tiled2dOffset(std::uint32_t x, std::uint32_t y, std::uint32_t pitch_e, std::uint32_t esize,
                          const GcnMacroMode& mm) {
    const std::uint32_t micro_bytes = 64u * esize;
    const std::uint32_t macro_pitch = 64u * mm.aspect;
    const std::uint32_t macro_height = 8u * mm.bank_height * mm.banks / mm.aspect;
    const std::size_t macro_bytes =
        static_cast<std::size_t>(micro_bytes) * (macro_pitch / 8u) * (macro_height / 8u);
    const std::uint32_t macros_per_row = std::max(1u, (pitch_e + macro_pitch - 1u) / macro_pitch);
    const std::size_t macro_offset =
        (static_cast<std::size_t>(y / macro_height) * macros_per_row + (x / macro_pitch)) * macro_bytes;
    const std::uint32_t tx = x >> 3;
    const std::uint32_t ty = y >> 3;
    const std::uint32_t x3 = tx & 1u, x4 = (tx >> 1) & 1u, x5 = (tx >> 2) & 1u;
    const std::uint32_t y3 = ty & 1u, y4 = (ty >> 1) & 1u, y5 = (ty >> 2) & 1u;
    const std::uint32_t pipe = (x4 ^ y3 ^ x5) | ((x3 ^ y4) << 1) | ((x5 ^ y5) << 2);
    const std::uint32_t bx = x >> 6;
    std::uint32_t bh_shift = 0;
    while ((1u << bh_shift) < mm.bank_height) ++bh_shift;
    const std::uint32_t by = y >> (3u + bh_shift);
    const std::uint32_t bx3 = bx & 1u, bx4 = (bx >> 1) & 1u, bx5 = (bx >> 2) & 1u, bx6 = (bx >> 3) & 1u;
    const std::uint32_t by3 = by & 1u, by4 = (by >> 1) & 1u, by5 = (by >> 2) & 1u, by6 = (by >> 3) & 1u;
    std::uint32_t bank = 0, bank_bits = 0;
    switch (mm.banks) {
    case 16: bank = (bx3 ^ by6) | ((bx4 ^ by5 ^ by6) << 1) | ((bx5 ^ by4) << 2) | ((bx6 ^ by3) << 3); bank_bits = 4; break;
    case 8:  bank = (bx3 ^ by5) | ((bx4 ^ by4 ^ by5) << 1) | ((bx5 ^ by3) << 2); bank_bits = 3; break;
    case 4:  bank = (bx3 ^ by4) | ((bx4 ^ by3 ^ by4) << 1); bank_bits = 2; break;
    default: bank = bx3 ^ by3; bank_bits = 1; break;
    }
    const std::size_t elem = static_cast<std::size_t>(ThinMicroIndex(x & 7u, y & 7u)) * esize +
                             static_cast<std::size_t>(ty & (mm.bank_height - 1u)) * micro_bytes;
    const std::size_t total = macro_offset + elem;
    const std::size_t low = total & 255u;
    const std::size_t high = (total >> 8) << (11u + bank_bits);
    return high | (static_cast<std::size_t>(bank) << 11) | (static_cast<std::size_t>(pipe) << 8) | low;
}

bool UntileTextureSlice(std::uint8_t* dst, std::uint32_t dst_row_pitch, const std::uint8_t* src,
                        std::size_t src_avail, std::uint32_t tiling, std::uint32_t width_e,
                        std::uint32_t height_e, std::uint32_t pitch_e, std::uint32_t esize) {
    if (width_e == 0 || height_e == 0 || esize == 0) return false;
    if (tiling == 8u || tiling == 9u) {
        const std::size_t row_bytes = static_cast<std::size_t>(width_e) * esize;
        for (std::uint32_t y = 0; y < height_e; ++y) {
            const std::size_t off = static_cast<std::size_t>(y) * pitch_e * esize;
            std::uint8_t* dst_row = dst + static_cast<std::size_t>(y) * dst_row_pitch;
            if (off + row_bytes > src_avail) {
                std::memset(dst_row, 0, row_bytes);
            } else {
                std::memcpy(dst_row, src + off, row_bytes);
            }
        }
        return true;
    }
    if (tiling == 13u || tiling == 5u || tiling == 0u) {
        const std::uint32_t tiles_per_row = (pitch_e + 7u) / 8u;
        const std::size_t tile_bytes = 64ull * esize;
        for (std::uint32_t y = 0; y < height_e; ++y) {
            std::uint8_t* dst_row = dst + static_cast<std::size_t>(y) * dst_row_pitch;
            for (std::uint32_t x = 0; x < width_e; ++x) {
                const std::size_t tile = static_cast<std::size_t>(y / 8u) * tiles_per_row + (x / 8u);
                const std::size_t off = tile * tile_bytes + static_cast<std::size_t>(ThinMicroIndex(x & 7u, y & 7u)) * esize;
                if (off + esize > src_avail) {
                    std::memset(dst_row + static_cast<std::size_t>(x) * esize, 0, esize);
                } else {
                    std::memcpy(dst_row + static_cast<std::size_t>(x) * esize, src + off, esize);
                }
            }
        }
        return true;
    }
    if (tiling == 14u || tiling == 10u || tiling == 2u || tiling == 3u || tiling == 4u || tiling == 16u) {
        const GcnMacroMode mm = MacroModeFor(esize);
        for (std::uint32_t y = 0; y < height_e; ++y) {
            std::uint8_t* dst_row = dst + static_cast<std::size_t>(y) * dst_row_pitch;
            for (std::uint32_t x = 0; x < width_e; ++x) {
                const std::size_t off = Tiled2dOffset(x, y, pitch_e, esize, mm);
                if (off + esize > src_avail) {
                    std::memset(dst_row + static_cast<std::size_t>(x) * esize, 0, esize);
                } else {
                    std::memcpy(dst_row + static_cast<std::size_t>(x) * esize, src + off, esize);
                }
            }
        }
        return true;
    }
    return false;
}

bool ExtractProgram(std::uint64_t code_va, ExtractedProgram* out) {
    if (code_va == 0 || !hle_kernel_va_mapped(code_va, 4)) return false;
    const auto* p = reinterpret_cast<const std::uint8_t*>(static_cast<std::uintptr_t>(code_va));
    std::size_t limit = 0;
    while (limit < (1u << 20) && hle_kernel_va_mapped(code_va + limit, 4096)) limit += 4096;
    if (limit == 0) return false;
    for (std::size_t i = 0; i + 28 <= limit; i += 4) {
        if (std::memcmp(p + i, "OrbShdr", 7) != 0) continue;
        std::uint32_t lenfield = 0;
        std::memcpy(&lenfield, p + i + 8, 4);
        const std::uint32_t length = lenfield >> 8;
        if (length == 0 || length > i || (length & 3) != 0) return false;
        out->words.resize(length / 4);
        std::memcpy(out->words.data(), p, length);
        std::uint32_t h0 = 0;
        std::memcpy(&h0, p + i + 16, 4);
        char name[32];
        std::snprintf(name, sizeof(name), "%08x", h0);
        out->name = name;
        shader_patch_apply(out->name, out->words);
        out->hash = bbx::Fnv1a64(std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(out->words.data()), out->words.size() * sizeof(std::uint32_t)));
        out->fetch_sgpr = FindFetchUserSgpr(gcn::decode(out->words.data(), out->words.size()));
        return true;
    }
    const gcn::Program prog = gcn::decode(reinterpret_cast<const std::uint32_t*>(p), limit / 4);
    std::uint32_t end = 0;
    for (const gcn::Inst& in : prog.insts) {
        if (in.enc == gcn::Enc::SOPP && in.op == 1) end = in.offset + 4;
        if (!prog.errors.empty() && in.offset >= prog.errors[0].offset) break;
    }
    if (end == 0 || end > limit) return false;
    out->words.resize(end / 4);
    std::memcpy(out->words.data(), p, end);
    out->name = "no-footer";
    out->hash = bbx::Fnv1a64(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(out->words.data()), out->words.size() * sizeof(std::uint32_t)));
    out->fetch_sgpr = FindFetchUserSgpr(prog);
    return true;
}

std::string FindOrbShdrName(const std::vector<std::uint8_t>& container) {
    for (std::size_t i = 0; i + 20 <= container.size(); ++i) {
        if (std::memcmp(container.data() + i, "OrbShdr", 7) != 0) continue;
        std::uint32_t h0 = 0;
        std::memcpy(&h0, container.data() + i + 16, 4);
        char name[32];
        std::snprintf(name, sizeof(name), "%08x", h0);
        return name;
    }
    return {};
}

bool Inflate(const bbx::d3d12::BakedBlob& blob, std::vector<std::uint8_t>* out) {
#if defined(BBX_HAVE_ZLIB)
    uLongf inflated = blob.raw_size;
    return ::uncompress(out->data(), &inflated, blob.data, blob.size) == Z_OK && inflated == blob.raw_size;
#else
    (void)blob;
    (void)out;
    return false;
#endif
}

bool ReadGuestMemory(void*, std::uint64_t va, void* out, std::size_t bytes) {
    if (!hle_kernel_va_mapped(va, bytes)) return false;
    std::memcpy(out, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(va)), bytes);
    return true;
}

D3D12_BLEND ToD3d12Blend(DrawBlendFactor factor) {
    switch (factor) {
    case DrawBlendFactor::kZero: return D3D12_BLEND_ZERO;
    case DrawBlendFactor::kOne: return D3D12_BLEND_ONE;
    case DrawBlendFactor::kSrcColor: return D3D12_BLEND_SRC_COLOR;
    case DrawBlendFactor::kInvSrcColor: return D3D12_BLEND_INV_SRC_COLOR;
    case DrawBlendFactor::kSrcAlpha: return D3D12_BLEND_SRC_ALPHA;
    case DrawBlendFactor::kInvSrcAlpha: return D3D12_BLEND_INV_SRC_ALPHA;
    case DrawBlendFactor::kDestAlpha: return D3D12_BLEND_DEST_ALPHA;
    case DrawBlendFactor::kInvDestAlpha: return D3D12_BLEND_INV_DEST_ALPHA;
    case DrawBlendFactor::kDestColor: return D3D12_BLEND_DEST_COLOR;
    case DrawBlendFactor::kInvDestColor: return D3D12_BLEND_INV_DEST_COLOR;
    case DrawBlendFactor::kSrcAlphaSat: return D3D12_BLEND_SRC_ALPHA_SAT;
    case DrawBlendFactor::kSrc1Color: return D3D12_BLEND_SRC1_COLOR;
    case DrawBlendFactor::kInvSrc1Color: return D3D12_BLEND_INV_SRC1_COLOR;
    case DrawBlendFactor::kSrc1Alpha: return D3D12_BLEND_SRC1_ALPHA;
    case DrawBlendFactor::kInvSrc1Alpha: return D3D12_BLEND_INV_SRC1_ALPHA;
    }
    return D3D12_BLEND_ONE;
}

D3D12_BLEND_OP ToD3d12BlendOp(DrawBlendOp op) {
    switch (op) {
    case DrawBlendOp::kAdd: return D3D12_BLEND_OP_ADD;
    case DrawBlendOp::kSubtract: return D3D12_BLEND_OP_SUBTRACT;
    case DrawBlendOp::kRevSubtract: return D3D12_BLEND_OP_REV_SUBTRACT;
    case DrawBlendOp::kMin: return D3D12_BLEND_OP_MIN;
    case DrawBlendOp::kMax: return D3D12_BLEND_OP_MAX;
    }
    return D3D12_BLEND_OP_ADD;
}

D3D12_COMPARISON_FUNC ToD3d12Compare(DrawCompareOp op) {
    switch (op) {
    case DrawCompareOp::kNever: return D3D12_COMPARISON_FUNC_NEVER;
    case DrawCompareOp::kLess: return D3D12_COMPARISON_FUNC_LESS;
    case DrawCompareOp::kEqual: return D3D12_COMPARISON_FUNC_EQUAL;
    case DrawCompareOp::kLessEqual: return D3D12_COMPARISON_FUNC_LESS_EQUAL;
    case DrawCompareOp::kGreater: return D3D12_COMPARISON_FUNC_GREATER;
    case DrawCompareOp::kNotEqual: return D3D12_COMPARISON_FUNC_NOT_EQUAL;
    case DrawCompareOp::kGreaterEqual: return D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    case DrawCompareOp::kAlways: return D3D12_COMPARISON_FUNC_ALWAYS;
    }
    return D3D12_COMPARISON_FUNC_ALWAYS;
}

D3D12_STENCIL_OP ToD3d12StencilOp(DrawStencilOp op) {
    switch (op) {
    case DrawStencilOp::kKeep: return D3D12_STENCIL_OP_KEEP;
    case DrawStencilOp::kZero: return D3D12_STENCIL_OP_ZERO;
    case DrawStencilOp::kReplace: return D3D12_STENCIL_OP_REPLACE;
    case DrawStencilOp::kIncrSat: return D3D12_STENCIL_OP_INCR_SAT;
    case DrawStencilOp::kDecrSat: return D3D12_STENCIL_OP_DECR_SAT;
    case DrawStencilOp::kInvert: return D3D12_STENCIL_OP_INVERT;
    case DrawStencilOp::kIncr: return D3D12_STENCIL_OP_INCR;
    case DrawStencilOp::kDecr: return D3D12_STENCIL_OP_DECR;
    }
    return D3D12_STENCIL_OP_KEEP;
}

D3D12_DEPTH_STENCILOP_DESC ToD3d12StencilFace(const DrawStencilFace& face) {
    D3D12_DEPTH_STENCILOP_DESC out{};
    out.StencilFailOp = ToD3d12StencilOp(face.fail_op);
    out.StencilDepthFailOp = ToD3d12StencilOp(face.depth_fail_op);
    out.StencilPassOp = ToD3d12StencilOp(face.pass_op);
    out.StencilFunc = ToD3d12Compare(face.func);
    return out;
}

D3D12_PRIMITIVE_TOPOLOGY_TYPE ToD3d12TopologyType(DrawTopologyType type) {
    switch (type) {
    case DrawTopologyType::kPoint: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    case DrawTopologyType::kLine: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    case DrawTopologyType::kTriangle: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    case DrawTopologyType::kUndefined: break;
    }
    return D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED;
}

D3D12_PRIMITIVE_TOPOLOGY ToD3d12Topology(DrawTopology topo) {
    switch (topo) {
    case DrawTopology::kPointList: return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
    case DrawTopology::kLineList: return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
    case DrawTopology::kLineStrip: return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
    case DrawTopology::kTriangleList: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    case DrawTopology::kTriangleStrip: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    case DrawTopology::kUndefined: break;
    }
    return D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
}

std::uint64_t EstimateTextureBytes(std::uint32_t width, std::uint32_t height, std::uint32_t dxgi_format,
                                   std::uint32_t slices = 1) {
    const std::uint32_t layers = slices > 0 ? slices : 1u;
    switch (dxgi_format) {
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
        return static_cast<std::uint64_t>((width + 3u) / 4u) * ((height + 3u) / 4u) * 8ull * layers;
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        return static_cast<std::uint64_t>((width + 3u) / 4u) * ((height + 3u) / 4u) * 16ull * layers;
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SINT:
        return static_cast<std::uint64_t>(width) * height * 1ull * layers;
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
        return static_cast<std::uint64_t>(width) * height * 2ull * layers;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return static_cast<std::uint64_t>(width) * height * 8ull * layers;
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return static_cast<std::uint64_t>(width) * height * 16ull * layers;
    default:
        return static_cast<std::uint64_t>(width) * height * 4ull * layers;
    }
}

D3D12_RESOURCE_BARRIER TransitionBarrier(ID3D12Resource* res, D3D12_RESOURCE_STATES before,
                                         D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

bool IsDirectPresentFormat(std::uint32_t fmt) {
    switch (static_cast<DXGI_FORMAT>(fmt)) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return true;
    default:
        return false;
    }
}

struct PsoMapKey {
    std::uint64_t lo = 0;
    std::uint64_t hi = 0;
    bool operator==(const PsoMapKey&) const = default;
};

struct PsoMapKeyHash {
    std::size_t operator()(const PsoMapKey& k) const noexcept {
        return static_cast<std::size_t>(k.lo ^ (k.hi + 0x9e3779b97f4a7c15ull + (k.lo << 6) + (k.lo >> 2)));
    }
};

struct TargetKey {
    std::uint64_t va = 0;
    std::uint32_t format = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    bool operator==(const TargetKey&) const = default;
};

struct TargetKeyHash {
    std::size_t operator()(const TargetKey& k) const noexcept {
        std::uint64_t h = k.va ^ 0x9e3779b97f4a7c15ull;
        h ^= (static_cast<std::uint64_t>(k.format) << 32 | k.width) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        h ^= static_cast<std::uint64_t>(k.height) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        return static_cast<std::size_t>(h);
    }
};

struct NotedKey {
    int stage = 0;
    std::uint64_t hash = 0;
    bool operator==(const NotedKey&) const = default;
};

struct NotedKeyHash {
    std::size_t operator()(const NotedKey& k) const noexcept {
        return static_cast<std::size_t>(k.hash ^ (static_cast<std::uint64_t>(k.stage) * 0x9e3779b97f4a7c15ull));
    }
};

struct TexKey {
    std::uint64_t va = 0;
    std::uint32_t format = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t tiling = 0;
    std::uint32_t slices = 1;
    bool operator==(const TexKey&) const = default;
};

struct TexKeyHash {
    std::size_t operator()(const TexKey& k) const noexcept {
        std::uint64_t h = k.va ^ 0x9e3779b97f4a7c15ull;
        h ^= (static_cast<std::uint64_t>(k.format) << 32 | k.width) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        h ^= (static_cast<std::uint64_t>(k.height) << 32 | (k.tiling << 8) | k.slices) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        return static_cast<std::size_t>(h);
    }
};

struct FallbackKey {
    int stage = 0;
    std::uint64_t hash = 0;
    std::uint32_t rsrc1 = 0;
    std::uint32_t rsrc2 = 0;
    std::uint32_t mask = 0;
    std::uint64_t elem_fp = 0;
    bool operator==(const FallbackKey&) const = default;
};

struct FallbackKeyHash {
    std::size_t operator()(const FallbackKey& k) const noexcept {
        std::uint64_t h = k.hash ^ (static_cast<std::uint64_t>(k.stage) * 0x9e3779b97f4a7c15ull);
        h ^= (static_cast<std::uint64_t>(k.rsrc1) << 32 | k.rsrc2) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        h ^= static_cast<std::uint64_t>(k.mask) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        h ^= k.elem_fp + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        return static_cast<std::size_t>(h);
    }
};

}  // namespace

struct GuestGraphics::Impl {
    static constexpr std::uint32_t kParamSlices = 4;
    static constexpr std::uint32_t kParamSlotsPerSlice = 1024;
    static constexpr std::uint32_t kParamSlots = kParamSlices * kParamSlotsPerSlice;  // 3 MiB (2 slots per draw)
    static constexpr std::uint32_t kMaxRtvs = 128;
    static constexpr std::uint32_t kMaxDsvs = 32;
    static constexpr std::uint32_t kMaxCachedTextures = 192;
    static constexpr std::uint64_t kMaxCachedTextureBytes = 128ull << 20;
    static constexpr std::uint32_t kIndexSlices = 4;
    static constexpr std::uint64_t kIndexSliceBytes = 1ull << 20;
    static constexpr std::uint64_t kIndexStagingBytes = kIndexSlices * kIndexSliceBytes;  // 4 MiB DEFAULT IB ring
    static constexpr std::uint32_t kIndexUploadSlices = 4;
    static constexpr std::uint64_t kIndexUploadSliceBytes = 1ull << 20;
    static constexpr std::uint64_t kIndexUploadBytes = kIndexUploadSlices * kIndexUploadSliceBytes;  // 4 MiB UPLOAD IB ring
    static constexpr std::uint32_t kVertexSlices = 4;
    static constexpr std::uint64_t kVertexSliceBytes = 4ull << 20;
    static constexpr std::uint64_t kVertexStagingBytes = kVertexSlices * kVertexSliceBytes;  // 16 MiB DEFAULT VB ring
    static constexpr std::uint32_t kVertexUploadSlices = 4;
    static constexpr std::uint64_t kVertexUploadSliceBytes = 4ull << 20;
    static constexpr std::uint64_t kVertexUploadBytes = kVertexUploadSlices * kVertexUploadSliceBytes;  // 16 MiB UPLOAD VB ring
    static constexpr std::uint32_t kTexUploadSlices = 4;
    static constexpr std::uint64_t kTexUploadSliceBytes = 4ull << 20;
    static constexpr std::uint64_t kTexUploadBytes = kTexUploadSlices * kTexUploadSliceBytes;  // 16 MiB UPLOAD Tex ring
    static constexpr std::uint32_t kIndirectSlices = 4;
    static constexpr std::uint64_t kIndirectSliceBytes = 16384ull;
    static constexpr std::uint64_t kIndirectStagingBytes = kIndirectSlices * kIndirectSliceBytes;  // 64 KiB DEFAULT indirect
    static constexpr std::uint32_t kMaxBatchOps = 256;

    d3d12::Device* device = nullptr;
    bool retirement_confirmed = false;
    ComPtr<ID3D12RootSignature> retirement_root;
    d3d12::PipelineSet* pipelines = nullptr;
    d3d12::GuestMemory* memory = nullptr;
    GuestCompute* compute = nullptr;
    d3d12::DescriptorRing* descriptor_ring = nullptr;
    ID3D12RootSignature* root = nullptr;  // GuestStage::kGraphics
    std::uint32_t arena_base = 0;
    std::uint32_t sampler_base = 0;
    std::uint32_t cbv_stride = 0;
    std::uint32_t sampler_stride = 0;
    std::uint32_t rtv_stride = 0;
    std::uint32_t dsv_stride = 0;

    // Private non-shader-visible descriptor heaps for guest render/depth targets
    // so guest draws never collide with the swapchain's own RTV slots.
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    ComPtr<ID3D12DescriptorHeap> dsv_heap;
    D3D12_CPU_DESCRIPTOR_HANDLE null_rtv_cpu{};

    // StageParams 4-slice upload ring (768 B per stage, 2 slots consumed per draw).
    ComPtr<ID3D12Resource> params;
    void* params_mapped = nullptr;
    std::uint32_t param_slice = 0;
    std::uint32_t param_slot_in_slice = 0;
    std::array<std::uint64_t, kParamSlices> param_slice_fence{};
    std::uint32_t param_slices_pending_mask = 0;

    // 4-slice fence-tracked staging rings for indexed, vertex, texture, and indirect draws.
    ComPtr<ID3D12Resource> index_staging;
    bool index_staging_budgeted = false;
    std::uint32_t idx_slice = 0;
    std::uint64_t idx_slice_cursor = 0;
    std::array<std::uint64_t, kIndexSlices> idx_slice_fence{};
    std::uint32_t idx_slices_pending_mask = 0;

    ComPtr<ID3D12Resource> index_upload;
    void* index_upload_mapped = nullptr;
    bool index_upload_budgeted = false;
    std::uint32_t idx_up_slice = 0;
    std::uint64_t idx_up_slice_cursor = 0;
    std::array<std::uint64_t, kIndexUploadSlices> idx_up_slice_fence{};
    std::uint32_t idx_up_slices_pending_mask = 0;

    ComPtr<ID3D12Resource> vertex_staging;
    bool vertex_staging_budgeted = false;
    std::uint32_t vtx_slice = 0;
    std::uint64_t vtx_slice_cursor = 0;
    std::array<std::uint64_t, kVertexSlices> vtx_slice_fence{};
    std::uint32_t vtx_slices_pending_mask = 0;

    ComPtr<ID3D12Resource> vertex_upload;
    void* vertex_upload_mapped = nullptr;
    bool vertex_upload_budgeted = false;
    std::uint32_t vtx_up_slice = 0;
    std::uint64_t vtx_up_slice_cursor = 0;
    std::array<std::uint64_t, kVertexUploadSlices> vtx_up_slice_fence{};
    std::uint32_t vtx_up_slices_pending_mask = 0;

    ComPtr<ID3D12Resource> zero_vb;

    ComPtr<ID3D12Resource> tex_upload;
    void* tex_upload_mapped = nullptr;
    bool tex_upload_budgeted = false;
    std::uint32_t tex_up_slice = 0;
    std::uint64_t tex_up_slice_cursor = 0;
    std::array<std::uint64_t, kTexUploadSlices> tex_up_slice_fence{};
    std::uint32_t tex_up_slices_pending_mask = 0;

    ComPtr<ID3D12Resource> indirect_staging;
    std::uint32_t indirect_slice = 0;
    std::uint64_t indirect_slice_cursor = 0;
    std::array<std::uint64_t, kIndirectSlices> indirect_slice_fence{};
    std::uint32_t indirect_slices_pending_mask = 0;
    ComPtr<ID3D12CommandSignature> indirect_draw_sig;
    ComPtr<ID3D12CommandSignature> indirect_draw_indexed_sig;

    // Fence-tracked reusable command allocator/list pool + batched recording state.
    struct CommandSlot {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        std::uint64_t fence = 0;
    };
    std::vector<CommandSlot> free_lists;
    std::vector<CommandSlot> in_flight;
    CommandSlot active_cmd;
    bool batch_open = false;
    std::uint32_t batch_ops = 0;
    std::uint64_t batch_drawn_base = 0;
    std::uint64_t batch_clears_base = 0;
    std::uint64_t batch_copies_base = 0;
    bool batch_heaps_bound = false;
    bool batch_root_bound = false;
    bool batch_samplers_bound = false;
    bool batch_space3_bound = false;
    ID3D12PipelineState* batch_pso = nullptr;
    std::uint32_t batch_vs_table = UINT32_MAX;
    std::uint32_t batch_ps_table = UINT32_MAX;
    D3D12_PRIMITIVE_TOPOLOGY batch_topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    bool batch_stencil_ref_set = false;
    std::uint32_t batch_stencil_ref = 0;
    bool batch_om_set = false;
    std::uint32_t batch_num_rtvs = 0;
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 8> batch_rtvs{};
    bool batch_has_dsv = false;
    D3D12_CPU_DESCRIPTOR_HANDLE batch_dsv{};
    bool batch_vp_set = false;
    D3D12_VIEWPORT batch_vp{};
    bool batch_scissor_set = false;
    D3D12_RECT batch_scissor{};
    std::vector<d3d12::DescriptorSlice> batch_retired_slices;
    std::vector<ID3D12PipelineState*> batch_retired_psos;
    std::uint64_t last_draw_fence = 0;

    // Bounded graphics PSO cache + deferred fence-gated retirement.
    struct RetiredPso {
        ID3D12PipelineState* pso = nullptr;
        std::uint64_t fence = 0;
    };
    std::unique_ptr<d3d12::PsoCache> psos;
    std::unordered_map<PsoMapKey, ID3D12PipelineState*, PsoMapKeyHash> pso_objects;
    std::unordered_set<PsoMapKey, PsoMapKeyHash> failed_psos;
    std::vector<RetiredPso> retired_psos;
    std::uint64_t clock = 0;

    // Cached native 2D render targets, depth-stencil textures, and untiled guest 2D textures.
    struct TargetEntry {
        ComPtr<ID3D12Resource> resource;
        std::uint32_t slot = 0;
        std::uint64_t bytes = 0;
        std::uint64_t last_used_seq = 0;
        bool gpu_rendered = false;
    };
    struct TexEntry {
        ComPtr<ID3D12Resource> resource;
        std::uint64_t src_bytes = 0;
        std::uint64_t gpu_bytes = 0;
        std::uint64_t last_used_seq = 0;
        bool rb_swap = false;
    };
    struct RetiredTarget {
        ComPtr<ID3D12Resource> resource;
        std::uint64_t bytes = 0;
        std::uint64_t fence = 0;
    };
    std::unordered_map<TargetKey, TargetEntry, TargetKeyHash> rtv_pool;
    std::unordered_map<TargetKey, TargetEntry, TargetKeyHash> dsv_pool;
    std::unordered_map<TexKey, TexEntry, TexKeyHash> tex_pool;
    std::uint64_t tex_pool_bytes = 0;
    std::vector<std::uint32_t> free_rtv_slots;
    std::vector<std::uint32_t> free_dsv_slots;
    std::vector<RetiredTarget> retired_targets;
    std::uint64_t target_use_seq = 0;

    void* gpu_mutex_ctx = nullptr;
    GuestGraphics::GpuMutexHook unlock_gpu_mutex = nullptr;
    GuestGraphics::GpuMutexHook relock_gpu_mutex = nullptr;

    // Shader analysis caches: container-noted keys (exact bake match) +
    // extracted guest programs + fallback register-derived stage keys.
    // `noted_by_hash` is guarded by `noted_mutex` so `NoteShaderCreated()` runs
    // completely outside `gpu_mutex` during multi-thousand-shader boot bursts.
    mutable std::mutex noted_mutex;
    std::atomic<std::uint64_t> shaders_noted_atomic{0};
    std::unordered_map<NotedKey, NotedShader, NotedKeyHash> noted_by_hash;
    std::unordered_map<std::uint64_t, ExtractedProgram> programs;
    std::unordered_map<std::uint64_t, FetchProgram> fetch_programs;
    std::unordered_map<FallbackKey, NotedShader, FallbackKeyHash> fallback_keys;

    // Ring-buffered space-1 descriptor state for VS (stage 0) and PS (stage 1).
    struct SrvCopy {
        std::uint32_t slab = 0;
        std::uint64_t src_offset = 0;
        std::uint64_t dst_offset = 0;
        std::uint64_t bytes = 0;
    };
    struct StageBindState {
        std::uint64_t key = 0;
        std::array<std::uint32_t, 16> user_data{};
        std::array<std::uint32_t, 16> cb_stride{};
        std::array<std::uint32_t, 16> cb_w3{};
        std::uint32_t cb_valid = 0;
        d3d12::DescriptorSlice slice{};
        std::uint64_t srv_ring_gen = 0;
        bool valid = false;
        std::vector<SrvCopy> srv_copies;
        std::vector<ID3D12Resource*> rt_srv_resources;
    };
    std::array<StageBindState, 2> stage_state{};

    std::unordered_set<std::uint64_t> logged_misses;
    std::unordered_set<std::uint64_t> logged_pso_failures;
    std::unordered_set<std::uint64_t> logged_binding_refusals;
    std::uint32_t milestone_draws = 0;
    std::uint32_t milestone_psos = 0;
    std::uint32_t milestone_tex = 0;
    Counts counts;
    std::uint64_t completed = 0;
    // The last batch's close+submit, the last PSO build and the keys of the last
    // draw: guest_graphics.h's diagnostic accessors.
    std::uint64_t last_submit_ms = 0;
    std::uint64_t last_pso_us = 0;
    std::uint64_t last_vs_key = 0;
    std::uint64_t last_ps_key = 0;
    // The same numbers again as single atomics, published at the end of every
    // batch: the presenting thread reads them for the frame's diagnostic line
    // (bbx_gpu_watch.h's GpuFrameDiag) while this thread keeps recording, and a
    // read of one word is not a data race. Everything above stays this thread's.
    std::atomic<std::uint64_t> diag_drawn{0};
    std::atomic<std::uint64_t> diag_psos{0};
    std::atomic<std::uint64_t> diag_pso_us{0};
    std::atomic<std::uint64_t> diag_vs_key{0};
    std::atomic<std::uint64_t> diag_ps_key{0};
    std::atomic<std::uint64_t> diag_submit_ms{0};
    // Bounded diagnostics: the first 20 batches of a boot, and then only the ones
    // that went wrong, with a ceiling so a loop cannot flood the log.
    std::uint32_t diag_lines = 0;

    static void FlushThunk(void* user) {
        if (user != nullptr) static_cast<Impl*>(user)->FlushBatch();
    }

    void ReclaimCompleted(std::uint64_t done) {
        for (auto it = in_flight.begin(); it != in_flight.end();) {
            if (it->fence <= done) {
                free_lists.push_back(std::move(*it));
                it = in_flight.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = retired_psos.begin(); it != retired_psos.end();) {
            if (it->fence <= done) {
                if (it->pso != nullptr) it->pso->Release();
                it = retired_psos.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = retired_targets.begin(); it != retired_targets.end();) {
            if (it->fence <= done) {
                if (device != nullptr && it->bytes != 0) {
                    device->Memory().Free(d3d12::Owner::kHeaps, it->bytes);
                }
                it = retired_targets.erase(it);
            } else {
                ++it;
            }
        }
    }

    bool AcquireCommandList(CommandSlot* out) {
        if (device == nullptr || out == nullptr) return false;
        ReclaimCompleted(device->CompletedValue());
        if (!free_lists.empty()) {
            *out = std::move(free_lists.back());
            free_lists.pop_back();
            if (FAILED(out->allocator->Reset()) || FAILED(out->list->Reset(out->allocator.Get(), nullptr))) {
                return false;
            }
            return true;
        }
        if (FAILED(device->Get()->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                         IID_PPV_ARGS(out->allocator.GetAddressOf())))) {
            return false;
        }
        if (FAILED(device->Get()->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, out->allocator.Get(), nullptr,
                                                    IID_PPV_ARGS(out->list.GetAddressOf())))) {
            return false;
        }
        return true;
    }

    void ResetBatchState() {
        batch_open = false;
        batch_ops = 0;
        batch_heaps_bound = false;
        batch_root_bound = false;
        batch_samplers_bound = false;
        batch_space3_bound = false;
        batch_pso = nullptr;
        batch_vs_table = UINT32_MAX;
        batch_ps_table = UINT32_MAX;
        batch_topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
        batch_stencil_ref_set = false;
        batch_stencil_ref = 0;
        batch_om_set = false;
        batch_num_rtvs = 0;
        batch_has_dsv = false;
        batch_vp_set = false;
        batch_scissor_set = false;
    }

    bool BeginBatch() {
        if (device == nullptr || device->DeviceLost()) return false;
        if (batch_open) return true;
        // A latched hang or a lost device gets no new command lists.
        if (device == nullptr || device->Halted()) return false;
        if (!AcquireCommandList(&active_cmd)) return false;
        ResetBatchState();
        batch_open = true;
        batch_drawn_base = counts.drawn;
        batch_clears_base = counts.target_clears;
        batch_copies_base = counts.target_copies;
        return true;
    }

    void FlushBatch() {
        if (!batch_open) return;
        const auto submit_started = std::chrono::steady_clock::now();
        ID3D12GraphicsCommandList* list = active_cmd.list.Get();
        const HRESULT close_hr = list->Close();
        d3d12::GpuSubmitRecord meta{};
        meta.kind = d3d12::GpuSubmitKind::kGraphics;
        meta.ops = batch_ops;
        meta.dispatch_x = static_cast<std::uint32_t>(counts.drawn - batch_drawn_base);
        meta.dispatch_y = static_cast<std::uint32_t>(counts.target_clears - batch_clears_base);
        meta.dispatch_z = static_cast<std::uint32_t>(counts.target_copies - batch_copies_base);
        meta.tag = last_vs_key;
        ResetBatchState();

        std::uint64_t fence = device->SubmittedValue();
        if (SUCCEEDED(close_hr)) {
            ID3D12CommandList* lists[1] = {list};
            fence = device->ExecuteAndSignal(lists, 1, meta);
            memory->Submitted(fence);
            active_cmd.fence = fence;
            last_draw_fence = fence;
            in_flight.push_back(std::move(active_cmd));
            ++counts.batches;
        } else {
            ++counts.record_failed;
            active_cmd = CommandSlot{};
        }

        for (std::uint32_t s = 0; s < kParamSlices; ++s) {
            if ((param_slices_pending_mask & (1u << s)) != 0) {
                if (fence > param_slice_fence[s]) param_slice_fence[s] = fence;
            }
        }
        param_slices_pending_mask = 0;

        for (std::uint32_t s = 0; s < kIndexSlices; ++s) {
            if ((idx_slices_pending_mask & (1u << s)) != 0) {
                if (fence > idx_slice_fence[s]) idx_slice_fence[s] = fence;
            }
        }
        idx_slices_pending_mask = 0;

        for (std::uint32_t s = 0; s < kIndexUploadSlices; ++s) {
            if ((idx_up_slices_pending_mask & (1u << s)) != 0) {
                if (fence > idx_up_slice_fence[s]) idx_up_slice_fence[s] = fence;
            }
        }
        idx_up_slices_pending_mask = 0;

        for (std::uint32_t s = 0; s < kVertexSlices; ++s) {
            if ((vtx_slices_pending_mask & (1u << s)) != 0) {
                if (fence > vtx_slice_fence[s]) vtx_slice_fence[s] = fence;
            }
        }
        vtx_slices_pending_mask = 0;

        for (std::uint32_t s = 0; s < kVertexUploadSlices; ++s) {
            if ((vtx_up_slices_pending_mask & (1u << s)) != 0) {
                if (fence > vtx_up_slice_fence[s]) vtx_up_slice_fence[s] = fence;
            }
        }
        vtx_up_slices_pending_mask = 0;

        for (std::uint32_t s = 0; s < kTexUploadSlices; ++s) {
            if ((tex_up_slices_pending_mask & (1u << s)) != 0) {
                if (fence > tex_up_slice_fence[s]) tex_up_slice_fence[s] = fence;
            }
        }
        tex_up_slices_pending_mask = 0;

        for (std::uint32_t s = 0; s < kIndirectSlices; ++s) {
            if ((indirect_slices_pending_mask & (1u << s)) != 0) {
                if (fence > indirect_slice_fence[s]) indirect_slice_fence[s] = fence;
            }
        }
        indirect_slices_pending_mask = 0;

        if (compute != nullptr) {
            compute->MarkSrvSnapshotsSubmitted(fence);
        }

        if (descriptor_ring != nullptr && !batch_retired_slices.empty()) {
            for (const d3d12::DescriptorSlice& slice : batch_retired_slices) {
                descriptor_ring->Release(slice, fence);
            }
        }
        batch_retired_slices.clear();

        if (!batch_retired_psos.empty()) {
            for (ID3D12PipelineState* pso : batch_retired_psos) {
                retired_psos.push_back({pso, fence});
            }
            batch_retired_psos.clear();
        }
        last_submit_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - submit_started)
                .count());
        diag_drawn.store(counts.drawn, std::memory_order_relaxed);
        diag_psos.store(counts.created_psos, std::memory_order_relaxed);
        diag_pso_us.store(last_pso_us, std::memory_order_relaxed);
        diag_vs_key.store(last_vs_key, std::memory_order_relaxed);
        diag_ps_key.store(last_ps_key, std::memory_order_relaxed);
        diag_submit_ms.store(last_submit_ms, std::memory_order_relaxed);
        LogSubmitDiag(fence);
    }

    // One line for the batches that matter - the first twenty of a boot, any
    // batch whose close+submit cost 250 ms, and anything at all once the GPU has
    // stopped - so the next console run says which draw was in flight when the
    // presents collapsed, instead of leaving it to the watchdog's thread dump.
    void LogSubmitDiag(std::uint64_t fence) {
        if (diag_lines >= 200) return;
        const bool early = counts.batches <= 20;
        const bool slow = last_submit_ms >= 250;
        const bool stalled = device != nullptr && device->Stalled();
        if (!early && !slow && !stalled) return;
        ++diag_lines;
        const GpuHealthSample health = device != nullptr ? device->LastHealth() : GpuHealthSample{};
        char line[512];
        std::snprintf(
            line, sizeof(line),
            "guest graphics submit %llu: %llu draw(s), %llu PSO(s) (last %llu us), vs %016llx ps %016llx; "
            "batch %llu ms, fence %llu/%llu, gpu %s (%llu outstanding, silent %llu ms), %u/%u slab(s) "
            "resident, removed 0x%08lX",
            static_cast<unsigned long long>(counts.batches),
            static_cast<unsigned long long>(counts.drawn),
            static_cast<unsigned long long>(counts.created_psos),
            static_cast<unsigned long long>(last_pso_us),
            static_cast<unsigned long long>(last_vs_key),
            static_cast<unsigned long long>(last_ps_key),
            static_cast<unsigned long long>(last_submit_ms),
            static_cast<unsigned long long>(device != nullptr ? device->CompletedValue() : 0),
            static_cast<unsigned long long>(fence),
            GpuHealthName(health.health),
            static_cast<unsigned long long>(health.outstanding),
            static_cast<unsigned long long>(health.silent_ms),
            memory != nullptr ? memory->SlabsResident() : 0u, d3d12::kGuestSlabCount,
            static_cast<unsigned long>(
                static_cast<std::uint32_t>(device != nullptr ? device->RemovedReason() : 0)));
        LogMirroredMessage(early && !slow && !stalled ? Level::kInfo : Level::kWarn, "%s", line);
    }

    bool ReserveParamPair(std::uint32_t* out_vs_slot, std::uint32_t* out_ps_slot) {
        if (device == nullptr || device->DeviceLost()) return false;
        if (param_slot_in_slice + 2 > kParamSlotsPerSlice) {
            const std::uint32_t next = (param_slice + 1) % kParamSlices;
            if ((param_slices_pending_mask & (1u << next)) != 0) {
                FlushBatch();
            }
            const std::uint64_t wait_fence = param_slice_fence[next];
            if (!d3d12::WaitForRetirement(*device, wait_fence)) return false;
            ReclaimCompleted(device->CompletedValue());
            param_slice = next;
            param_slot_in_slice = 0;
        }
        const std::uint32_t base = param_slice * kParamSlotsPerSlice + param_slot_in_slice;
        param_slot_in_slice += 2;
        param_slices_pending_mask |= (1u << param_slice);
        *out_vs_slot = base;
        *out_ps_slot = base + 1;
        return true;
    }

    bool ReserveIndexStaging(std::uint64_t bytes, std::uint64_t* out_offset) {
        if (device->DeviceLost() || index_staging == nullptr || bytes == 0 || bytes > kIndexStagingBytes) return false;
        const std::uint64_t aligned = (bytes + 15ull) & ~15ull;
        if (aligned > kIndexSliceBytes) {
            FlushBatch();
            std::uint64_t max_fence = 0;
            for (const std::uint64_t f : idx_slice_fence) {
                if (f > max_fence) max_fence = f;
            }
            if (!d3d12::WaitForRetirement(*device, max_fence)) return false;
            ReclaimCompleted(device->CompletedValue());
            *out_offset = 0;
            const std::uint32_t covered =
                static_cast<std::uint32_t>((aligned + kIndexSliceBytes - 1ull) / kIndexSliceBytes);
            for (std::uint32_t s = 0; s < covered && s < kIndexSlices; ++s) {
                idx_slices_pending_mask |= (1u << s);
            }
            idx_slice = std::min<std::uint32_t>(covered > 0 ? covered - 1 : 0, kIndexSlices - 1);
            idx_slice_cursor = kIndexSliceBytes;
            return true;
        }
        if (idx_slice_cursor + aligned > kIndexSliceBytes) {
            const std::uint32_t next = (idx_slice + 1) % kIndexSlices;
            if ((idx_slices_pending_mask & (1u << next)) != 0) {
                FlushBatch();
            }
            const std::uint64_t wait_fence = idx_slice_fence[next];
            if (!d3d12::WaitForRetirement(*device, wait_fence)) return false;
            ReclaimCompleted(device->CompletedValue());
            idx_slice = next;
            idx_slice_cursor = 0;
        }
        *out_offset = static_cast<std::uint64_t>(idx_slice) * kIndexSliceBytes + idx_slice_cursor;
        idx_slice_cursor += aligned;
        idx_slices_pending_mask |= (1u << idx_slice);
        return true;
    }

    bool ReserveIndexUpload(std::uint64_t bytes, std::uint64_t* out_offset) {
        if (device->DeviceLost() || index_upload == nullptr || index_upload_mapped == nullptr || bytes == 0 || bytes > kIndexUploadBytes) {
            return false;
        }
        const std::uint64_t aligned = (bytes + 15ull) & ~15ull;
        if (aligned > kIndexUploadSliceBytes) {
            FlushBatch();
            std::uint64_t max_fence = 0;
            for (const std::uint64_t f : idx_up_slice_fence) {
                if (f > max_fence) max_fence = f;
            }
            if (!d3d12::WaitForRetirement(*device, max_fence)) return false;
            ReclaimCompleted(device->CompletedValue());
            *out_offset = 0;
            const std::uint32_t covered =
                static_cast<std::uint32_t>((aligned + kIndexUploadSliceBytes - 1ull) / kIndexUploadSliceBytes);
            for (std::uint32_t s = 0; s < covered && s < kIndexUploadSlices; ++s) {
                idx_up_slices_pending_mask |= (1u << s);
            }
            idx_up_slice = std::min<std::uint32_t>(covered > 0 ? covered - 1 : 0, kIndexUploadSlices - 1);
            idx_up_slice_cursor = kIndexUploadSliceBytes;
            return true;
        }
        if (idx_up_slice_cursor + aligned > kIndexUploadSliceBytes) {
            const std::uint32_t next = (idx_up_slice + 1) % kIndexUploadSlices;
            if ((idx_up_slices_pending_mask & (1u << next)) != 0) {
                FlushBatch();
            }
            const std::uint64_t wait_fence = idx_up_slice_fence[next];
            if (!d3d12::WaitForRetirement(*device, wait_fence)) return false;
            ReclaimCompleted(device->CompletedValue());
            idx_up_slice = next;
            idx_up_slice_cursor = 0;
        }
        *out_offset = static_cast<std::uint64_t>(idx_up_slice) * kIndexUploadSliceBytes + idx_up_slice_cursor;
        idx_up_slice_cursor += aligned;
        idx_up_slices_pending_mask |= (1u << idx_up_slice);
        return true;
    }

    bool ReserveVertexStaging(std::uint64_t bytes, std::uint64_t* out_offset) {
        if (device == nullptr || device->DeviceLost() || vertex_staging == nullptr || bytes == 0 ||
            bytes > kVertexStagingBytes) {
            return false;
        }
        const std::uint64_t aligned = (bytes + 15ull) & ~15ull;
        if (aligned > kVertexSliceBytes) {
            FlushBatch();
            std::uint64_t max_fence = 0;
            for (const std::uint64_t f : vtx_slice_fence) {
                if (f > max_fence) max_fence = f;
            }
            if (!d3d12::WaitForRetirement(*device, max_fence)) return false;
            ReclaimCompleted(device->CompletedValue());
            *out_offset = 0;
            const std::uint32_t covered =
                static_cast<std::uint32_t>((aligned + kVertexSliceBytes - 1ull) / kVertexSliceBytes);
            for (std::uint32_t s = 0; s < covered && s < kVertexSlices; ++s) {
                vtx_slices_pending_mask |= (1u << s);
            }
            vtx_slice = std::min<std::uint32_t>(covered > 0 ? covered - 1 : 0, kVertexSlices - 1);
            vtx_slice_cursor = kVertexSliceBytes;
            return true;
        }
        if (vtx_slice_cursor + aligned > kVertexSliceBytes) {
            const std::uint32_t next = (vtx_slice + 1) % kVertexSlices;
            if ((vtx_slices_pending_mask & (1u << next)) != 0) {
                FlushBatch();
            }
            const std::uint64_t wait_fence = vtx_slice_fence[next];
            if (!d3d12::WaitForRetirement(*device, wait_fence)) return false;
            ReclaimCompleted(device->CompletedValue());
            vtx_slice = next;
            vtx_slice_cursor = 0;
        }
        *out_offset = static_cast<std::uint64_t>(vtx_slice) * kVertexSliceBytes + vtx_slice_cursor;
        vtx_slice_cursor += aligned;
        vtx_slices_pending_mask |= (1u << vtx_slice);
        return true;
    }

    bool ReserveVertexUpload(std::uint64_t bytes, std::uint64_t* out_offset) {
        if (device == nullptr || device->DeviceLost() || vertex_upload == nullptr || vertex_upload_mapped == nullptr ||
            bytes == 0 || bytes > kVertexUploadBytes) {
            return false;
        }
        const std::uint64_t aligned = (bytes + 15ull) & ~15ull;
        if (aligned > kVertexUploadSliceBytes) {
            FlushBatch();
            std::uint64_t max_fence = 0;
            for (const std::uint64_t f : vtx_up_slice_fence) {
                if (f > max_fence) max_fence = f;
            }
            if (!d3d12::WaitForRetirement(*device, max_fence)) return false;
            ReclaimCompleted(device->CompletedValue());
            *out_offset = 0;
            const std::uint32_t covered =
                static_cast<std::uint32_t>((aligned + kVertexUploadSliceBytes - 1ull) / kVertexUploadSliceBytes);
            for (std::uint32_t s = 0; s < covered && s < kVertexUploadSlices; ++s) {
                vtx_up_slices_pending_mask |= (1u << s);
            }
            vtx_up_slice = std::min<std::uint32_t>(covered > 0 ? covered - 1 : 0, kVertexUploadSlices - 1);
            vtx_up_slice_cursor = kVertexUploadSliceBytes;
            return true;
        }
        if (vtx_up_slice_cursor + aligned > kVertexUploadSliceBytes) {
            const std::uint32_t next = (vtx_up_slice + 1) % kVertexUploadSlices;
            if ((vtx_up_slices_pending_mask & (1u << next)) != 0) {
                FlushBatch();
            }
            const std::uint64_t wait_fence = vtx_up_slice_fence[next];
            if (!d3d12::WaitForRetirement(*device, wait_fence)) return false;
            ReclaimCompleted(device->CompletedValue());
            vtx_up_slice = next;
            vtx_up_slice_cursor = 0;
        }
        *out_offset = static_cast<std::uint64_t>(vtx_up_slice) * kVertexUploadSliceBytes + vtx_up_slice_cursor;
        vtx_up_slice_cursor += aligned;
        vtx_up_slices_pending_mask |= (1u << vtx_up_slice);
        return true;
    }

    bool ReserveTexUpload(std::uint64_t bytes, std::uint64_t* out_offset) {
        if (device == nullptr || device->DeviceLost() || tex_upload == nullptr || tex_upload_mapped == nullptr ||
            bytes == 0 || bytes > kTexUploadBytes) {
            return false;
        }
        const std::uint64_t aligned = (bytes + 511ull) & ~511ull;
        if (aligned > kTexUploadBytes) return false;
        if (aligned > kTexUploadSliceBytes) {
            FlushBatch();
            std::uint64_t max_fence = 0;
            for (const std::uint64_t f : tex_up_slice_fence) {
                if (f > max_fence) max_fence = f;
            }
            if (!d3d12::WaitForRetirement(*device, max_fence)) return false;
            ReclaimCompleted(device->CompletedValue());
            *out_offset = 0;
            const std::uint32_t covered =
                static_cast<std::uint32_t>((aligned + kTexUploadSliceBytes - 1ull) / kTexUploadSliceBytes);
            for (std::uint32_t s = 0; s < covered && s < kTexUploadSlices; ++s) {
                tex_up_slices_pending_mask |= (1u << s);
            }
            tex_up_slice = std::min<std::uint32_t>(covered > 0 ? covered - 1 : 0, kTexUploadSlices - 1);
            tex_up_slice_cursor = kTexUploadSliceBytes;
            return true;
        }
        if (tex_up_slice_cursor + aligned > kTexUploadSliceBytes) {
            const std::uint32_t next = (tex_up_slice + 1) % kTexUploadSlices;
            if ((tex_up_slices_pending_mask & (1u << next)) != 0) {
                FlushBatch();
            }
            const std::uint64_t wait_fence = tex_up_slice_fence[next];
            if (!d3d12::WaitForRetirement(*device, wait_fence)) return false;
            ReclaimCompleted(device->CompletedValue());
            tex_up_slice = next;
            tex_up_slice_cursor = 0;
        }
        *out_offset = static_cast<std::uint64_t>(tex_up_slice) * kTexUploadSliceBytes + tex_up_slice_cursor;
        tex_up_slice_cursor += aligned;
        tex_up_slices_pending_mask |= (1u << tex_up_slice);
        return true;
    }

    bool ReserveIndirectOffset(std::uint64_t aligned_bytes, std::uint64_t* out_offset) {
        if (device == nullptr || device->DeviceLost()) return false;
        if (indirect_slice_cursor + aligned_bytes > kIndirectSliceBytes) {
            const std::uint32_t next = (indirect_slice + 1) % kIndirectSlices;
            if ((indirect_slices_pending_mask & (1u << next)) != 0) {
                FlushBatch();
            }
            const std::uint64_t wait_fence = indirect_slice_fence[next];
            if (!d3d12::WaitForRetirement(*device, wait_fence)) return false;
            ReclaimCompleted(device->CompletedValue());
            indirect_slice = next;
            indirect_slice_cursor = 0;
        }
        const std::uint64_t offset =
            static_cast<std::uint64_t>(indirect_slice) * kIndirectSliceBytes + indirect_slice_cursor;
        indirect_slice_cursor += aligned_bytes;
        indirect_slices_pending_mask |= (1u << indirect_slice);
        *out_offset = offset;
        return true;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE VisibleCpu(std::uint32_t index) const {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = device->CbvSrvUavHeap()->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(index) * cbv_stride;
        return handle;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE RtvCpu(std::uint32_t slot) const {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(slot) * rtv_stride;
        return handle;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE DsvCpu(std::uint32_t slot) const {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = dsv_heap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(slot) * dsv_stride;
        return handle;
    }

    void RetireSlice(d3d12::DescriptorSlice slice) {
        if (!slice.valid() || descriptor_ring == nullptr) return;
        if (batch_open) {
            batch_retired_slices.push_back(slice);
        } else {
            descriptor_ring->Release(slice, device->SubmittedValue());
        }
    }

    d3d12::DescriptorSlice AllocateSpace1Slice() {
        if (device == nullptr || device->DeviceLost()) return {};
        if (descriptor_ring == nullptr || compute == nullptr || compute->NullTemplateCpu().ptr == 0) return {};
        descriptor_ring->Collect(device->CompletedValue());
        std::optional<d3d12::DescriptorSlice> slice =
            descriptor_ring->Allocate(GuestHeapLayout::kSpace1Count);
        if (!slice.has_value() && batch_open) {
            FlushBatch();
            descriptor_ring->Collect(device->CompletedValue());
            slice = descriptor_ring->Allocate(GuestHeapLayout::kSpace1Count);
        }
        if (!slice.has_value()) {
            const std::uint64_t oldest = descriptor_ring->OldestPendingFence();
            if (oldest != 0) {
                if (!d3d12::WaitForRetirement(*device, oldest)) return {};
                const std::uint64_t done = device->CompletedValue();
                ReclaimCompleted(done);
                descriptor_ring->Collect(done);
                slice = descriptor_ring->Allocate(GuestHeapLayout::kSpace1Count);
            }
        }
        if (!slice.has_value()) {
            if (!device->WaitIdle()) return {};
            const std::uint64_t done = device->CompletedValue();
            ReclaimCompleted(done);
            descriptor_ring->Collect(done);
            slice = descriptor_ring->Allocate(GuestHeapLayout::kSpace1Count);
        }
        if (!slice.has_value()) return {};
        device->Get()->CopyDescriptorsSimple(GuestHeapLayout::kSpace1Count, VisibleCpu(slice->offset),
                                             compute->NullTemplateCpu(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        return *slice;
    }

    bool WriteBufferUav(std::uint32_t stage_base, std::uint32_t slot, const d3d12::BindingWrite& write) {
        if (memory->EnsureSlab(write.slab) != d3d12::Status::kOk) return false;
        ID3D12Resource* slab = memory->SlabBuffer(write.slab);
        if (slab == nullptr) return false;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.FirstElement = static_cast<UINT>(write.offset / 4ull);
        uav.Buffer.NumElements = write.dwords;
        uav.Buffer.StructureByteStride = 0;
        uav.Buffer.CounterOffsetInBytes = 0;
        uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->Get()->CreateUnorderedAccessView(slab, nullptr, &uav, VisibleCpu(stage_base + slot));
        return true;
    }

    bool WriteBufferSrv(std::uint32_t stage_base, std::uint32_t slot, const d3d12::BindingWrite& write,
                        SrvCopy* out_copy) {
        if (memory->EnsureSlab(write.slab) != d3d12::Status::kOk) return false;
        if (memory->SlabBuffer(write.slab) == nullptr) return false;
        const std::uint64_t bytes = static_cast<std::uint64_t>(write.dwords) * 4ull;
        std::uint64_t ring_offset = 0;
        if (compute->SrvSnapshotRing() == nullptr ||
            !compute->ReserveSrvSnapshot(bytes, &ring_offset, &Impl::FlushThunk, this)) {
            return false;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_TYPELESS;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.FirstElement = static_cast<UINT>(ring_offset / 4ull);
        srv.Buffer.NumElements = write.dwords;
        srv.Buffer.StructureByteStride = 0;
        srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        device->Get()->CreateShaderResourceView(compute->SrvSnapshotRing(), &srv, VisibleCpu(stage_base + slot));
        out_copy->slab = write.slab;
        out_copy->src_offset = write.offset;
        out_copy->dst_offset = ring_offset;
        out_copy->bytes = bytes;
        return true;
    }

    void ClampGraphicsBufferWords(std::uint32_t words[4]) const {
        if (memory == nullptr) return;
        const d3d12::VSharpView view = d3d12::DecodeVSharp(words);
        if (view.null() || view.bytes == 0 || (view.base & 3u) != 0) return;
        const d3d12::SlotDecision decision = d3d12::DecideSlot(words, d3d12::kGuestWindowBytes);
        std::vector<d3d12::GuestRun> runs;
        if (decision.verdict == d3d12::SlotVerdict::kBindable &&
            view.bytes <= (16ull << 20) &&
            d3d12::SlabRuns(memory->Table(), view.base, view.bytes, &runs)) {
            return;
        }
        const std::uint64_t region_end =
            ((view.base / d3d12::kL1RegionBytes) + 1ull) * d3d12::kL1RegionBytes;
        const std::uint64_t max_probe = std::min<std::uint64_t>(
            region_end > view.base ? (region_end - view.base) : 0ull,
            std::min<std::uint64_t>(view.bytes, 4ull << 20));
        if (max_probe < 4) return;
        std::uint64_t mapped = 0;
        const std::uint64_t first_step =
            std::min<std::uint64_t>(max_probe, d3d12::kPageBytes - (view.base & (d3d12::kPageBytes - 1ull)));
        if (!memory->Table().IsMapped(view.base)) return;
        mapped = first_step;
        while (mapped < max_probe) {
            const std::uint64_t probe_va = view.base + mapped;
            if (!memory->Table().IsMapped(probe_va)) break;
            mapped = std::min<std::uint64_t>(max_probe, mapped + d3d12::kPageBytes);
        }
        const std::uint32_t clamped_records =
            view.stride != 0 ? static_cast<std::uint32_t>(mapped / view.stride)
                             : static_cast<std::uint32_t>(mapped);
        if (clamped_records > 0) {
            words[2] = clamped_records;
        }
    }

    d3d12::BindingWrite DecideStageBufferWrite(const d3d12::BindingPlan& plan, const std::uint32_t user_data[16],
                                               const GxStageRecords* gx_stage) const {
        d3d12::BindingWrite out{};
        out.binding = plan.binding;
        out.kind = plan.kind;
        std::uint32_t words[4] = {0, 0, 0, 0};
        bool resolved = gx_stage != nullptr && ResolveGxRecord(plan.path, *gx_stage, 4, words);
        if (!resolved) {
            const d3d12::PathResult pr =
                d3d12::ResolvePath(plan.path, user_data, 4, ReadGuestMemory, nullptr, words);
            if (pr.verdict != d3d12::PathVerdict::kResolved) {
                out.verdict = d3d12::BindingVerdict::kUnreadable;
                out.why = std::string("step 1 (path ") + plan.path.str() + "): " + d3d12::PathVerdictName(pr.verdict);
                return out;
            }
        }
        ClampGraphicsBufferWords(words);
        const d3d12::SlotDecision decision = d3d12::DecideSlot(words, d3d12::kGuestWindowBytes);
        out.view = decision.view;
        if (decision.verdict == d3d12::SlotVerdict::kEmpty) {
            out.verdict = d3d12::BindingVerdict::kNull;
            out.why = "step 2: the V# is null";
            return out;
        }
        if (decision.verdict != d3d12::SlotVerdict::kBindable) {
            out.verdict = d3d12::BindingVerdict::kRefusedSlot;
            out.why = std::string("step 2: ") + d3d12::SlotVerdictName(decision.verdict);
            return out;
        }
        std::vector<d3d12::GuestRun> runs;
        if (d3d12::SlabRuns(memory->Table(), decision.view.base, decision.view.bytes, &runs)) {
            out.verdict = d3d12::BindingVerdict::kWrite;
            out.dwords = static_cast<std::uint32_t>((decision.view.bytes + 3ull) / 4ull);
            return out;
        }
        out.verdict = d3d12::BindingVerdict::kNotContiguous;
        out.why = "step 3: unmapped guest range";
        return out;
    }

    static bool IsSrvCompatibleTargetFormat(std::uint32_t fmt) {
        switch (static_cast<DXGI_FORMAT>(fmt)) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8_UNORM:
            return true;
        default:
            return false;
        }
    }

    bool EnsureSampledTexture(const ImagePlan& img, const std::uint32_t tw[8],
                              ID3D12Resource* const* bound_rtvs, std::uint32_t num_rtvs,
                              D3D12_CPU_DESCRIPTOR_HANDLE dst_cpu, ID3D12Resource** out_rt_srv) {
        *out_rt_srv = nullptr;
        const std::uint64_t base = TSharpBase(tw);
        const std::uint64_t vbase =
            static_cast<std::uint64_t>(tw[0]) | (static_cast<std::uint64_t>(tw[1] & 0xffu) << 32);
        const std::uint32_t dfmt = (tw[1] >> 20) & 0x3fu;
        const std::uint32_t nfmt = (tw[1] >> 26) & 0xfu;
        const std::uint32_t width = (tw[2] & 0x3fffu) + 1u;
        const std::uint32_t height = ((tw[2] >> 14) & 0x3fffu) + 1u;
        const std::uint32_t dst_sel = tw[3] & 0xfffu;
        const std::uint32_t tiling = (tw[3] >> 20) & 0x1fu;
        const std::uint32_t type = (tw[3] >> 28) & 0xfu;
        const std::uint32_t depth_field = (tw[4] & 0x1fffu) + 1u;
        const std::uint32_t pitch_field = ((tw[4] >> 13) & 0x3fffu) + 1u;
        if (base == 0 && vbase == 0) return false;

        // 1. Check live GPU-rendered RTV pool first (handles YEBIS post-FX, UI compositing, G-buffer reads).
        if (!img.storage && !img.r128 && img.dim == 1u) {
            auto best_rt = rtv_pool.end();
            for (auto it = rtv_pool.begin(); it != rtv_pool.end(); ++it) {
                if ((it->first.va != base && it->first.va != vbase) ||
                    !it->second.gpu_rendered || it->second.resource == nullptr ||
                    !IsSrvCompatibleTargetFormat(it->first.format)) {
                    continue;
                }
                bool active_output = false;
                for (std::uint32_t r = 0; r < num_rtvs; ++r) {
                    if (bound_rtvs != nullptr && bound_rtvs[r] == it->second.resource.Get()) {
                        active_output = true;
                        break;
                    }
                }
                if (active_output) continue;
                if (best_rt == rtv_pool.end() || it->second.last_used_seq > best_rt->second.last_used_seq) {
                    best_rt = it;
                }
            }
            if (best_rt != rtv_pool.end()) {
                best_rt->second.last_used_seq = ++target_use_seq;
                D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                srv.Format = static_cast<DXGI_FORMAT>(best_rt->first.format);
                srv.Shader4ComponentMapping = GcnSwizzleMapping(dst_sel, false);
                if (img.arrayed) {
                    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                    srv.Texture2DArray.MipLevels = 1;
                    srv.Texture2DArray.ArraySize = 1;
                } else {
                    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    srv.Texture2D.MipLevels = 1;
                }
                device->Get()->CreateShaderResourceView(best_rt->second.resource.Get(), &srv, dst_cpu);
                *out_rt_srv = best_rt->second.resource.Get();
                return true;
            }
        }

        // 2. Untile and cache guest 2D / 2DArray textures (fonts, UI atlases, albedo/normal maps).
        if (img.storage || img.r128 || img.cube || img.dim != 1u) return false;
        if (base == 0 || width == 0 || height == 0 || width > 4096 || height > 4096) return false;
        if (type != 9u && type != 13u && type != 14u) return false;

        const d3d12::FormatInfo fmt_info = d3d12::FromGcnFormat(dfmt, nfmt);
        if (fmt_info.format == d3d12::DxgiFormat::kUnknown || fmt_info.bytes_per_block == 0) return false;
        const DXGI_FORMAT dxgi_fmt = static_cast<DXGI_FORMAT>(fmt_info.format);
        if (dxgi_fmt == DXGI_FORMAT_D16_UNORM || dxgi_fmt == DXGI_FORMAT_D24_UNORM_S8_UINT ||
            dxgi_fmt == DXGI_FORMAT_D32_FLOAT || dxgi_fmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) {
            return false;
        }

        const std::uint32_t slices = (img.arrayed && type == 13u) ? std::min<std::uint32_t>(depth_field, 16u) : 1u;
        const std::uint32_t res_w = fmt_info.compressed ? ((width + 3u) & ~3u) : width;
        const std::uint32_t res_h = fmt_info.compressed ? ((height + 3u) & ~3u) : height;
        const TexKey tex_key{base, static_cast<std::uint32_t>(dxgi_fmt), res_w, res_h, tiling, slices};

        const auto write_tex_srv = [&](ID3D12Resource* res, bool rb_swap) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = dxgi_fmt;
            srv.Shader4ComponentMapping = GcnSwizzleMapping(dst_sel, rb_swap);
            if (img.arrayed) {
                srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                srv.Texture2DArray.MipLevels = 1;
                srv.Texture2DArray.ArraySize = slices;
            } else {
                srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                srv.Texture2D.MipLevels = 1;
            }
            device->Get()->CreateShaderResourceView(res, &srv, dst_cpu);
        };

        if (const auto it = tex_pool.find(tex_key); it != tex_pool.end()) {
            it->second.last_used_seq = ++target_use_seq;
            write_tex_srv(it->second.resource.Get(), it->second.rb_swap);
            return true;
        }

        const std::uint32_t width_e = fmt_info.compressed ? (res_w / 4u) : res_w;
        const std::uint32_t height_e = fmt_info.compressed ? (res_h / 4u) : res_h;
        const std::uint32_t raw_pitch_px = pitch_field >= res_w ? pitch_field : res_w;
        const std::uint32_t pitch_e = fmt_info.compressed ? ((raw_pitch_px + 3u) / 4u) : raw_pitch_px;
        const std::uint32_t esize = fmt_info.bytes_per_block;
        const std::uint32_t padded_h_e = (tiling == 8u) ? height_e : ((height_e + 7u) & ~7u);
        const std::uint64_t src_slice_bytes = static_cast<std::uint64_t>(pitch_e) * padded_h_e * esize;
        const std::uint64_t min_src_bytes = static_cast<std::uint64_t>(width_e) * height_e * esize;
        if (!hle_kernel_va_mapped(base, static_cast<std::size_t>(min_src_bytes))) return false;
        const std::uint64_t mapped_src_slice =
            hle_kernel_va_mapped(base, static_cast<std::size_t>(src_slice_bytes * slices)) ? src_slice_bytes : min_src_bytes;

        const std::uint32_t row_pitch = (width_e * esize + 255u) & ~255u;
        const std::uint64_t dst_slice_bytes = static_cast<std::uint64_t>(row_pitch) * height_e;
        const std::uint64_t aligned_dst_slice = (dst_slice_bytes + 511ull) & ~511ull;
        const std::uint64_t total_upload = aligned_dst_slice * slices;
        if (total_upload == 0 || total_upload > kTexUploadSliceBytes) return false;

        // Evict LRU cached textures if pool bounds are reached.
        const std::uint64_t gpu_bytes = EstimateTextureBytes(res_w, res_h, static_cast<std::uint32_t>(dxgi_fmt), slices);
        while (!tex_pool.empty() &&
               (tex_pool.size() >= kMaxCachedTextures || tex_pool_bytes + gpu_bytes > kMaxCachedTextureBytes)) {
            auto victim = tex_pool.end();
            for (auto it = tex_pool.begin(); it != tex_pool.end(); ++it) {
                if (victim == tex_pool.end() || it->second.last_used_seq < victim->second.last_used_seq) {
                    victim = it;
                }
            }
            if (victim == tex_pool.end()) break;
            const std::uint64_t retire_fence = batch_open ? (device->SubmittedValue() + 1ull) : device->SubmittedValue();
            if (tex_pool_bytes >= victim->second.gpu_bytes) tex_pool_bytes -= victim->second.gpu_bytes;
            retired_targets.push_back({std::move(victim->second.resource), victim->second.gpu_bytes, retire_fence});
            tex_pool.erase(victim);
        }

        std::uint64_t up_off = 0;
        if (!ReserveTexUpload(total_upload, &up_off)) return false;
        if (!device->Memory().Allocate(d3d12::Owner::kHeaps, gpu_bytes).ok) return false;

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = res_w;
        desc.Height = res_h;
        desc.DepthOrArraySize = static_cast<UINT16>(slices);
        desc.MipLevels = 1;
        desc.Format = dxgi_fmt;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;

        ComPtr<ID3D12Resource> tex;
        if (FAILED(device->Get()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                          D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                          IID_PPV_ARGS(tex.GetAddressOf())))) {
            device->Memory().Free(d3d12::Owner::kHeaps, gpu_bytes);
            return false;
        }

        const auto* src_base = reinterpret_cast<const std::uint8_t*>(static_cast<std::uintptr_t>(base));
        auto* dst_base = static_cast<std::uint8_t*>(tex_upload_mapped) + up_off;
        for (std::uint32_t s = 0; s < slices; ++s) {
            const std::uint64_t src_off = static_cast<std::uint64_t>(s) * mapped_src_slice;
            if (!hle_kernel_va_mapped(base + src_off, static_cast<std::size_t>(mapped_src_slice))) {
                std::memset(dst_base + s * aligned_dst_slice, 0, static_cast<std::size_t>(dst_slice_bytes));
                continue;
            }
            UntileTextureSlice(dst_base + s * aligned_dst_slice, row_pitch, src_base + src_off,
                               static_cast<std::size_t>(mapped_src_slice), tiling, width_e,
                               height_e, pitch_e, esize);
        }

        if (!BeginBatch()) {
            device->Memory().Free(d3d12::Owner::kHeaps, gpu_bytes);
            return false;
        }
        tex_up_slices_pending_mask |= (1u << ((up_off / kTexUploadSliceBytes) % kTexUploadSlices));
        ID3D12GraphicsCommandList* list = active_cmd.list.Get();
        for (std::uint32_t s = 0; s < slices; ++s) {
            D3D12_TEXTURE_COPY_LOCATION dst_loc{};
            dst_loc.pResource = tex.Get();
            dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst_loc.SubresourceIndex = s;
            D3D12_TEXTURE_COPY_LOCATION src_loc{};
            src_loc.pResource = tex_upload.Get();
            src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src_loc.PlacedFootprint.Offset = up_off + s * aligned_dst_slice;
            src_loc.PlacedFootprint.Footprint.Format = dxgi_fmt;
            src_loc.PlacedFootprint.Footprint.Width = res_w;
            src_loc.PlacedFootprint.Footprint.Height = res_h;
            src_loc.PlacedFootprint.Footprint.Depth = 1;
            src_loc.PlacedFootprint.Footprint.RowPitch = row_pitch;
            list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
        }
        const D3D12_RESOURCE_BARRIER post =
            TransitionBarrier(tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        list->ResourceBarrier(1, &post);

        write_tex_srv(tex.Get(), fmt_info.rb_swap);
        tex_pool_bytes += gpu_bytes;
        tex_pool.emplace(tex_key, TexEntry{std::move(tex), mapped_src_slice * slices, gpu_bytes,
                                           ++target_use_seq, fmt_info.rb_swap});
        if (milestone_tex < 16) {
            ++milestone_tex;
            LogMilestone(Level::kInfo, "guest graphics tex #%u: va=0x%llx %ux%ux%u dxgi=%u tiling=%u (%llu KiB)",
                         milestone_tex, static_cast<unsigned long long>(base), res_w, res_h, slices,
                         static_cast<unsigned>(dxgi_fmt), tiling,
                         static_cast<unsigned long long>((gpu_bytes + 1023ull) / 1024ull));
        }
        return true;
    }

    // Ring-buffered VS (stage 0) and PS (stage 1) space-1 resource binding:
    // resolves GX host-draw records + user SGPR paths for both V# buffers and T# images.
    std::uint32_t BindStageResources(std::uint32_t stage_idx, std::uint64_t stage_key,
                                     const NotedShader& shader_meta,
                                     const std::uint32_t user_data[16], const GxStageRecords* gx_stage,
                                     ID3D12Resource* const* bound_rtvs, std::uint32_t num_rtvs,
                                     std::uint64_t metadata_offset) {
        const std::uint32_t static_null_offset = arena_base + GuestHeapLayout::StageRegion(stage_idx);
        const bool paths_ok = compute->Paths().status() == d3d12::PathTableStatus::kOk;

        StageBindState& st = stage_state[stage_idx];
        const d3d12::BindingPlan* active_plans[GuestHeapLayout::kSpace1Count];
        std::uint32_t active_bindings[GuestHeapLayout::kSpace1Count];
        std::uint32_t planned = 0;
        if (paths_ok) {
            for (std::uint32_t binding = 0; binding < GuestHeapLayout::kSpace1Count; ++binding) {
                const d3d12::BindingPlan* plan = compute->Paths().Find(stage_key, binding);
                if (plan == nullptr) continue;
                active_plans[planned] = plan;
                active_bindings[planned] = binding;
                ++planned;
            }
        }

        if (st.slice.valid()) {
            RetireSlice(st.slice);
            st.slice = {};
        }
        st.srv_copies.clear();
        st.rt_srv_resources.clear();
        st.cb_stride.fill(0);
        st.cb_w3.fill(0);
        st.cb_valid = 0;
        st.key = stage_key;
        std::memcpy(st.user_data.data(), user_data, sizeof(st.user_data));

        if (planned == 0 && shader_meta.images.empty()) {
            st.srv_ring_gen = compute->SrvRingGeneration();
            st.valid = true;
            return static_null_offset;
        }

        const d3d12::DescriptorSlice new_slice = AllocateSpace1Slice();
        if (!new_slice.valid()) {
            st.valid = false;
            return UINT32_MAX;
        }

        for (std::uint32_t i = 0; i < planned; ++i) {
            const d3d12::BindingPlan* plan = active_plans[i];
            const std::uint32_t binding = active_bindings[i];
            d3d12::GuestHeapSlot slot{};
            const d3d12::GuestRangeKind kind = d3d12::GuestRangeKind::kSrv;
            if (!d3d12::GuestHeapSlotFor(GuestStage::kGraphics, kind, binding, d3d12::kGuestParamsSpace, &slot)) {
                ++counts.bindings_refused;
                continue;
            }
            const d3d12::BindingWrite write = DecideStageBufferWrite(*plan, user_data, gx_stage);
            switch (write.verdict) {
            case d3d12::BindingVerdict::kNull:
                ++counts.bindings_null;
                break;
            case d3d12::BindingVerdict::kWrite: {
                if (binding < gcn::kBindingStorageBuffer0 || binding >= gcn::kBindingStorageBuffer0 + gcn::kMaxBuffers ||
                    memory->EnsureRange(write.view.base, write.view.bytes) != d3d12::Status::kOk) {
                    RetireSlice(new_slice);
                    return UINT32_MAX;
                }
                const auto buf_idx = binding - gcn::kBindingStorageBuffer0;
                if ((shader_meta.cb_ranged_mask & (1u << buf_idx)) != 0) {
                    st.cb_stride[buf_idx] = write.dwords;
                } else if ((shader_meta.cb_indexed_mask & (1u << buf_idx)) != 0) {
                    st.cb_stride[buf_idx] = write.view.stride;
                } else {
                    st.cb_stride[buf_idx] = write.view.stride != 0 ? write.view.stride : write.dwords;
                }
                st.cb_w3[buf_idx] = write.view.word3;
                st.cb_valid |= (1u << buf_idx);
                const auto header = d3d12::BufferHeaderFor(write);
                std::memcpy(static_cast<std::uint8_t*>(params_mapped) + metadata_offset + buf_idx * d3d12::kGuestBufferHeaderBytes, &header, sizeof(header));
                D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                srv.Format = DXGI_FORMAT_R32_TYPELESS;
                srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                srv.Buffer.FirstElement = static_cast<UINT>((metadata_offset + buf_idx * d3d12::kGuestBufferHeaderBytes) / 4);
                srv.Buffer.NumElements = 4;
                srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                device->Get()->CreateShaderResourceView(params.Get(), &srv, VisibleCpu(new_slice.offset + slot.index));
                ++counts.bindings_written;
                break;
            }
            default:
                ++counts.bindings_refused;
                if (logged_binding_refusals.insert(stage_key ^ binding).second) {
                    LogMessage(Level::kWarn, "guest graphics: key %016llx binding %u refused: %s",
                               static_cast<unsigned long long>(stage_key), binding,
                               d3d12::BindingWriteLine(write).c_str());
                }
                break;
            }
        }

        // Bind sampled 2D / 2DArray textures and aliased render targets at t16..t47 (space1).
        for (const ImagePlan& img : shader_meta.images) {
            if (img.storage) continue;
            d3d12::GuestHeapSlot slot{};
            if (!d3d12::GuestHeapSlotFor(GuestStage::kGraphics, d3d12::GuestRangeKind::kSrv, img.binding,
                                         d3d12::kGuestParamsSpace, &slot)) {
                continue;
            }
            const std::uint32_t ndw = img.r128 ? 4u : 8u;
            std::uint32_t tw[8] = {};
            bool resolved = gx_stage != nullptr && ResolveGxRecord(img.path, *gx_stage, ndw, tw);
            if (!resolved) {
                resolved = d3d12::ResolvePath(img.path, user_data, ndw, ReadGuestMemory, nullptr, tw).verdict ==
                           d3d12::PathVerdict::kResolved;
            }
            if (!resolved) continue;
            ID3D12Resource* rt_srv = nullptr;
            if (EnsureSampledTexture(img, tw, bound_rtvs, num_rtvs, VisibleCpu(new_slice.offset + slot.index),
                                     &rt_srv)) {
                ++counts.bindings_srv;
                if (rt_srv != nullptr) {
                    bool seen = false;
                    for (ID3D12Resource* existing : st.rt_srv_resources) {
                        if (existing == rt_srv) {
                            seen = true;
                            break;
                        }
                    }
                    if (!seen) st.rt_srv_resources.push_back(rt_srv);
                }
            }
        }

        st.slice = new_slice;
        st.srv_ring_gen = compute->SrvRingGeneration();
        st.valid = true;
        return st.slice.offset;
    }

    template <typename PoolMap>
    static auto FindCompatibleTarget(PoolMap& pool, std::uint64_t va, std::uint32_t format,
                                     std::uint32_t width, std::uint32_t height) {
        const TargetKey exact{va, format, width, height};
        if (auto it = pool.find(exact); it != pool.end()) return it;
        const std::uint32_t aligned_h = (height + 63u) & ~63u;
        auto best = pool.end();
        for (auto it = pool.begin(); it != pool.end(); ++it) {
            if (it->first.va == va && it->first.format == format && it->first.width == width &&
                ((it->first.height + 63u) & ~63u) == aligned_h) {
                if (best == pool.end() || it->second.last_used_seq > best->second.last_used_seq) {
                    best = it;
                }
            }
        }
        return best;
    }

    // Resolves or creates a native 2D RTV texture for a guest DrawTarget.
    bool EnsureRenderTarget(const DrawTarget& t, bool mark_rendered, D3D12_CPU_DESCRIPTOR_HANDLE* out_handle,
                            ID3D12Resource** out_resource = nullptr) {
        if (t.width == 0 || t.height == 0 || t.width > 8192 || t.height > 8192 || t.format == 0) return false;
        if (const auto it = FindCompatibleTarget(rtv_pool, t.base, t.format, t.width, t.height);
            it != rtv_pool.end()) {
            it->second.last_used_seq = ++target_use_seq;
            if (mark_rendered) it->second.gpu_rendered = true;
            *out_handle = RtvCpu(it->second.slot);
            if (out_resource != nullptr) *out_resource = it->second.resource.Get();
            return true;
        }
        const TargetKey key{t.base, t.format, t.width, t.height};
        // Evict LRU if all kMaxRtvs slots are occupied.
        if (free_rtv_slots.empty()) {
            auto victim = rtv_pool.end();
            for (auto it = rtv_pool.begin(); it != rtv_pool.end(); ++it) {
                if (victim == rtv_pool.end() || it->second.last_used_seq < victim->second.last_used_seq) {
                    victim = it;
                }
            }
            if (victim == rtv_pool.end()) return false;
            FlushBatch();
            if (!d3d12::WaitForRetirement(*device, last_draw_fence)) return false;
            const std::uint32_t reused_slot = victim->second.slot;
            retired_targets.push_back({std::move(victim->second.resource), victim->second.bytes,
                                       device->SubmittedValue()});
            rtv_pool.erase(victim);
            free_rtv_slots.push_back(reused_slot);
        }
        const std::uint64_t bytes = EstimateTextureBytes(t.width, t.height, t.format);
        if (!device->Memory().Allocate(d3d12::Owner::kHeaps, bytes).ok) return false;

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = t.width;
        desc.Height = t.height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = static_cast<DXGI_FORMAT>(t.format);
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        D3D12_CLEAR_VALUE clear{};
        clear.Format = desc.Format;
        clear.Color[0] = clear.Color[1] = clear.Color[2] = 0.0f;
        clear.Color[3] = 1.0f;

        ComPtr<ID3D12Resource> res;
        if (FAILED(device->Get()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                          D3D12_RESOURCE_STATE_RENDER_TARGET, &clear,
                                                          IID_PPV_ARGS(res.GetAddressOf())))) {
            device->Memory().Free(d3d12::Owner::kHeaps, bytes);
            return false;
        }
        const std::uint32_t slot = free_rtv_slots.back();
        free_rtv_slots.pop_back();
        D3D12_RENDER_TARGET_VIEW_DESC rtv{};
        rtv.Format = desc.Format;
        rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        ID3D12Resource* raw_res = res.Get();
        device->Get()->CreateRenderTargetView(raw_res, &rtv, RtvCpu(slot));
        rtv_pool.emplace(key, TargetEntry{std::move(res), slot, bytes, ++target_use_seq, mark_rendered});
        ++counts.targets_created;
        *out_handle = RtvCpu(slot);
        if (out_resource != nullptr) *out_resource = raw_res;
        return true;
    }

    // Resolves or creates a native 2D DSV texture for a guest depth target.
    bool EnsureDepthTarget(std::uint64_t depth_va, std::uint32_t format, std::uint32_t width, std::uint32_t height,
                           D3D12_CPU_DESCRIPTOR_HANDLE* out_handle) {
        if (width == 0 || height == 0 || width > 8192 || height > 8192 || format == 0) return false;
        if (const auto it = FindCompatibleTarget(dsv_pool, depth_va, format, width, height);
            it != dsv_pool.end()) {
            it->second.last_used_seq = ++target_use_seq;
            *out_handle = DsvCpu(it->second.slot);
            return true;
        }
        const TargetKey key{depth_va, format, width, height};
        if (free_dsv_slots.empty()) {
            auto victim = dsv_pool.end();
            for (auto it = dsv_pool.begin(); it != dsv_pool.end(); ++it) {
                if (victim == dsv_pool.end() || it->second.last_used_seq < victim->second.last_used_seq) {
                    victim = it;
                }
            }
            if (victim == dsv_pool.end()) return false;
            FlushBatch();
            if (!d3d12::WaitForRetirement(*device, last_draw_fence)) return false;
            const std::uint32_t reused_slot = victim->second.slot;
            retired_targets.push_back({std::move(victim->second.resource), victim->second.bytes,
                                       device->SubmittedValue()});
            dsv_pool.erase(victim);
            free_dsv_slots.push_back(reused_slot);
        }
        const std::uint64_t bytes = EstimateTextureBytes(width, height, format);
        if (!device->Memory().Allocate(d3d12::Owner::kHeaps, bytes).ok) return false;

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = static_cast<DXGI_FORMAT>(format);
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE clear{};
        clear.Format = desc.Format;
        clear.DepthStencil.Depth = 1.0f;
        clear.DepthStencil.Stencil = 0;

        ComPtr<ID3D12Resource> res;
        if (FAILED(device->Get()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                          D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear,
                                                          IID_PPV_ARGS(res.GetAddressOf())))) {
            device->Memory().Free(d3d12::Owner::kHeaps, bytes);
            return false;
        }
        const std::uint32_t slot = free_dsv_slots.back();
        free_dsv_slots.pop_back();
        D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
        dsv.Format = desc.Format;
        dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dsv.Flags = D3D12_DSV_FLAG_NONE;
        device->Get()->CreateDepthStencilView(res.Get(), &dsv, DsvCpu(slot));
        dsv_pool.emplace(key, TargetEntry{std::move(res), slot, bytes, ++target_use_seq, false});
        ++counts.targets_created;
        *out_handle = DsvCpu(slot);
        return true;
    }

    // Fallback stage metadata + key computation when NoteShaderCreated did not
    // observe the Sony Shdr container before the first draw.
    const NotedShader* FallbackStageInfo(int stage, const ExtractedProgram& prog_data, const DrawIdentity& id,
                                         std::span<const FetchElement> fetch_elems) {
        const std::uint32_t rsrc1 = stage == 0 ? id.vs.rsrc1 : id.ps.rsrc1;
        const std::uint32_t rsrc2 = stage == 0 ? id.vs.rsrc2 : id.ps.rsrc2;
        const std::uint32_t mask = stage == 0 ? id.vs_out_cntl : id.ps_input_ena;
        std::uint64_t elem_fp = 0;
        if (stage == 0 && !fetch_elems.empty()) {
            elem_fp = bbx::Fnv1a64(std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t*>(fetch_elems.data()),
                fetch_elems.size() * sizeof(FetchElement)));
        }
        const FallbackKey cache_id{stage, prog_data.hash, rsrc1, rsrc2, mask, elem_fp};
        if (const auto it = fallback_keys.find(cache_id); it != fallback_keys.end()) return &it->second;

        NotedShader info{};
        info.stage = stage;
        const gcn::Program decoded = gcn::decode(prog_data.words.data(), prog_data.words.size());
        if (!decoded.errors.empty()) {
            return &fallback_keys.emplace(cache_id, std::move(info)).first->second;
        }
        gcn::TranslateOptions opts;
        opts.stage = stage == 0 ? gcn::Stage::Vertex : gcn::Stage::Pixel;
        opts.rsrc1 = rsrc1;
        opts.rsrc2 = rsrc2;
        opts.vs_out_cntl = stage == 0 ? id.vs_out_cntl : 0;
        opts.ps_input_ena = stage == 1 ? id.ps_input_ena : 0;
        if (stage == 0 && !fetch_elems.empty()) {
            opts.vertex_formats_from_params = true;
            for (std::size_t k = 0; k < fetch_elems.size() && k < 16; ++k) {
                gcn::VertexElement ve{};
                ve.location = static_cast<std::uint32_t>(k);
                ve.vdata = fetch_elems[k].vdata;
                ve.count = fetch_elems[k].count;
                opts.vertex_input.push_back(ve);
                info.elem_vdata[k] = fetch_elems[k].vdata;
                info.elem_comps[k] = fetch_elems[k].count;
            }
            info.element_count = static_cast<std::uint32_t>(opts.vertex_input.size());
            info.formats_from_params = true;
        }
        const gcn::TranslateResult tr = gcn::translate(decoded, opts);
        if (!tr.errors.empty()) {
            return &fallback_keys.emplace(cache_id, std::move(info)).first->second;
        }
        ConsoleStageKey key;
        key.stage = stage == 0 ? Stage::kVertex : Stage::kPixel;
        key.rsrc1 = rsrc1;
        key.rsrc2 = rsrc2;
        key.mask = mask;
        key.early_fragment_tests = false;
        if (stage == 0 && !opts.vertex_input.empty()) {
            key.formats_from_params = true;
            for (const gcn::VertexElement& ve : opts.vertex_input) {
                key.elements.push_back(d3d12::ConsoleVertexElementWord(ve.location, ve.vdata, ve.count, true));
            }
        }
        for (const gcn::PredictedImage& img : gcn::predict_image_dims(decoded, tr)) {
            key.dims.push_back((img.dim << 1) | (img.arrayed ? 1u : 0u));
        }
        key.sampler_modes.assign(tr.samplers.size(), 0);
        if (stage == 1 && !tr.ps_inputs.empty()) {
            std::uint32_t max_in = 0;
            for (const std::uint32_t idx : tr.ps_inputs) {
                if (idx > max_in) max_in = idx;
            }
            key.input_map.resize(max_in + 1);
            for (std::uint32_t i = 0; i <= max_in; ++i) {
                const std::uint32_t cntl = i < 32 ? id.ps_input_cntl[i] : i;
                key.input_map[i] = static_cast<std::uint8_t>(cntl & 0x1fu);
                if ((cntl & (1u << 10)) != 0 && i < 32) key.flat_mask |= (1u << i);
            }
        }
        info.key = d3d12::ConsoleStageKeyOf(prog_data.words, key);
        BuildBufferMasks(tr, &info.cb_ranged_mask, &info.cb_indexed_mask);
        info.images = BuildImagePlans(tr);
        return &fallback_keys.emplace(cache_id, std::move(info)).first->second;
    }

    ID3D12PipelineState* EnsureGraphicsPso(const PsoKey& pso_key, const d3d12::BakedBlob& vs_blob,
                                           const d3d12::BakedBlob* ps_blob, std::uint32_t vs_elements,
                                           std::span<const std::uint32_t> input_formats,
                                           const DrawIdentity& id, const DrawTopologyInfo& topo) {
        const PsoMapKey map_key{pso_key.lo, pso_key.hi};
        if (const auto it = pso_objects.find(map_key); it != pso_objects.end()) {
            (void)psos->Acquire(pso_key, ++clock);
            return it->second;
        }
        if (device == nullptr || device->Get() == nullptr || root == nullptr) {
            return nullptr;
        }
        ID3D12Device* const dev_ptr = device->Get();
        ID3D12RootSignature* const root_ptr = root;
        std::vector<std::uint8_t> vs_dxil(vs_blob.raw_size);
        std::vector<std::uint8_t> ps_dxil(ps_blob != nullptr ? ps_blob->raw_size : 0u);
        bool inflate_ok = false;
        ID3D12PipelineState* pso = nullptr;
        HRESULT hr = E_FAIL;
        std::uint64_t pso_elapsed_us = 0;

        // Release gpu_mutex across zlib Inflate + free-threaded
        // ID3D12Device::CreateGraphicsPipelineState so cold PSO compilation
        // NEVER stalls D3d12Session::Present() or triggers the 3,500 ms watchdog.
        {
            if (unlock_gpu_mutex != nullptr && relock_gpu_mutex != nullptr) {
                unlock_gpu_mutex(gpu_mutex_ctx);
            }
            struct ScopedRelock {
                Impl& self;
                ~ScopedRelock() {
                    if (self.unlock_gpu_mutex != nullptr && self.relock_gpu_mutex != nullptr) {
                        self.relock_gpu_mutex(self.gpu_mutex_ctx);
                    }
                }
            } relock{*this};

            inflate_ok = Inflate(vs_blob, &vs_dxil) && (ps_blob == nullptr || Inflate(*ps_blob, &ps_dxil));
            if (inflate_ok) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root_ptr;
        desc.VS.pShaderBytecode = vs_dxil.data();
        desc.VS.BytecodeLength = vs_dxil.size();
        if (ps_blob != nullptr && !ps_dxil.empty()) {
            desc.PS.pShaderBytecode = ps_dxil.data();
            desc.PS.BytecodeLength = ps_dxil.size();
        }

        // Vertex input elements match `gcn/hlsl.cpp`'s `uint4 ... : INn` semantics.
        std::array<D3D12_INPUT_ELEMENT_DESC, 16> input_elements{};
        const std::uint32_t elem_count = vs_elements > 16u ? 16u : vs_elements;
        for (std::uint32_t k = 0; k < elem_count; ++k) {
            const std::uint32_t fmt =
                (k < input_formats.size() && input_formats[k] != 0) ? input_formats[k]
                                                                    : static_cast<std::uint32_t>(DXGI_FORMAT_R32G32B32A32_UINT);
            input_elements[k].SemanticName = "IN";
            input_elements[k].SemanticIndex = k;
            input_elements[k].Format = static_cast<DXGI_FORMAT>(fmt);
            input_elements[k].InputSlot = k;
            input_elements[k].AlignedByteOffset = 0;
            input_elements[k].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
            input_elements[k].InstanceDataStepRate = 0;
        }
        desc.InputLayout.pInputElementDescs = elem_count > 0 ? input_elements.data() : nullptr;
        desc.InputLayout.NumElements = elem_count;

        // MRT formats (preserve slot indices; gaps remain DXGI_FORMAT_UNKNOWN).
        for (std::uint32_t i = 0; i < 8; ++i) desc.RTVFormats[i] = DXGI_FORMAT_UNKNOWN;
        std::uint32_t num_rtvs = 0;
        for (std::uint32_t i = 0; i < id.target_count && i < 8; ++i) {
            const DrawTarget& t = id.targets[i];
            if (t.index < 8) {
                desc.RTVFormats[t.index] = static_cast<DXGI_FORMAT>(t.format);
                if (t.index + 1 > num_rtvs) num_rtvs = t.index + 1;
            }
        }
        desc.NumRenderTargets = num_rtvs;
        const bool active_dsv = id.has_active_depth_target();
        desc.DSVFormat = active_dsv ? static_cast<DXGI_FORMAT>(id.depth_format) : DXGI_FORMAT_UNKNOWN;

        const auto is_integer_format = [](DXGI_FORMAT fmt) noexcept {
            switch (static_cast<bbx::d3d12::DxgiFormat>(fmt)) {
                case bbx::d3d12::DxgiFormat::kR32G32B32A32Uint:
                case bbx::d3d12::DxgiFormat::kR32G32B32A32Sint:
                case bbx::d3d12::DxgiFormat::kR32G32B32Uint:
                case bbx::d3d12::DxgiFormat::kR32G32B32Sint:
                case bbx::d3d12::DxgiFormat::kR16G16B16A16Uint:
                case bbx::d3d12::DxgiFormat::kR16G16B16A16Sint:
                case bbx::d3d12::DxgiFormat::kR32G32Uint:
                case bbx::d3d12::DxgiFormat::kR32G32Sint:
                case bbx::d3d12::DxgiFormat::kR10G10B10A2Uint:
                case bbx::d3d12::DxgiFormat::kR8G8B8A8Uint:
                case bbx::d3d12::DxgiFormat::kR8G8B8A8Sint:
                case bbx::d3d12::DxgiFormat::kR16G16Uint:
                case bbx::d3d12::DxgiFormat::kR16G16Sint:
                case bbx::d3d12::DxgiFormat::kR32Uint:
                case bbx::d3d12::DxgiFormat::kR32Sint:
                case bbx::d3d12::DxgiFormat::kR8G8Uint:
                case bbx::d3d12::DxgiFormat::kR8G8Sint:
                case bbx::d3d12::DxgiFormat::kR16Uint:
                case bbx::d3d12::DxgiFormat::kR16Sint:
                case bbx::d3d12::DxgiFormat::kR8Uint:
                case bbx::d3d12::DxgiFormat::kR8Sint:
                    return true;
                default:
                    return false;
            }
        };

        // Blend state (Guard G4 compliant: DrawBlendFactor excludes constant factors).
        // D3D12 forbids BlendEnable == TRUE on UNKNOWN or integer RTV formats.
        desc.BlendState.AlphaToCoverageEnable = FALSE;
        bool independent_blend = false;
        for (std::uint32_t i = 0; i < 8; ++i) {
            const auto& b = id.blend[i];
            auto& rt = desc.BlendState.RenderTarget[i];
            const bool can_blend =
                desc.RTVFormats[i] != DXGI_FORMAT_UNKNOWN && !is_integer_format(desc.RTVFormats[i]);
            rt.BlendEnable = (b.enable && can_blend) ? TRUE : FALSE;
            rt.LogicOpEnable = FALSE;
            rt.SrcBlend = ToD3d12Blend(b.src_color);
            rt.DestBlend = ToD3d12Blend(b.dst_color);
            rt.BlendOp = ToD3d12BlendOp(b.color_op);
            rt.SrcBlendAlpha = ToD3d12Blend(b.src_alpha);
            rt.DestBlendAlpha = ToD3d12Blend(b.dst_alpha);
            rt.BlendOpAlpha = ToD3d12BlendOp(b.alpha_op);
            rt.RenderTargetWriteMask = b.write_mask;
            if (i > 0) {
                const auto& r0 = desc.BlendState.RenderTarget[0];
                if (rt.BlendEnable != r0.BlendEnable || rt.SrcBlend != r0.SrcBlend || rt.DestBlend != r0.DestBlend ||
                    rt.BlendOp != r0.BlendOp || rt.SrcBlendAlpha != r0.SrcBlendAlpha ||
                    rt.DestBlendAlpha != r0.DestBlendAlpha || rt.BlendOpAlpha != r0.BlendOpAlpha ||
                    rt.RenderTargetWriteMask != r0.RenderTargetWriteMask) {
                    independent_blend = true;
                }
            }
        }
        desc.BlendState.IndependentBlendEnable = independent_blend ? TRUE : FALSE;

        // Rasterizer state.
        desc.RasterizerState.FillMode = id.raster.wireframe ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
        if (id.raster.cull_front && id.raster.cull_back) {
            desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        } else if (id.raster.cull_front) {
            desc.RasterizerState.CullMode = D3D12_CULL_MODE_FRONT;
        } else if (id.raster.cull_back) {
            desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        } else {
            desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        }
        desc.RasterizerState.FrontCounterClockwise = id.raster.front_cw ? FALSE : TRUE;
        desc.RasterizerState.DepthClipEnable = id.raster.depth_clip ? TRUE : FALSE;

        // Depth-stencil state (strictly gated on active_dsv so DSVFormat==UNKNOWN never enables depth/stencil).
        const bool has_stencil_plane =
            active_dsv &&
            (id.depth_format == static_cast<std::uint32_t>(bbx::d3d12::DxgiFormat::kD24UnormS8Uint) ||
             id.depth_format == static_cast<std::uint32_t>(bbx::d3d12::DxgiFormat::kD32FloatS8X24Uint));
        desc.DepthStencilState.DepthEnable =
            (active_dsv && id.depth_stencil.depth_test) ? TRUE : FALSE;
        desc.DepthStencilState.DepthWriteMask =
            (active_dsv && id.depth_stencil.depth_write_enable) ? D3D12_DEPTH_WRITE_MASK_ALL
                                                               : D3D12_DEPTH_WRITE_MASK_ZERO;
        desc.DepthStencilState.DepthFunc = ToD3d12Compare(id.depth_stencil.depth_func);
        desc.DepthStencilState.StencilEnable =
            (has_stencil_plane && id.depth_stencil.stencil_enable) ? TRUE : FALSE;
        desc.DepthStencilState.StencilReadMask = id.depth_stencil.stencil_read_mask;
        desc.DepthStencilState.StencilWriteMask = id.depth_stencil.stencil_write_mask;
        desc.DepthStencilState.FrontFace = ToD3d12StencilFace(id.depth_stencil.front);
        desc.DepthStencilState.BackFace = ToD3d12StencilFace(
            id.depth_stencil.backface_enable ? id.depth_stencil.back : id.depth_stencil.front);

        desc.PrimitiveTopologyType = ToD3d12TopologyType(topo.type);
        desc.SampleMask = 0xFFFFFFFFu;
        desc.SampleDesc.Count = 1;
        desc.SampleDesc.Quality = 0;

        // Timed: a first draw whose PSO build costs 120 ms inside the driver is a
        // frame the TV noticed, and the frame diagnostic names it.
        const auto pso_started = std::chrono::steady_clock::now();
        hr = dev_ptr->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso));
        pso_elapsed_us = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - pso_started)
                .count());
            }
        }

        if (device == nullptr || device->Halted()) {
            if (pso != nullptr) pso->Release();
            ++counts.halted;
            return nullptr;
        }
        if (!inflate_ok) {
            if (pso != nullptr) pso->Release();
            ++counts.bad_blob;
            return nullptr;
        }
        last_pso_us = pso_elapsed_us;
        diag_pso_us.store(pso_elapsed_us, std::memory_order_relaxed);
        if (FAILED(hr) || pso == nullptr) {
            ++counts.bad_pso;
            failed_psos.insert(map_key);
            if (logged_pso_failures.insert(pso_key.lo ^ pso_key.hi).second) {
                LogMessage(Level::kError, "guest graphics: CreateGraphicsPipelineState failed (hr=0x%08lx) for %016llx",
                           static_cast<unsigned long>(hr), static_cast<unsigned long long>(pso_key.lo));
            }
            return nullptr;
        }
        if (const auto it = pso_objects.find(map_key); it != pso_objects.end()) {
            pso->Release();
            (void)psos->Acquire(pso_key, ++clock);
            return it->second;
        }
        ++counts.created_psos;
        if (milestone_psos < 20) {
            ++milestone_psos;
            LogMilestone(Level::kInfo, "guest graphics PSO #%u: key=%016llx:%016llx rtvs=%u dsv=0x%x elems=%u (%llu us)",
                         milestone_psos, static_cast<unsigned long long>(pso_key.lo),
                         static_cast<unsigned long long>(pso_key.hi), id.target_count,
                         id.has_active_depth_target() ? id.depth_format : 0u, vs_elements,
                         static_cast<unsigned long long>(pso_elapsed_us));
        }
        const std::uint64_t estimated_bytes = static_cast<std::uint64_t>(vs_dxil.size() + ps_dxil.size() + 65536);
        const std::vector<PsoKey> evicted = psos->Insert(pso_key, pso_key.lo ^ pso_key.hi, estimated_bytes, ++clock);
        const std::uint64_t retire_fence = device->SubmittedValue();
        for (const PsoKey& gone : evicted) {
            const PsoMapKey gone_key{gone.lo, gone.hi};
            if (const auto it = pso_objects.find(gone_key); it != pso_objects.end()) {
                if (batch_open) {
                    batch_retired_psos.push_back(it->second);
                } else {
                    retired_psos.push_back({it->second, retire_fence});
                }
                pso_objects.erase(it);
                ++counts.evicted_psos;
            }
        }
        pso_objects.emplace(map_key, pso);
        return pso;
    }
};

GuestGraphics::GuestGraphics() : impl_(std::make_unique<Impl>()) {}
GuestGraphics::~GuestGraphics() { Destroy(); }

d3d12::Status GuestGraphics::Create(d3d12::Device& device, d3d12::PipelineSet& pipelines,
                                    d3d12::GuestMemory& memory, GuestCompute& compute,
                                    d3d12::DescriptorRing* descriptor_ring,
                                    std::uint32_t arena_base, std::uint32_t sampler_base) {
    if (impl_ == nullptr) return d3d12::Status::kUnavailable;
    Impl& impl = *impl_;
    impl.device = &device;
    impl.pipelines = &pipelines;
    impl.memory = &memory;
    impl.compute = &compute;
    impl.descriptor_ring = descriptor_ring;
    impl.root = pipelines.GuestRootSignature(GuestStage::kGraphics);
    impl.arena_base = arena_base;
    impl.sampler_base = sampler_base;
    impl.cbv_stride = device.CbvSrvUavStride();
    impl.sampler_stride = device.SamplerStride();
    impl.rtv_stride = device.RtvStride();
    impl.dsv_stride = device.DsvStride();
    if (impl.root == nullptr) {
        LogMessage(Level::kWarn, "guest graphics: no graphics root signature; draws will be refused");
        return d3d12::Status::kUnavailable;
    }

    // Private RTV and DSV descriptor heaps for guest draw targets.
    // Slot 0 of rtv_heap is reserved for a null RTV descriptor so MRT slot gaps
    // never pass a zero CPU descriptor handle to OMSetRenderTargets.
    D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{};
    rtv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_desc.NumDescriptors = Impl::kMaxRtvs + 1;
    rtv_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(device.Get()->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(impl.rtv_heap.GetAddressOf())))) {
        LogMessage(Level::kError, "guest graphics: RTV descriptor heap creation failed");
        return d3d12::Status::kOutOfMemory;
    }
    D3D12_RENDER_TARGET_VIEW_DESC null_rtv_view{};
    null_rtv_view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    null_rtv_view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    impl.null_rtv_cpu = impl.RtvCpu(0);
    device.Get()->CreateRenderTargetView(nullptr, &null_rtv_view, impl.null_rtv_cpu);

    D3D12_DESCRIPTOR_HEAP_DESC dsv_desc{};
    dsv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dsv_desc.NumDescriptors = Impl::kMaxDsvs;
    dsv_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(device.Get()->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(impl.dsv_heap.GetAddressOf())))) {
        LogMessage(Level::kError, "guest graphics: DSV descriptor heap creation failed");
        return d3d12::Status::kOutOfMemory;
    }
    impl.free_rtv_slots.clear();
    for (std::uint32_t i = Impl::kMaxRtvs; i > 0; --i) impl.free_rtv_slots.push_back(i);
    impl.free_dsv_slots.clear();
    for (std::uint32_t i = Impl::kMaxDsvs; i > 0; --i) impl.free_dsv_slots.push_back(i - 1);

    // StageParams 4-slice upload ring (VS + PS root CBVs, 3 MiB total).
    D3D12_HEAP_PROPERTIES upload_heap{};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC buf_desc{};
    buf_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf_desc.Width = static_cast<UINT64>(Impl::kParamSlots) * d3d12::kStageParamsBytes;
    buf_desc.Height = 1;
    buf_desc.DepthOrArraySize = 1;
    buf_desc.MipLevels = 1;
    buf_desc.SampleDesc.Count = 1;
    buf_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device.Get()->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &buf_desc,
                                                     D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                     IID_PPV_ARGS(impl.params.GetAddressOf())))) {
        LogMessage(Level::kError, "guest graphics: StageParams upload ring creation failed");
        return d3d12::Status::kOutOfMemory;
    }
    if (FAILED(impl.params->Map(0, nullptr, &impl.params_mapped))) return d3d12::Status::kOutOfMemory;

    // DEFAULT-heap index staging ring (COPY_DEST resting state, 4 x 1 MiB).
    D3D12_HEAP_PROPERTIES default_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC ib_desc = buf_desc;
    ib_desc.Width = Impl::kIndexStagingBytes;
    if (device.Memory().Allocate(d3d12::Owner::kHeaps, Impl::kIndexStagingBytes).ok) {
        if (SUCCEEDED(device.Get()->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &ib_desc,
                                                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                            IID_PPV_ARGS(impl.index_staging.GetAddressOf())))) {
            impl.index_staging_budgeted = true;
        } else {
            device.Memory().Free(d3d12::Owner::kHeaps, Impl::kIndexStagingBytes);
        }
    }

    // UPLOAD-heap index ring (4 x 1 MiB) for CPU-mapped index buffers.
    D3D12_RESOURCE_DESC ib_up_desc = buf_desc;
    ib_up_desc.Width = Impl::kIndexUploadBytes;
    if (device.Memory().Allocate(d3d12::Owner::kHeaps, Impl::kIndexUploadBytes).ok) {
        if (SUCCEEDED(device.Get()->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &ib_up_desc,
                                                            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                            IID_PPV_ARGS(impl.index_upload.GetAddressOf()))) &&
            SUCCEEDED(impl.index_upload->Map(0, nullptr, &impl.index_upload_mapped))) {
            impl.index_upload_budgeted = true;
        } else {
            impl.index_upload.Reset();
            impl.index_upload_mapped = nullptr;
            device.Memory().Free(d3d12::Owner::kHeaps, Impl::kIndexUploadBytes);
        }
    }

    // DEFAULT-heap vertex staging ring (COPY_DEST resting state, 4 x 4 MiB).
    D3D12_RESOURCE_DESC vb_desc = buf_desc;
    vb_desc.Width = Impl::kVertexStagingBytes;
    if (device.Memory().Allocate(d3d12::Owner::kHeaps, Impl::kVertexStagingBytes).ok) {
        if (SUCCEEDED(device.Get()->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &vb_desc,
                                                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                            IID_PPV_ARGS(impl.vertex_staging.GetAddressOf())))) {
            impl.vertex_staging_budgeted = true;
        } else {
            device.Memory().Free(d3d12::Owner::kHeaps, Impl::kVertexStagingBytes);
        }
    }

    // UPLOAD-heap vertex ring (4 x 4 MiB) + 64-byte zero vertex fallback buffer.
    D3D12_RESOURCE_DESC vb_up_desc = buf_desc;
    vb_up_desc.Width = Impl::kVertexUploadBytes;
    if (device.Memory().Allocate(d3d12::Owner::kHeaps, Impl::kVertexUploadBytes).ok) {
        if (SUCCEEDED(device.Get()->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &vb_up_desc,
                                                            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                            IID_PPV_ARGS(impl.vertex_upload.GetAddressOf()))) &&
            SUCCEEDED(impl.vertex_upload->Map(0, nullptr, &impl.vertex_upload_mapped))) {
            impl.vertex_upload_budgeted = true;
        } else {
            impl.vertex_upload.Reset();
            impl.vertex_upload_mapped = nullptr;
            device.Memory().Free(d3d12::Owner::kHeaps, Impl::kVertexUploadBytes);
        }
    }

    D3D12_RESOURCE_DESC zero_vb_desc = buf_desc;
    zero_vb_desc.Width = 64;
    if (SUCCEEDED(device.Get()->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &zero_vb_desc,
                                                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                        IID_PPV_ARGS(impl.zero_vb.GetAddressOf())))) {
        void* zero_ptr = nullptr;
        if (SUCCEEDED(impl.zero_vb->Map(0, nullptr, &zero_ptr)) && zero_ptr != nullptr) {
            std::memset(zero_ptr, 0, 64);
            impl.zero_vb->Unmap(0, nullptr);
        }
    }

    // UPLOAD-heap texture untile ring (4 x 4 MiB).
    D3D12_RESOURCE_DESC tex_up_desc = buf_desc;
    tex_up_desc.Width = Impl::kTexUploadBytes;
    if (device.Memory().Allocate(d3d12::Owner::kHeaps, Impl::kTexUploadBytes).ok) {
        if (SUCCEEDED(device.Get()->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &tex_up_desc,
                                                            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                            IID_PPV_ARGS(impl.tex_upload.GetAddressOf()))) &&
            SUCCEEDED(impl.tex_upload->Map(0, nullptr, &impl.tex_upload_mapped))) {
            impl.tex_upload_budgeted = true;
        } else {
            impl.tex_upload.Reset();
            impl.tex_upload_mapped = nullptr;
            device.Memory().Free(d3d12::Owner::kHeaps, Impl::kTexUploadBytes);
        }
    }

    // Indirect draw staging ring (4 x 16 KiB) + command signatures.
    D3D12_RESOURCE_DESC ind_desc = buf_desc;
    ind_desc.Width = Impl::kIndirectStagingBytes;
    (void)device.Get()->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &ind_desc,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(impl.indirect_staging.GetAddressOf()));

    D3D12_INDIRECT_ARGUMENT_DESC draw_arg{};
    draw_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
    D3D12_COMMAND_SIGNATURE_DESC draw_sig{};
    draw_sig.ByteStride = 4 * sizeof(std::uint32_t);
    draw_sig.NumArgumentDescs = 1;
    draw_sig.pArgumentDescs = &draw_arg;
    (void)device.Get()->CreateCommandSignature(&draw_sig, nullptr,
                                               IID_PPV_ARGS(impl.indirect_draw_sig.GetAddressOf()));

    D3D12_INDIRECT_ARGUMENT_DESC draw_idx_arg{};
    draw_idx_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    D3D12_COMMAND_SIGNATURE_DESC draw_idx_sig{};
    draw_idx_sig.ByteStride = 5 * sizeof(std::uint32_t);
    draw_idx_sig.NumArgumentDescs = 1;
    draw_idx_sig.pArgumentDescs = &draw_idx_arg;
    (void)device.Get()->CreateCommandSignature(&draw_idx_sig, nullptr,
                                               IID_PPV_ARGS(impl.indirect_draw_indexed_sig.GetAddressOf()));

    impl.psos = std::make_unique<d3d12::PsoCache>(device.Memory().cap(d3d12::Owner::kShaderTools));
    LogMessage(Level::kInfo, "guest graphics: ready (%s)", d3d12::GuestRootDescription(GuestStage::kGraphics).c_str());
    return d3d12::Status::kOk;
}

void GuestGraphics::Destroy() {
    if (impl_ == nullptr) return;
    Impl& impl = *impl_;
    if (!impl.retirement_confirmed && impl.device != nullptr) {

        impl.FlushBatch();
        const auto fence = impl.device->SubmittedValue();
        if (!d3d12::WaitForRetirement(*impl.device, fence)) {
            // The pointer headers, stage descriptors, command lists, PSOs and
            // staging are as live as the space3 table. Do not tear them down on
            // timeout/removal. The device's tested retirement queue owns them.
            impl.retirement_confirmed = true; // deleter is called only on proven completion
            impl.retirement_root = impl.root;
            auto* device = impl.device;
            std::shared_ptr<void> keep(impl_.release(), [](void* raw) {
                GuestGraphics retired;
                retired.impl_.reset(static_cast<Impl*>(raw));
                retired.Destroy();
            });
            device->RetireGuestRegion(0, d3d12::Device::kCbvSrvUavDescriptors, fence, std::move(keep));
            return;
        }
    }

    impl.ResetBatchState();
    impl.active_cmd = Impl::CommandSlot{};
    for (ID3D12PipelineState* pso : impl.batch_retired_psos) {
        if (pso != nullptr) pso->Release();
    }
    impl.batch_retired_psos.clear();
    for (Impl::RetiredPso& r : impl.retired_psos) {
        if (r.pso != nullptr) r.pso->Release();
    }
    impl.retired_psos.clear();
    for (auto& [k, pso] : impl.pso_objects) {
        (void)k;
        if (pso != nullptr) pso->Release();
    }
    impl.pso_objects.clear();
    impl.failed_psos.clear();
    impl.psos.reset();

    for (Impl::RetiredTarget& r : impl.retired_targets) {
        if (impl.device != nullptr && r.bytes != 0) {
            impl.device->Memory().Free(d3d12::Owner::kHeaps, r.bytes);
        }
    }
    impl.retired_targets.clear();
    for (auto& [k, entry] : impl.rtv_pool) {
        (void)k;
        if (impl.device != nullptr && entry.bytes != 0) {
            impl.device->Memory().Free(d3d12::Owner::kHeaps, entry.bytes);
        }
    }
    impl.rtv_pool.clear();
    for (auto& [k, entry] : impl.dsv_pool) {
        (void)k;
        if (impl.device != nullptr && entry.bytes != 0) {
            impl.device->Memory().Free(d3d12::Owner::kHeaps, entry.bytes);
        }
    }
    impl.dsv_pool.clear();
    for (auto& [k, entry] : impl.tex_pool) {
        (void)k;
        if (impl.device != nullptr && entry.gpu_bytes != 0) {
            impl.device->Memory().Free(d3d12::Owner::kHeaps, entry.gpu_bytes);
        }
    }
    impl.tex_pool.clear();
    impl.tex_pool_bytes = 0;

    impl.in_flight.clear();
    impl.free_lists.clear();
    impl.last_draw_fence = 0;

    if (impl.index_staging_budgeted && impl.device != nullptr) {
        impl.device->Memory().Free(d3d12::Owner::kHeaps, Impl::kIndexStagingBytes);
        impl.index_staging_budgeted = false;
    }
    impl.index_staging.Reset();
    impl.idx_slice = 0;
    impl.idx_slice_cursor = 0;
    impl.idx_slice_fence.fill(0);
    impl.idx_slices_pending_mask = 0;

    if (impl.index_upload != nullptr && impl.index_upload_mapped != nullptr) {
        impl.index_upload->Unmap(0, nullptr);
    }
    impl.index_upload_mapped = nullptr;
    if (impl.index_upload_budgeted && impl.device != nullptr) {
        impl.device->Memory().Free(d3d12::Owner::kHeaps, Impl::kIndexUploadBytes);
        impl.index_upload_budgeted = false;
    }
    impl.index_upload.Reset();
    impl.idx_up_slice = 0;
    impl.idx_up_slice_cursor = 0;
    impl.idx_up_slice_fence.fill(0);
    impl.idx_up_slices_pending_mask = 0;

    if (impl.vertex_staging_budgeted && impl.device != nullptr) {
        impl.device->Memory().Free(d3d12::Owner::kHeaps, Impl::kVertexStagingBytes);
        impl.vertex_staging_budgeted = false;
    }
    impl.vertex_staging.Reset();
    impl.vtx_slice = 0;
    impl.vtx_slice_cursor = 0;
    impl.vtx_slice_fence.fill(0);
    impl.vtx_slices_pending_mask = 0;

    if (impl.vertex_upload != nullptr && impl.vertex_upload_mapped != nullptr) {
        impl.vertex_upload->Unmap(0, nullptr);
    }
    impl.vertex_upload_mapped = nullptr;
    if (impl.vertex_upload_budgeted && impl.device != nullptr) {
        impl.device->Memory().Free(d3d12::Owner::kHeaps, Impl::kVertexUploadBytes);
        impl.vertex_upload_budgeted = false;
    }
    impl.vertex_upload.Reset();
    impl.vtx_up_slice = 0;
    impl.vtx_up_slice_cursor = 0;
    impl.vtx_up_slice_fence.fill(0);
    impl.vtx_up_slices_pending_mask = 0;
    impl.zero_vb.Reset();

    if (impl.tex_upload != nullptr && impl.tex_upload_mapped != nullptr) {
        impl.tex_upload->Unmap(0, nullptr);
    }
    impl.tex_upload_mapped = nullptr;
    if (impl.tex_upload_budgeted && impl.device != nullptr) {
        impl.device->Memory().Free(d3d12::Owner::kHeaps, Impl::kTexUploadBytes);
        impl.tex_upload_budgeted = false;
    }
    impl.tex_upload.Reset();
    impl.tex_up_slice = 0;
    impl.tex_up_slice_cursor = 0;
    impl.tex_up_slice_fence.fill(0);
    impl.tex_up_slices_pending_mask = 0;

    impl.indirect_staging.Reset();
    impl.indirect_slice = 0;
    impl.indirect_slice_cursor = 0;
    impl.indirect_slice_fence.fill(0);
    impl.indirect_slices_pending_mask = 0;
    impl.indirect_draw_sig.Reset();
    impl.indirect_draw_indexed_sig.Reset();

    if (impl.params != nullptr && impl.params_mapped != nullptr) {
        impl.params->Unmap(0, nullptr);
    }
    impl.params_mapped = nullptr;
    impl.params.Reset();
    impl.param_slice = 0;
    impl.param_slot_in_slice = 0;
    impl.param_slice_fence.fill(0);
    impl.param_slices_pending_mask = 0;

    impl.rtv_heap.Reset();
    impl.dsv_heap.Reset();
    impl.null_rtv_cpu = {};
    {
        std::lock_guard<std::mutex> lk(impl.noted_mutex);
        impl.noted_by_hash.clear();
        impl.shaders_noted_atomic.store(0, std::memory_order_relaxed);
    }
    impl.programs.clear();
    impl.fetch_programs.clear();
    impl.fallback_keys.clear();
    impl.batch_retired_slices.clear();
    for (Impl::StageBindState& st : impl.stage_state) {
        st = Impl::StageBindState{};
    }
    impl.gpu_mutex_ctx = nullptr;
    impl.unlock_gpu_mutex = nullptr;
    impl.relock_gpu_mutex = nullptr;
    impl.device = nullptr;
    impl.pipelines = nullptr;
    impl.memory = nullptr;
    impl.compute = nullptr;
    impl.descriptor_ring = nullptr;
    impl.root = nullptr;
}

bool GuestGraphics::Ready() const { return impl_ != nullptr && impl_->root != nullptr; }

void GuestGraphics::SetGpuMutexHooks(void* user, GpuMutexHook unlock_fn, GpuMutexHook relock_fn) {
    if (impl_ == nullptr) return;
    impl_->gpu_mutex_ctx = user;
    impl_->unlock_gpu_mutex = unlock_fn;
    impl_->relock_gpu_mutex = relock_fn;
}

std::uint32_t GuestGraphics::IndexEbootContainers(const std::string& eboot_path) {
    if (impl_ == nullptr || eboot_path.empty()) return 0;
    std::vector<std::uint8_t> raw;
    if (!bbx::hostfs::ReadFileAll(eboot_path, &raw) || raw.empty()) {
        return 0;
    }
    std::vector<std::uint8_t> elf;
    bbx::core::FselfResult unwrapped = bbx::core::UnwrapOrbisImage(raw);
    if (unwrapped.ok()) {
        elf = std::move(unwrapped.elf);
    } else {
        elf = std::move(raw);
    }
    const std::vector<d3d12::EmbeddedContainerSpan> found = d3d12::ScanEbootForContainers(elf);
    std::uint32_t indexed = 0;
    for (const d3d12::EmbeddedContainerSpan& s : found) {
        if ((s.type == 1u || s.type == 2u) && s.offset < elf.size() && s.size > 0 &&
            s.offset + s.size <= elf.size()) {
            NoteShaderCreated(0, elf.data() + s.offset, s.size);
            ++indexed;
        }
    }
    LogMilestone(Level::kInfo, "guest graphics pre-indexed %u/%zu static shader container(s) from %s (%llu unique noted)",
                 indexed, found.size(), eboot_path.c_str(),
                 static_cast<unsigned long long>(impl_->shaders_noted_atomic.load(std::memory_order_relaxed)));
    return indexed;
}

void GuestGraphics::NoteShaderCreated(int /*creator*/, const std::uint8_t* container, std::size_t size) {
    if (impl_ == nullptr || container == nullptr || size < 16) return;
    Impl& impl = *impl_;

    // gx_trace passes `creator = id - kCreateShader156`:
    //   0 = kCreateShader156 (types 1, 5, 6), 1 = kCreateShader15 (types 1, 5),
    //   2 = kCreatePixelShader (type 2), 3 = kCreateComputeShader (type 4).
    // Determine the graphics stage directly from the container's parsed type
    // so pixel shaders (creator 2) and kCreateShader15 vertex shaders (creator
    // 1) are both indexed alongside kCreateShader156 vertex shaders.
    const std::size_t cap = std::min<std::size_t>(size, 256u * 1024u);
    std::vector<std::uint8_t> buf(container, container + cap);
    gcn::ShaderCode code;
    if (!gcn::shader_code(buf, code) || code.words.empty()) return;
    int norm_stage = -1;
    if (code.type == 1u) {
        norm_stage = 0;  // VS
    } else if (code.type == 2u) {
        norm_stage = 1;  // PS
    } else {
        return;
    }

    const ConsoleContainerStage cs = d3d12::ReadConsoleContainerStage(buf, code.type);
    if (!cs.ok) return;

    std::vector<std::uint32_t> words = std::move(code.words);
    const std::string name = FindOrbShdrName(buf);
    if (!name.empty()) shader_patch_apply(name, words);
    const std::uint64_t prog_hash = bbx::Fnv1a64(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(words.data()), words.size() * sizeof(std::uint32_t)));

    const NotedKey hash_key{norm_stage, prog_hash};
    {
        std::lock_guard<std::mutex> lk(impl.noted_mutex);
        if (impl.noted_by_hash.find(hash_key) != impl.noted_by_hash.end()) return;
    }

    const gcn::Program decoded = gcn::decode(words.data(), words.size());
    if (!decoded.errors.empty()) return;
    gcn::TranslateOptions opts;
    opts.stage = norm_stage == 0 ? gcn::Stage::Vertex : gcn::Stage::Pixel;
    opts.rsrc1 = cs.key.rsrc1;
    opts.rsrc2 = cs.key.rsrc2;
    opts.vs_out_cntl = norm_stage == 0 ? cs.key.mask : 0;
    opts.ps_input_ena = norm_stage == 1 ? cs.key.mask : 0;
    NotedShader noted{};
    noted.stage = norm_stage;
    noted.element_count = static_cast<std::uint32_t>(cs.key.elements.size());
    noted.formats_from_params = cs.key.formats_from_params;
    if (norm_stage == 0 && !cs.key.elements.empty()) {
        opts.vertex_formats_from_params = cs.key.formats_from_params;
        for (const std::uint32_t w : cs.key.elements) {
            const std::uint32_t loc = w & 0xffu;
            const std::uint8_t vdata = static_cast<std::uint8_t>((w >> 8) & 0xffu);
            const std::uint8_t comps = static_cast<std::uint8_t>((w >> 16) & 0xffu);
            gcn::VertexElement ve{};
            ve.location = loc;
            ve.vdata = vdata;
            ve.count = comps;
            opts.vertex_input.push_back(ve);
            if (loc < 16u) {
                noted.elem_vdata[loc] = vdata;
                noted.elem_comps[loc] = comps;
            }
        }
    }
    const gcn::TranslateResult tr = gcn::translate(decoded, opts);
    if (!tr.errors.empty()) return;

    ConsoleStageKey key = cs.key;
    for (const gcn::PredictedImage& p : gcn::predict_image_dims(decoded, tr)) {
        key.dims.push_back((p.dim << 1) | (p.arrayed ? 1u : 0u));
    }
    key.sampler_modes.assign(tr.samplers.size(), 0);
    if (norm_stage == 1) {
        std::string why;
        if (!d3d12::ConsolePsInputMap(cs, tr.ps_inputs, key.input_map, key.flat_mask, why)) return;
        key.early_fragment_tests = false;
    }

    noted.key = d3d12::ConsoleStageKeyOf(words, key);
    BuildBufferMasks(tr, &noted.cb_ranged_mask, &noted.cb_indexed_mask);
    noted.images = BuildImagePlans(tr);
    std::lock_guard<std::mutex> lk(impl.noted_mutex);
    if (impl.noted_by_hash.emplace(hash_key, std::move(noted)).second) {
        impl.shaders_noted_atomic.fetch_add(1, std::memory_order_relaxed);
    }
}

bool GuestGraphics::Draw(const GpuDraw& d, const DrawIdentity& id) {
    if (impl_ == nullptr || !Ready()) return false;
    Impl& impl = *impl_;
    if (impl.device == nullptr || impl.device->Halted()) {
        // The GPU stopped: refuse before PSO lookup, target creation and any ring
        // cursor moves, so nothing is recorded for a queue that will not run it.
        ++impl.counts.halted;
        return false;
    }

    // Fast-path DB_RENDER_CONTROL depth/stencil clear-only draws (no VS/PS needed).
    if (id.clear_only_draw) {
        if (!id.has_active_depth_target()) return false;
        const std::uint32_t dw = id.depth_stencil.depth_width != 0 ? id.depth_stencil.depth_width : 1920u;
        const std::uint32_t dh = id.depth_stencil.depth_height != 0 ? id.depth_stencil.depth_height : 1080u;
        D3D12_CPU_DESCRIPTOR_HANDLE dsv_handle{};
        if (!impl.EnsureDepthTarget(id.depth_stencil.depth_base, id.depth_format, dw, dh, &dsv_handle)) {
            ++impl.counts.bad_target;
            return false;
        }
        D3D12_CLEAR_FLAGS flags = static_cast<D3D12_CLEAR_FLAGS>(0);
        if (id.render_control_clear_depth) {
            flags = static_cast<D3D12_CLEAR_FLAGS>(flags | D3D12_CLEAR_FLAG_DEPTH);
        }
        const bool has_stencil_plane =
            id.depth_format == static_cast<std::uint32_t>(bbx::d3d12::DxgiFormat::kD24UnormS8Uint) ||
            id.depth_format == static_cast<std::uint32_t>(bbx::d3d12::DxgiFormat::kD32FloatS8X24Uint);
        if (id.render_control_clear_stencil && has_stencil_plane) {
            flags = static_cast<D3D12_CLEAR_FLAGS>(flags | D3D12_CLEAR_FLAG_STENCIL);
        }
        if (flags == 0) return true;
        if (!impl.BeginBatch()) {
            ++impl.counts.record_failed;
            return false;
        }
        impl.active_cmd.list->ClearDepthStencilView(
            dsv_handle, flags, id.depth_clear_value,
            static_cast<UINT8>(id.stencil_clear_value & 0xffu), 0, nullptr);
        ++impl.counts.target_clears;
        ++impl.batch_ops;
        if (impl.batch_ops >= Impl::kMaxBatchOps) impl.FlushBatch();
        return true;
    }

    if (!impl.compute->CacheReady()) {
        if (impl.unlock_gpu_mutex != nullptr && impl.relock_gpu_mutex != nullptr) {
            impl.unlock_gpu_mutex(impl.gpu_mutex_ctx);
            impl.compute->EnsureCacheLoaded();
            impl.relock_gpu_mutex(impl.gpu_mutex_ctx);
        } else {
            impl.compute->EnsureCacheLoaded();
        }
        if (impl.device == nullptr || impl.device->Halted()) {
            ++impl.counts.halted;
            return false;
        }
        if (!impl.compute->CacheReady()) {
            ++impl.counts.no_cache;
            return false;
        }
    }

    const DrawTopologyInfo topo = d3d12::DecodeTopology(id.prim);
    if (!topo.supported) {
        ++impl.counts.bad_topology;
        return false;
    }

    const bool active_dsv = id.has_active_depth_target();
    const bool depth_only_draw = (id.target_count == 0 && active_dsv);
    if (id.target_count == 0 && !active_dsv) {
        ++impl.counts.bad_target;
        return false;
    }

    // Extract VS and (when color targets are active or PS code_va != 0) PS program words.
    const auto get_program = [&impl](std::uint64_t code_va) -> const ExtractedProgram* {
        if (code_va == 0) return nullptr;
        if (const auto it = impl.programs.find(code_va); it != impl.programs.end()) return &it->second;
        ExtractedProgram extracted;
        if (!ExtractProgram(code_va, &extracted)) return nullptr;
        return &impl.programs.emplace(code_va, std::move(extracted)).first->second;
    };
    const ExtractedProgram* vs_prog = get_program(id.vs.code_va);
    const ExtractedProgram* ps_prog = id.ps.code_va != 0 ? get_program(id.ps.code_va) : nullptr;
    if (vs_prog == nullptr || (ps_prog == nullptr && !depth_only_draw)) {
        ++impl.counts.bad_program;
        return false;
    }

    // Build effective VS/PS user SGPRs (incorporating GX immediate descriptors + fetch VA).
    const GxStageRecords* gx_vs =
        (d.gx_objects != nullptr && d.gx_objects->records != nullptr) ? &d.gx_objects->records->stage[0] : nullptr;
    const GxStageRecords* gx_ps =
        (d.gx_objects != nullptr && d.gx_objects->records != nullptr) ? &d.gx_objects->records->stage[1] : nullptr;
    std::uint32_t vs_user[16]{};
    std::uint32_t ps_user[16]{};
    std::memcpy(vs_user, id.vs.user, sizeof(vs_user));
    std::memcpy(ps_user, id.ps.user, sizeof(ps_user));
    if (gx_vs != nullptr) ApplyGxImmediateUserData(*gx_vs, vs_user);
    if (gx_ps != nullptr) ApplyGxImmediateUserData(*gx_ps, ps_user);

    std::uint64_t fetch_va = 0;
    if (d.gx_objects != nullptr && d.gx_objects->geometry && d.gx_objects->fetch_va != 0) {
        fetch_va = d.gx_objects->fetch_va;
        if (vs_prog->fetch_sgpr >= 0 && vs_prog->fetch_sgpr + 1 < 16) {
            vs_user[vs_prog->fetch_sgpr] = static_cast<std::uint32_t>(fetch_va);
            vs_user[vs_prog->fetch_sgpr + 1] = static_cast<std::uint32_t>(fetch_va >> 32);
        }
    } else if (vs_prog->fetch_sgpr >= 0 && vs_prog->fetch_sgpr + 1 < 16) {
        fetch_va = (static_cast<std::uint64_t>(vs_user[vs_prog->fetch_sgpr]) |
                    (static_cast<std::uint64_t>(vs_user[vs_prog->fetch_sgpr + 1]) << 32)) &
                   ((1ull << 48) - 1ull);
    }

    // Extract & parse the GCN fetch shader (when present) and vertex V# table.
    const FetchProgram* fetch_prog = nullptr;
    if (fetch_va != 0) {
        auto it = impl.fetch_programs.find(fetch_va);
        if (it != impl.fetch_programs.end() &&
            hle_kernel_va_mapped(fetch_va, it->second.words.size() * sizeof(std::uint32_t)) &&
            std::memcmp(it->second.words.data(),
                        reinterpret_cast<const void*>(static_cast<std::uintptr_t>(fetch_va)),
                        it->second.words.size() * sizeof(std::uint32_t)) == 0) {
            fetch_prog = &it->second;
        } else {
            FetchProgram extracted_fetch;
            if (ExtractFetchProgram(fetch_va, &extracted_fetch)) {
                it = impl.fetch_programs.insert_or_assign(fetch_va, std::move(extracted_fetch)).first;
                fetch_prog = &it->second;
            }
        }
    }

    std::uint16_t vtx_valid = 0;
    std::uint32_t vtx_rec[16][4]{};
    std::uint8_t vtx_table_ud = 0xff;
    if (d.gx_objects != nullptr && d.gx_objects->vtx_ud != 0xff) {
        vtx_table_ud = d.gx_objects->vtx_ud;
        vtx_valid = d.gx_objects->vtx_valid;
        std::memcpy(vtx_rec, d.gx_objects->vtx_rec, sizeof(vtx_rec));
    } else if (fetch_prog != nullptr) {
        for (std::size_t i = 0; i < fetch_prog->words.size();) {
            gcn::Inst fi{};
            if (!gcn::decode_one(fetch_prog->words.data(), fetch_prog->words.size(), i, fi)) break;
            if (fi.enc == gcn::Enc::SMRD && fi.op == 2 && fi.imm && fi.src0 < 15) {
                vtx_table_ud = static_cast<std::uint8_t>(fi.src0);
                break;
            }
            i += fi.size;
        }
        std::uint8_t vtx_ud = 0xffu;
        (void)VertexTableFromMemory(fetch_prog->words, vs_user, &vtx_ud, &vtx_valid, vtx_rec);
    }

    std::vector<FetchElement> fetch_elems;
    if (fetch_prog != nullptr && vtx_table_ud < 15) {
        (void)ParseFetchElements(fetch_prog->words, vtx_table_ud, &fetch_elems);
    }

    // Resolve bake-identical VS/PS metadata + keys (prefer container-noted metadata,
    // falling back to register + fetch-shader derived metadata).
    NotedShader vs_meta{};
    NotedShader ps_meta{};
    bool have_vs_noted = false;
    bool have_ps_noted = false;
    {
        std::lock_guard<std::mutex> lk(impl.noted_mutex);
        if (const auto it = impl.noted_by_hash.find(NotedKey{0, vs_prog->hash}); it != impl.noted_by_hash.end()) {
            vs_meta = it->second;
            have_vs_noted = true;
        }
        if (ps_prog != nullptr) {
            if (const auto it = impl.noted_by_hash.find(NotedKey{1, ps_prog->hash}); it != impl.noted_by_hash.end()) {
                ps_meta = it->second;
                have_ps_noted = true;
            }
        }
    }
    if (!have_vs_noted) {
        if (const NotedShader* fb = impl.FallbackStageInfo(0, *vs_prog, id, fetch_elems)) {
            vs_meta = *fb;
        }
    }
    if (ps_prog != nullptr && !have_ps_noted) {
        if (const NotedShader* fb = impl.FallbackStageInfo(1, *ps_prog, id, {})) {
            ps_meta = *fb;
        }
    }
    const std::uint64_t vs_key = vs_meta.key;
    const std::uint64_t ps_key = depth_only_draw ? 0ull : ps_meta.key;
    if (vs_key == 0 || (!depth_only_draw && ps_key == 0)) {
        ++impl.counts.bad_program;
        return false;
    }

    const std::uint32_t vs_elements = vs_meta.element_count > 16u ? 16u : vs_meta.element_count;

    // Resolve indexed and indirect draw buffers up front so we also know exact index bounds for VBs.
    const bool indexed = d.index_va != 0;
    const bool indirect = d.indirect_va != 0;
    std::vector<d3d12::GuestRun> ib_runs;
    std::uint64_t ib_staged_off = 0;
    std::uint64_t ib_bytes = 0;
    bool ib_from_slab = false;
    bool ib_from_upload = false;
    std::uint32_t max_vertex_needed = 0;
    D3D12_INDEX_BUFFER_VIEW ibv{};
    if (indexed) {
        const std::uint32_t idx_stride = d.index_type == 1 ? 4u : 2u;
        const std::uint32_t count = indirect ? 65536u : d.index_count;
        ib_bytes = static_cast<std::uint64_t>(count) * idx_stride;
        if (ib_bytes == 0 || ib_bytes > Impl::kIndexStagingBytes) {
            ++impl.counts.bad_index;
            return false;
        }
        if (d3d12::SlabRuns(impl.memory->Table(), d.index_va, ib_bytes, &ib_runs)) {
            if (impl.memory->EnsureRange(d.index_va, ib_bytes) != d3d12::Status::kOk ||
                !impl.ReserveIndexStaging(ib_bytes, &ib_staged_off)) {
                return false;
            }
            ib_from_slab = true;
            ibv.BufferLocation = impl.index_staging->GetGPUVirtualAddress() + ib_staged_off;
            ibv.SizeInBytes = static_cast<UINT>(ib_bytes);
            ibv.Format = d.index_type == 1 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
        } else if (hle_kernel_va_mapped(d.index_va, static_cast<std::size_t>(ib_bytes)) &&
                   impl.ReserveIndexUpload(ib_bytes, &ib_staged_off)) {
            std::memcpy(static_cast<std::uint8_t*>(impl.index_upload_mapped) + ib_staged_off,
                        reinterpret_cast<const void*>(static_cast<std::uintptr_t>(d.index_va)),
                        static_cast<std::size_t>(ib_bytes));
            ib_from_upload = true;
            ibv.BufferLocation = impl.index_upload->GetGPUVirtualAddress() + ib_staged_off;
            ibv.SizeInBytes = static_cast<UINT>(ib_bytes);
            ibv.Format = d.index_type == 1 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
        } else {
            ++impl.counts.bad_index;
            return false;
        }

        if (!indirect && count <= 65536u && hle_kernel_va_mapped(d.index_va, static_cast<std::size_t>(ib_bytes))) {
            std::uint32_t max_idx = 0;
            if (idx_stride == 2u) {
                const auto* idx16 = reinterpret_cast<const std::uint16_t*>(static_cast<std::uintptr_t>(d.index_va));
                for (std::uint32_t i = 0; i < count; ++i) {
                    if (idx16[i] != 0xffffu && idx16[i] > max_idx) max_idx = idx16[i];
                }
            } else {
                const auto* idx32 = reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(d.index_va));
                for (std::uint32_t i = 0; i < count; ++i) {
                    if (idx32[i] != 0xffffffffu && idx32[i] > max_idx) max_idx = idx32[i];
                }
            }
            const std::int64_t biased = static_cast<std::int64_t>(max_idx) + static_cast<std::int64_t>(id.base_vertex) + 1;
            max_vertex_needed = biased > 0 ? static_cast<std::uint32_t>(std::min<std::int64_t>(biased, 0x00ffffffll)) : 1u;
        } else {
            max_vertex_needed = 65536u;
        }
    } else {
        const std::uint32_t start_vtx = id.base_vertex > 0 ? static_cast<std::uint32_t>(id.base_vertex) : 0u;
        max_vertex_needed = indirect ? 65536u : (start_vtx + d.index_count);
    }
    if (max_vertex_needed == 0) max_vertex_needed = 1u;

    // Plan & stage VS vertex input buffers + compute StageParams::vertex_formats[16] & InputLayout formats.
    std::array<std::uint32_t, 16> input_formats{};
    std::array<std::uint32_t, 16> vertex_format_descs{};
    std::array<D3D12_VERTEX_BUFFER_VIEW, 16> vb_views{};
    struct StagedVbCopy {
        std::uint64_t guest_base = 0;
        std::uint64_t bytes = 0;
        D3D12_GPU_VIRTUAL_ADDRESS gpu_va = 0;
        bool from_slab = false;
        bool from_upload = false;
        std::uint64_t ring_off = 0;
        std::vector<d3d12::GuestRun> runs;
    };
    std::vector<StagedVbCopy> staged_vbs;

    const D3D12_GPU_VIRTUAL_ADDRESS zero_gpu_va =
        impl.zero_vb != nullptr ? impl.zero_vb->GetGPUVirtualAddress() : 0ull;

    for (std::uint32_t k = 0; k < vs_elements; ++k) {
        input_formats[k] = static_cast<std::uint32_t>(DXGI_FORMAT_R32G32B32A32_UINT);
        vertex_format_descs[k] = 1u | (4u << 3);  // raw 4-dword passthrough for zero fallback
        vb_views[k].BufferLocation = zero_gpu_va;
        vb_views[k].SizeInBytes = zero_gpu_va != 0 ? 16u : 0u;
        vb_views[k].StrideInBytes = 0u;

        // Match this VS input location to its fetch-shader element by target VGPR.
        const FetchElement* matched = nullptr;
        const std::uint8_t target_vdata = vs_meta.elem_vdata[k];
        for (const FetchElement& fe : fetch_elems) {
            if (fe.vdata == target_vdata) {
                matched = &fe;
                break;
            }
        }
        if (matched == nullptr && k < fetch_elems.size()) {
            matched = &fetch_elems[k];
        }
        if (matched == nullptr || matched->slot >= 16u || ((vtx_valid >> matched->slot) & 1u) == 0) {
            continue;
        }

        const std::uint32_t* rec = vtx_rec[matched->slot];
        const std::uint64_t vb_base =
            static_cast<std::uint64_t>(rec[0]) | (static_cast<std::uint64_t>(rec[1] & 0xffffu) << 32);
        const std::uint32_t vb_stride = (rec[1] >> 16) & 0x3fffu;
        const std::uint32_t vb_records = rec[2];
        const std::uint32_t vb_w3 = rec[3];
        const std::uint32_t dfmt = (vb_w3 >> 15) & 0xfu;
        const std::uint32_t fmt_bytes = d3d12::VertexFormatBytes(dfmt);
        if (vb_base == 0 || fmt_bytes == 0) continue;

        if (vb_stride == 0 || vb_records == 0) {
            // Zero-stride constant vertex attribute: decode 1 element at vb_base + byte_offset.
            std::uint8_t raw_elem[16]{};
            if (hle_kernel_va_mapped(vb_base + matched->byte_offset, fmt_bytes)) {
                std::memcpy(raw_elem,
                            reinterpret_cast<const void*>(static_cast<std::uintptr_t>(vb_base + matched->byte_offset)),
                            fmt_bytes);
                std::uint64_t up_off = 0;
                if (impl.ReserveVertexUpload(16, &up_off)) {
                    std::uint32_t unpacked[4]{};
                    (void)d3d12::DecodeGcnVertexElement(raw_elem, vb_w3, unpacked);
                    std::memcpy(static_cast<std::uint8_t*>(impl.vertex_upload_mapped) + up_off, unpacked, 16);
                    StagedVbCopy copy_item{};
                    copy_item.bytes = 16;
                    copy_item.from_upload = true;
                    copy_item.ring_off = up_off;
                    copy_item.gpu_va = impl.vertex_upload->GetGPUVirtualAddress() + up_off;
                    vb_views[k].BufferLocation = copy_item.gpu_va;
                    vb_views[k].SizeInBytes = 16u;
                    vb_views[k].StrideInBytes = 0u;
                    vertex_format_descs[k] = d3d12::FallbackDecodedVertexDescriptor(vb_w3);
                    staged_vbs.push_back(std::move(copy_item));
                }
            }
            continue;
        }

        const std::uint32_t vtx_count = std::min<std::uint32_t>(vb_records, max_vertex_needed);
        if (vtx_count == 0) continue;
        const std::uint64_t needed_bytes =
            static_cast<std::uint64_t>(vtx_count - 1u) * vb_stride +
            std::max<std::uint64_t>(vb_stride, static_cast<std::uint64_t>(matched->byte_offset) + fmt_bytes);

        const std::uint32_t hw_desc = d3d12::VertexFormatDescriptor(vb_w3, 0);
        const std::uint32_t hw_dxgi =
            hw_desc != 0 ? static_cast<std::uint32_t>(d3d12::VertexBufferDxgiFormat(dfmt)) : 0u;
        const std::uint32_t comp_align = (dfmt == 1u || dfmt == 3u || dfmt == 10u) ? 1u
                                         : (dfmt == 2u || dfmt == 5u || dfmt == 12u) ? 2u
                                                                                      : 4u;
        const bool can_hw_bind = hw_dxgi != 0 && ((vb_base + matched->byte_offset) % comp_align == 0) &&
                                 (vb_stride % comp_align == 0) && needed_bytes <= Impl::kVertexSliceBytes;

        if (can_hw_bind) {
            D3D12_GPU_VIRTUAL_ADDRESS base_gpu_va = 0;
            std::uint64_t staged_size = 0;
            for (const StagedVbCopy& existing : staged_vbs) {
                if (existing.guest_base == vb_base && existing.bytes >= needed_bytes) {
                    base_gpu_va = existing.gpu_va;
                    staged_size = existing.bytes;
                    break;
                }
            }
            if (base_gpu_va == 0) {
                const std::uint64_t copy_base = vb_base & ~3ull;
                const std::uint64_t head_pad = vb_base - copy_base;
                const std::uint64_t aligned_bytes = (needed_bytes + head_pad + 3ull) & ~3ull;
                std::vector<d3d12::GuestRun> vb_runs;
                std::uint64_t ring_off = 0;
                if ((vb_base & 3ull) == 0 && d3d12::SlabRuns(impl.memory->Table(), vb_base, aligned_bytes, &vb_runs) &&
                    impl.memory->EnsureRange(vb_base, aligned_bytes) == d3d12::Status::kOk &&
                    impl.ReserveVertexStaging(aligned_bytes, &ring_off)) {
                    StagedVbCopy item{};
                    item.guest_base = vb_base;
                    item.bytes = aligned_bytes;
                    item.from_slab = true;
                    item.ring_off = ring_off;
                    item.gpu_va = impl.vertex_staging->GetGPUVirtualAddress() + ring_off;
                    item.runs = std::move(vb_runs);
                    base_gpu_va = item.gpu_va;
                    staged_size = needed_bytes;
                    staged_vbs.push_back(std::move(item));
                } else if (hle_kernel_va_mapped(vb_base, static_cast<std::size_t>(needed_bytes)) &&
                           impl.ReserveVertexUpload(needed_bytes, &ring_off)) {
                    std::memcpy(static_cast<std::uint8_t*>(impl.vertex_upload_mapped) + ring_off,
                                reinterpret_cast<const void*>(static_cast<std::uintptr_t>(vb_base)),
                                static_cast<std::size_t>(needed_bytes));
                    StagedVbCopy item{};
                    item.guest_base = vb_base;
                    item.bytes = needed_bytes;
                    item.from_upload = true;
                    item.ring_off = ring_off;
                    item.gpu_va = impl.vertex_upload->GetGPUVirtualAddress() + ring_off;
                    base_gpu_va = item.gpu_va;
                    staged_size = needed_bytes;
                    staged_vbs.push_back(std::move(item));
                }
            }
            if (base_gpu_va != 0 && staged_size > matched->byte_offset) {
                input_formats[k] = hw_dxgi;
                vertex_format_descs[k] = hw_desc;
                vb_views[k].BufferLocation = base_gpu_va + matched->byte_offset;
                vb_views[k].SizeInBytes = static_cast<UINT>(staged_size - matched->byte_offset);
                vb_views[k].StrideInBytes = vb_stride;
                continue;
            }
        }

        // CPU fallback unpack for packed/3-component/unaligned GCN formats (10_10_10_2, 11_11_10, 8_8_8, etc.).
        const std::uint64_t unpack_bytes = static_cast<std::uint64_t>(vtx_count) * 16ull;
        if (unpack_bytes <= Impl::kVertexUploadSliceBytes &&
            hle_kernel_va_mapped(vb_base, static_cast<std::size_t>(needed_bytes))) {
            std::uint64_t up_off = 0;
            if (impl.ReserveVertexUpload(unpack_bytes, &up_off)) {
                const auto* src_ptr = reinterpret_cast<const std::uint8_t*>(static_cast<std::uintptr_t>(vb_base));
                auto* dst_words = reinterpret_cast<std::uint32_t*>(
                    static_cast<std::uint8_t*>(impl.vertex_upload_mapped) + up_off);
                for (std::uint32_t v = 0; v < vtx_count; ++v) {
                    const std::size_t elem_off =
                        static_cast<std::size_t>(v) * vb_stride + matched->byte_offset;
                    (void)d3d12::DecodeGcnVertexElement(src_ptr + elem_off, vb_w3, dst_words + v * 4u);
                }
                StagedVbCopy item{};
                item.bytes = unpack_bytes;
                item.from_upload = true;
                item.ring_off = up_off;
                item.gpu_va = impl.vertex_upload->GetGPUVirtualAddress() + up_off;
                input_formats[k] = static_cast<std::uint32_t>(DXGI_FORMAT_R32G32B32A32_UINT);
                vertex_format_descs[k] = d3d12::FallbackDecodedVertexDescriptor(vb_w3);
                vb_views[k].BufferLocation = item.gpu_va;
                vb_views[k].SizeInBytes = static_cast<UINT>(unpack_bytes);
                vb_views[k].StrideInBytes = 16u;
                staged_vbs.push_back(std::move(item));
            }
        }
    }

    // Lookup or build PSO (incorporating exact per-slot DXGI_FORMAT_*_UINT input layout!).
    const std::span<const std::uint32_t> active_input_formats(input_formats.data(), vs_elements);
    const PsoKey pso_key = d3d12::GraphicsPsoKey(vs_key, ps_key, id, active_input_formats);
    ID3D12PipelineState* pso = nullptr;
    const PsoMapKey pso_map_key{pso_key.lo, pso_key.hi};
    if (const auto it = impl.pso_objects.find(pso_map_key); it != impl.pso_objects.end()) {
        (void)impl.psos->Acquire(pso_key, ++impl.clock);
        pso = it->second;
    } else if (impl.failed_psos.find(pso_map_key) != impl.failed_psos.end()) {
        ++impl.counts.bad_pso;
        return false;
    } else {
        d3d12::BakedBlob vs_blob{}, ps_blob{};
        if (!impl.compute->Cache().Lookup(vs_key, &vs_blob)) {
            ++impl.counts.miss_vs;
            if (impl.logged_misses.insert(vs_key).second) {
                LogMessage(Level::kWarn, "guest graphics: VS key %016llx (%s) not in bbx_shaders.cache",
                           static_cast<unsigned long long>(vs_key), vs_prog->name.c_str());
            }
            return false;
        }
        if (!depth_only_draw && !impl.compute->Cache().Lookup(ps_key, &ps_blob)) {
            ++impl.counts.miss_ps;
            if (impl.logged_misses.insert(ps_key).second) {
                LogMessage(Level::kWarn, "guest graphics: PS key %016llx (%s) not in bbx_shaders.cache",
                           static_cast<unsigned long long>(ps_key),
                           ps_prog != nullptr ? ps_prog->name.c_str() : "none");
            }
            return false;
        }
        pso = impl.EnsureGraphicsPso(pso_key, vs_blob, depth_only_draw ? nullptr : &ps_blob,
                                     vs_elements, active_input_formats, id, topo);
        if (pso == nullptr) return false;
    }

    impl.last_vs_key = vs_key;
    impl.last_ps_key = ps_key;

    // Ensure native 2D render targets and optional active depth-stencil target.
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handles[8];
    ID3D12Resource* bound_rtv_resources[8]{};
    for (std::uint32_t i = 0; i < 8; ++i) rtv_handles[i] = impl.null_rtv_cpu;
    std::uint32_t num_rtvs = 0;
    std::uint32_t primary_w = 0, primary_h = 0;
    for (std::uint32_t i = 0; i < id.target_count && i < 8; ++i) {
        const DrawTarget& t = id.targets[i];
        if (t.index >= 8) continue;
        if (!impl.EnsureRenderTarget(t, true, &rtv_handles[t.index], &bound_rtv_resources[t.index])) {
            ++impl.counts.bad_target;
            return false;
        }
        if (t.index + 1 > num_rtvs) num_rtvs = t.index + 1;
        if (primary_w == 0) {
            primary_w = t.width;
            primary_h = t.height;
        }
    }
    if (num_rtvs == 0 && !active_dsv) {
        ++impl.counts.bad_target;
        return false;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE dsv_handle{};
    bool has_dsv = false;
    if (active_dsv) {
        const std::uint32_t dw =
            id.depth_stencil.depth_width != 0 ? id.depth_stencil.depth_width : (primary_w != 0 ? primary_w : 1920u);
        const std::uint32_t dh =
            id.depth_stencil.depth_height != 0 ? id.depth_stencil.depth_height : (primary_h != 0 ? primary_h : 1080u);
        if (!impl.EnsureDepthTarget(id.depth_stencil.depth_base, id.depth_format, dw, dh, &dsv_handle)) {
            ++impl.counts.bad_target;
            return false;
        }
        has_dsv = true;
        if (primary_w == 0) {
            primary_w = dw;
            primary_h = dh;
        }
    }

    std::vector<d3d12::GuestRun> indirect_runs;
    std::uint64_t indirect_dst_off = 0;
    const std::uint64_t indirect_bytes = indexed ? 5u * sizeof(std::uint32_t) : 4u * sizeof(std::uint32_t);
    ID3D12CommandSignature* indirect_sig =
        indexed ? impl.indirect_draw_indexed_sig.Get() : impl.indirect_draw_sig.Get();
    if (indirect) {
        if (!indirect_sig || !impl.indirect_staging ||
            !d3d12::SlabRuns(impl.memory->Table(), d.indirect_va, indirect_bytes, &indirect_runs) ||
            impl.memory->EnsureRange(d.indirect_va, indirect_bytes) != d3d12::Status::kOk ||
            !impl.ReserveIndirectOffset((indirect_bytes + 15ull) & ~15ull, &indirect_dst_off)) {
            ++impl.counts.bad_index;
            return false;
        }
    }

    // Write VS and PS StageParams into the 4-slice upload ring.
    std::uint32_t vs_slot = 0, ps_slot = 0;
    if (!impl.ReserveParamPair(&vs_slot, &ps_slot)) {
        ++impl.counts.record_failed;
        return false;
    }
    auto* vs_params = static_cast<std::uint8_t*>(impl.params_mapped) +
                      static_cast<std::size_t>(vs_slot) * d3d12::kStageParamsBytes;
    auto* ps_params = static_cast<std::uint8_t*>(impl.params_mapped) +
                      static_cast<std::size_t>(ps_slot) * d3d12::kStageParamsBytes;
    std::memset(vs_params, 0, d3d12::kStageParamsBytes);
    std::memset(ps_params, 0, d3d12::kStageParamsBytes);
    std::memcpy(vs_params + 16, vs_user, sizeof(vs_user));
    std::memcpy(ps_params + 16, ps_user, sizeof(ps_user));

    // Ring-buffered VS (stage 0) and PS (stage 1) space-1 descriptor tables.
    const std::uint32_t vs_table_off = impl.BindStageResources(
        0, vs_key, vs_meta, vs_user, gx_vs, bound_rtv_resources, num_rtvs,
        static_cast<std::uint64_t>(vs_slot) * d3d12::kStageParamsBytes + d3d12::kGuestBufferHeaderOffset);
    const std::uint32_t ps_table_off =
        depth_only_draw
            ? (impl.arena_base + GuestHeapLayout::StageRegion(1))
            : impl.BindStageResources(
                  1, ps_key, ps_meta, ps_user, gx_ps, bound_rtv_resources, num_rtvs,
                  static_cast<std::uint64_t>(ps_slot) * d3d12::kStageParamsBytes + d3d12::kGuestBufferHeaderOffset);
    if (vs_table_off == UINT32_MAX || ps_table_off == UINT32_MAX) return false;

    std::memcpy(vs_params + 80, &impl.stage_state[0].cb_valid, sizeof(std::uint32_t));
    std::memcpy(vs_params + 160, impl.stage_state[0].cb_stride.data(), 64);
    std::memcpy(vs_params + 224, impl.stage_state[0].cb_w3.data(), 64);
    std::memcpy(vs_params + 288, vertex_format_descs.data(), 64);
    if (!depth_only_draw) {
        std::memcpy(ps_params + 80, &impl.stage_state[1].cb_valid, sizeof(std::uint32_t));
        std::memcpy(ps_params + 160, impl.stage_state[1].cb_stride.data(), 64);
        std::memcpy(ps_params + 224, impl.stage_state[1].cb_w3.data(), 64);
    }

    // Open or reuse the active batched command list, and re-mark all ring slices
    // used by this draw as pending in case BindStageResources flushed an intermediate batch.
    if (!impl.BeginBatch()) {
        ++impl.counts.record_failed;
        return false;
    }
    impl.param_slices_pending_mask |=
        (1u << ((vs_slot / Impl::kParamSlotsPerSlice) % Impl::kParamSlices));
    if (ib_from_slab) {
        const std::uint32_t first_slice = static_cast<std::uint32_t>(ib_staged_off / Impl::kIndexSliceBytes);
        const std::uint32_t last_slice =
            static_cast<std::uint32_t>((ib_staged_off + ib_bytes - 1ull) / Impl::kIndexSliceBytes);
        for (std::uint32_t s = first_slice; s <= last_slice && s < Impl::kIndexSlices; ++s) {
            impl.idx_slices_pending_mask |= (1u << s);
        }
    }
    if (ib_from_upload) {
        const std::uint32_t first_slice = static_cast<std::uint32_t>(ib_staged_off / Impl::kIndexUploadSliceBytes);
        const std::uint32_t last_slice =
            static_cast<std::uint32_t>((ib_staged_off + ib_bytes - 1ull) / Impl::kIndexUploadSliceBytes);
        for (std::uint32_t s = first_slice; s <= last_slice && s < Impl::kIndexUploadSlices; ++s) {
            impl.idx_up_slices_pending_mask |= (1u << s);
        }
    }
    bool vb_from_slab = false;
    for (const StagedVbCopy& vb : staged_vbs) {
        if (vb.from_slab && vb.bytes != 0) {
            vb_from_slab = true;
            const std::uint32_t first_slice = static_cast<std::uint32_t>(vb.ring_off / Impl::kVertexSliceBytes);
            const std::uint32_t last_slice =
                static_cast<std::uint32_t>((vb.ring_off + vb.bytes - 1ull) / Impl::kVertexSliceBytes);
            for (std::uint32_t s = first_slice; s <= last_slice && s < Impl::kVertexSlices; ++s) {
                impl.vtx_slices_pending_mask |= (1u << s);
            }
        }
        if (vb.from_upload && vb.bytes != 0) {
            const std::uint32_t first_slice = static_cast<std::uint32_t>(vb.ring_off / Impl::kVertexUploadSliceBytes);
            const std::uint32_t last_slice =
                static_cast<std::uint32_t>((vb.ring_off + vb.bytes - 1ull) / Impl::kVertexUploadSliceBytes);
            for (std::uint32_t s = first_slice; s <= last_slice && s < Impl::kVertexUploadSlices; ++s) {
                impl.vtx_up_slices_pending_mask |= (1u << s);
            }
        }
    }
    if (indirect) {
        impl.indirect_slices_pending_mask |=
            (1u << ((indirect_dst_off / Impl::kIndirectSliceBytes) % Impl::kIndirectSlices));
    }

    const auto& vs_copies = impl.stage_state[0].srv_copies;
    const auto& ps_copies = impl.stage_state[1].srv_copies;
    for (const Impl::SrvCopy& copy : vs_copies) impl.compute->TouchSrvSnapshotOffset(copy.dst_offset);
    if (!depth_only_draw) {
        for (const Impl::SrvCopy& copy : ps_copies) impl.compute->TouchSrvSnapshotOffset(copy.dst_offset);
    }
    ID3D12GraphicsCommandList* list = impl.active_cmd.list.Get();

    // Optional DB_RENDER_CONTROL inline depth/stencil clear before this draw.
    if (has_dsv && (id.render_control_clear_depth || id.render_control_clear_stencil)) {
        D3D12_CLEAR_FLAGS clear_flags = static_cast<D3D12_CLEAR_FLAGS>(0);
        if (id.render_control_clear_depth) {
            clear_flags = static_cast<D3D12_CLEAR_FLAGS>(clear_flags | D3D12_CLEAR_FLAG_DEPTH);
        }
        const bool has_stencil_plane =
            id.depth_format == static_cast<std::uint32_t>(bbx::d3d12::DxgiFormat::kD24UnormS8Uint) ||
            id.depth_format == static_cast<std::uint32_t>(bbx::d3d12::DxgiFormat::kD32FloatS8X24Uint);
        if (id.render_control_clear_stencil && has_stencil_plane) {
            clear_flags = static_cast<D3D12_CLEAR_FLAGS>(clear_flags | D3D12_CLEAR_FLAG_STENCIL);
        }
        if (clear_flags != 0) {
            list->ClearDepthStencilView(dsv_handle, clear_flags, id.depth_clear_value,
                                        static_cast<UINT8>(id.stencil_clear_value & 0xffu), 0, nullptr);
            ++impl.counts.target_clears;
        }
    }

    // Pre-draw copies from space-3 slabs into SRV snapshot ring, IB staging, VB staging,
    // and indirect staging using stack arrays (zero heap allocations per draw).
    ID3D12Resource* copy_slabs[d3d12::kGuestSlabCount + 2];
    std::uint32_t copy_slab_count = 0;
    const auto add_slab = [&copy_slabs, &copy_slab_count](ID3D12Resource* res) {
        if (res == nullptr) return;
        for (std::uint32_t i = 0; i < copy_slab_count; ++i) {
            if (copy_slabs[i] == res) return;
        }
        if (copy_slab_count < d3d12::kGuestSlabCount + 2) copy_slabs[copy_slab_count++] = res;
    };
    const bool has_srv_copies =
        (!vs_copies.empty() || (!depth_only_draw && !ps_copies.empty())) &&
        impl.compute->SrvSnapshotRing() != nullptr;
    if (has_srv_copies) {
        for (const Impl::SrvCopy& copy : vs_copies) add_slab(impl.memory->SlabBuffer(copy.slab));
        if (!depth_only_draw) {
            for (const Impl::SrvCopy& copy : ps_copies) add_slab(impl.memory->SlabBuffer(copy.slab));
        }
    }
    if (ib_from_slab) {
        for (const auto& run : ib_runs) add_slab(impl.memory->SlabBuffer(run.slab));
    }
    if (vb_from_slab) {
        for (const StagedVbCopy& vb : staged_vbs) {
            if (!vb.from_slab) continue;
            for (const auto& run : vb.runs) add_slab(impl.memory->SlabBuffer(run.slab));
        }
    }
    if (indirect) {
        for (const auto& run : indirect_runs) add_slab(impl.memory->SlabBuffer(run.slab));
    }

    bool srv_ring_transitioned = false;
    if (copy_slab_count != 0) {
        D3D12_RESOURCE_BARRIER pre[d3d12::kGuestSlabCount + 2];
        for (std::uint32_t i = 0; i < copy_slab_count; ++i) {
            pre[i] = TransitionBarrier(copy_slabs[i], D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                       D3D12_RESOURCE_STATE_COPY_SOURCE);
        }
        list->ResourceBarrier(copy_slab_count, pre);

        if (has_srv_copies) {
            ID3D12Resource* srv_ring = impl.compute->SrvSnapshotRing();
            for (const Impl::SrvCopy& copy : vs_copies) {
                if (ID3D12Resource* slab = impl.memory->SlabBuffer(copy.slab)) {
                    list->CopyBufferRegion(srv_ring, copy.dst_offset, slab, copy.src_offset, copy.bytes);
                }
            }
            if (!depth_only_draw) {
                for (const Impl::SrvCopy& copy : ps_copies) {
                    if (ID3D12Resource* slab = impl.memory->SlabBuffer(copy.slab)) {
                        list->CopyBufferRegion(srv_ring, copy.dst_offset, slab, copy.src_offset, copy.bytes);
                    }
                }
            }
        }
        if (ib_from_slab) {
            std::uint64_t at = ib_staged_off;
            for (const auto& run : ib_runs) {
                list->CopyBufferRegion(impl.index_staging.Get(), at, impl.memory->SlabBuffer(run.slab), run.offset, run.bytes);
                at += run.bytes;
            }
        }
        if (vb_from_slab) {
            for (const StagedVbCopy& vb : staged_vbs) {
                if (!vb.from_slab) continue;
                std::uint64_t at = vb.ring_off;
                for (const auto& run : vb.runs) {
                    list->CopyBufferRegion(impl.vertex_staging.Get(), at, impl.memory->SlabBuffer(run.slab), run.offset, run.bytes);
                    at += run.bytes;
                }
            }
        }
        if (indirect) {
            std::uint64_t at = indirect_dst_off;
            for (const auto& run : indirect_runs) {
                list->CopyBufferRegion(impl.indirect_staging.Get(), at, impl.memory->SlabBuffer(run.slab), run.offset, run.bytes);
                at += run.bytes;
            }
        }

        D3D12_RESOURCE_BARRIER post[d3d12::kGuestSlabCount + 6];
        std::uint32_t post_count = 0;
        for (std::uint32_t i = 0; i < copy_slab_count; ++i) {
            post[post_count++] = TransitionBarrier(copy_slabs[i], D3D12_RESOURCE_STATE_COPY_SOURCE,
                                                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        if (has_srv_copies) {
            post[post_count++] = TransitionBarrier(impl.compute->SrvSnapshotRing(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                   D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
            srv_ring_transitioned = true;
        }
        if (ib_from_slab) {
            post[post_count++] = TransitionBarrier(impl.index_staging.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                   D3D12_RESOURCE_STATE_INDEX_BUFFER);
        }
        if (vb_from_slab) {
            post[post_count++] = TransitionBarrier(impl.vertex_staging.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                   D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        }
        if (indirect) {
            post[post_count++] = TransitionBarrier(impl.indirect_staging.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                   D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        }
        list->ResourceBarrier(post_count, post);
    }

    // Bind heaps, root signature, samplers, space3, PSO, and space1 tables only
    // when they actually changed within this command list batch.
    if (!impl.batch_heaps_bound) {
        ID3D12DescriptorHeap* heaps[2] = {impl.device->CbvSrvUavHeap(), impl.device->SamplerHeap()};
        list->SetDescriptorHeaps(2, heaps);
        impl.batch_heaps_bound = true;
    }
    if (!impl.batch_root_bound) {
        list->SetGraphicsRootSignature(impl.root);
        impl.batch_root_bound = true;
    }
    if (impl.batch_pso != pso) {
        list->SetPipelineState(pso);
        impl.batch_pso = pso;
    }

    const D3D12_GPU_VIRTUAL_ADDRESS params_base = impl.params->GetGPUVirtualAddress();
    const D3D12_GPU_DESCRIPTOR_HANDLE cbv_start =
        impl.device->CbvSrvUavHeap()->GetGPUDescriptorHandleForHeapStart();

    list->SetGraphicsRootConstantBufferView(0, params_base + static_cast<UINT64>(vs_slot) * d3d12::kStageParamsBytes);
    if (impl.batch_vs_table != vs_table_off) {
        D3D12_GPU_DESCRIPTOR_HANDLE vs_res = cbv_start;
        vs_res.ptr += static_cast<UINT64>(vs_table_off) * impl.cbv_stride;
        list->SetGraphicsRootDescriptorTable(1, vs_res);
        impl.batch_vs_table = vs_table_off;
    }
    list->SetGraphicsRootConstantBufferView(3, params_base + static_cast<UINT64>(ps_slot) * d3d12::kStageParamsBytes);
    if (impl.batch_ps_table != ps_table_off) {
        D3D12_GPU_DESCRIPTOR_HANDLE ps_res = cbv_start;
        ps_res.ptr += static_cast<UINT64>(ps_table_off) * impl.cbv_stride;
        list->SetGraphicsRootDescriptorTable(4, ps_res);
        impl.batch_ps_table = ps_table_off;
    }
    if (!impl.batch_samplers_bound) {
        const D3D12_GPU_DESCRIPTOR_HANDLE smp_start =
            impl.device->SamplerHeap()->GetGPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE vs_smp = smp_start;
        vs_smp.ptr += static_cast<UINT64>(impl.sampler_base + 0 * GuestHeapLayout::kSamplerCount) * impl.sampler_stride;
        D3D12_GPU_DESCRIPTOR_HANDLE ps_smp = smp_start;
        ps_smp.ptr += static_cast<UINT64>(impl.sampler_base + 1 * GuestHeapLayout::kSamplerCount) * impl.sampler_stride;
        list->SetGraphicsRootDescriptorTable(2, vs_smp);
        list->SetGraphicsRootDescriptorTable(5, ps_smp);
        impl.batch_samplers_bound = true;
    }
    {  // Each operation names the current immutable space3 generation.
        list->SetGraphicsRootDescriptorTable(6, impl.memory->TableHandle());
        impl.batch_space3_bound = true;
    }

    // Output-merger render targets and stencil ref (set BEFORE transitioning any
    // previously-bound RTV into ALL_SHADER_RESOURCE for post-FX / UI sampling).
    bool om_changed = !impl.batch_om_set || impl.batch_num_rtvs != num_rtvs || impl.batch_has_dsv != has_dsv ||
                      (has_dsv && impl.batch_dsv.ptr != dsv_handle.ptr);
    if (!om_changed) {
        for (std::uint32_t i = 0; i < num_rtvs; ++i) {
            if (impl.batch_rtvs[i].ptr != rtv_handles[i].ptr) {
                om_changed = true;
                break;
            }
        }
    }
    if (om_changed) {
        list->OMSetRenderTargets(num_rtvs, num_rtvs > 0 ? rtv_handles : nullptr, FALSE, has_dsv ? &dsv_handle : nullptr);
        impl.batch_om_set = true;
        impl.batch_num_rtvs = num_rtvs;
        for (std::uint32_t i = 0; i < num_rtvs; ++i) impl.batch_rtvs[i] = rtv_handles[i];
        impl.batch_has_dsv = has_dsv;
        impl.batch_dsv = dsv_handle;
    }

    // Collect deduplicated rendered RTVs sampled as SRVs on this draw.
    ID3D12Resource* rt_srvs[32];
    std::uint32_t rt_srv_count = 0;
    const auto add_rt_srv = [&rt_srvs, &rt_srv_count](ID3D12Resource* res) {
        if (res == nullptr) return;
        for (std::uint32_t i = 0; i < rt_srv_count; ++i) {
            if (rt_srvs[i] == res) return;
        }
        if (rt_srv_count < 32) rt_srvs[rt_srv_count++] = res;
    };
    for (ID3D12Resource* res : impl.stage_state[0].rt_srv_resources) add_rt_srv(res);
    if (!depth_only_draw) {
        for (ID3D12Resource* res : impl.stage_state[1].rt_srv_resources) add_rt_srv(res);
    }
    if (rt_srv_count != 0) {
        D3D12_RESOURCE_BARRIER rt_pre[32];
        for (std::uint32_t i = 0; i < rt_srv_count; ++i) {
            rt_pre[i] = TransitionBarrier(rt_srvs[i], D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        }
        list->ResourceBarrier(rt_srv_count, rt_pre);
    }

    if (!impl.batch_stencil_ref_set || impl.batch_stencil_ref != id.depth_stencil.stencil_ref) {
        list->OMSetStencilRef(id.depth_stencil.stencil_ref);
        impl.batch_stencil_ref_set = true;
        impl.batch_stencil_ref = id.depth_stencil.stencil_ref;
    }

    D3D12_VIEWPORT vp{};
    if (id.viewport.valid) {
        vp.TopLeftX = id.viewport.x;
        vp.TopLeftY = id.viewport.y;
        vp.Width = id.viewport.width;
        vp.Height = id.viewport.height;
        vp.MinDepth = id.viewport.min_depth;
        vp.MaxDepth = id.viewport.max_depth;
    } else {
        vp.TopLeftX = 0.0f;
        vp.TopLeftY = 0.0f;
        vp.Width = static_cast<float>(primary_w);
        vp.Height = static_cast<float>(primary_h);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
    }
    if (!impl.batch_vp_set || std::memcmp(&impl.batch_vp, &vp, sizeof(vp)) != 0) {
        list->RSSetViewports(1, &vp);
        impl.batch_vp = vp;
        impl.batch_vp_set = true;
    }

    D3D12_RECT scissor{};
    scissor.left = id.scissor[0];
    scissor.top = id.scissor[1];
    scissor.right = id.scissor[2] > id.scissor[0] ? id.scissor[2] : static_cast<LONG>(primary_w);
    scissor.bottom = id.scissor[3] > id.scissor[1] ? id.scissor[3] : static_cast<LONG>(primary_h);
    if (!impl.batch_scissor_set || std::memcmp(&impl.batch_scissor, &scissor, sizeof(scissor)) != 0) {
        list->RSSetScissorRects(1, &scissor);
        impl.batch_scissor = scissor;
        impl.batch_scissor_set = true;
    }

    const D3D12_PRIMITIVE_TOPOLOGY d3d_topo = ToD3d12Topology(topo.topology);
    if (impl.batch_topology != d3d_topo) {
        list->IASetPrimitiveTopology(d3d_topo);
        impl.batch_topology = d3d_topo;
    }
    if (vs_elements > 0) {
        list->IASetVertexBuffers(0, vs_elements, vb_views.data());
    }
    if (indexed) list->IASetIndexBuffer(&ibv);

    // Issue the draw call.
    const std::uint32_t instances = d.instance_count > 0 ? d.instance_count : 1u;
    if (indirect) {
        list->ExecuteIndirect(indirect_sig, 1, impl.indirect_staging.Get(), indirect_dst_off, nullptr, 0);
        ++impl.counts.indirect;
    } else if (indexed) {
        list->DrawIndexedInstanced(d.index_count, instances, 0, id.base_vertex, 0);
        ++impl.counts.indexed;
    } else {
        const std::uint32_t start_vertex = id.base_vertex > 0 ? static_cast<std::uint32_t>(id.base_vertex) : 0u;
        list->DrawInstanced(d.index_count, instances, start_vertex, 0);
    }

    // Restore transient staging buffers and sampled RTVs back to their resting states.
    D3D12_RESOURCE_BARRIER epilogue[36];
    std::uint32_t epilogue_count = 0;
    if (srv_ring_transitioned) {
        epilogue[epilogue_count++] = TransitionBarrier(impl.compute->SrvSnapshotRing(),
                                                       D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
                                                       D3D12_RESOURCE_STATE_COPY_DEST);
    }
    if (ib_from_slab) {
        epilogue[epilogue_count++] = TransitionBarrier(impl.index_staging.Get(), D3D12_RESOURCE_STATE_INDEX_BUFFER,
                                                       D3D12_RESOURCE_STATE_COPY_DEST);
    }
    if (vb_from_slab) {
        epilogue[epilogue_count++] = TransitionBarrier(impl.vertex_staging.Get(),
                                                       D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                                                       D3D12_RESOURCE_STATE_COPY_DEST);
    }
    if (indirect) {
        epilogue[epilogue_count++] = TransitionBarrier(impl.indirect_staging.Get(),
                                                       D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
                                                       D3D12_RESOURCE_STATE_COPY_DEST);
    }
    for (std::uint32_t i = 0; i < rt_srv_count; ++i) {
        epilogue[epilogue_count++] = TransitionBarrier(rt_srvs[i], D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
                                                       D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    if (epilogue_count != 0) {
        list->ResourceBarrier(epilogue_count, epilogue);
    }

    ++impl.counts.drawn;
    if (impl.milestone_draws < 20) {
        ++impl.milestone_draws;
        LogMilestone(Level::kInfo, "guest graphics draw #%u: %s count=%u inst=%u vs=%016llx(%u elems) ps=%016llx "
                     "rt0=0x%llx(%ux%u) dsv=%d gx=%d",
                     impl.milestone_draws, d.gx_token_kind != nullptr ? d.gx_token_kind : (d.gx_token ? "gx" : "pm4"),
                     d.index_count, instances, static_cast<unsigned long long>(vs_key), vs_elements,
                     static_cast<unsigned long long>(ps_key),
                     static_cast<unsigned long long>(id.target_count > 0 ? id.targets[0].base : 0ull),
                     primary_w, primary_h, has_dsv ? 1 : 0, d.gx_objects != nullptr ? 1 : 0);
    }
    ++impl.batch_ops;
    if (impl.batch_ops >= Impl::kMaxBatchOps) {
        impl.FlushBatch();
    }
    return true;
}

bool GuestGraphics::ClearView(const bbx::d3d12::DecodedClearView& view, bool apply, bool* out_created) {
    if (impl_ == nullptr || !Ready() || !view.ok) return false;
    Impl& impl = *impl_;
    if (impl.device == nullptr || impl.device->Halted()) {
        ++impl.counts.halted;
        return false;
    }

    if (!view.depth) {
        const bool existed =
            Impl::FindCompatibleTarget(impl.rtv_pool, view.base, view.format, view.width, view.height) !=
            impl.rtv_pool.end();
        DrawTarget t{};
        t.index = 0;
        t.base = view.base;
        t.width = view.width;
        t.height = view.height;
        t.format = view.format;
        t.srgb = view.srgb;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle{};
        if (!impl.EnsureRenderTarget(t, apply, &rtv_handle)) {
            ++impl.counts.bad_target;
            return false;
        }
        if (out_created != nullptr) *out_created = !existed;
        if (!apply) return true;

        if (!impl.BeginBatch()) {
            ++impl.counts.record_failed;
            return false;
        }
        impl.active_cmd.list->ClearRenderTargetView(rtv_handle, view.rgba, 0, nullptr);
        ++impl.counts.target_clears;
        ++impl.batch_ops;
        if (impl.batch_ops >= Impl::kMaxBatchOps) impl.FlushBatch();
        return true;
    }

    const bool existed =
        Impl::FindCompatibleTarget(impl.dsv_pool, view.base, view.format, view.width, view.height) !=
        impl.dsv_pool.end();
    D3D12_CPU_DESCRIPTOR_HANDLE dsv_handle{};
    if (!impl.EnsureDepthTarget(view.base, view.format, view.width, view.height, &dsv_handle)) {
        ++impl.counts.bad_target;
        return false;
    }
    if (out_created != nullptr) *out_created = !existed;
    if (!apply) return true;

    D3D12_CLEAR_FLAGS flags = static_cast<D3D12_CLEAR_FLAGS>(0);
    if (view.clear_depth) flags = static_cast<D3D12_CLEAR_FLAGS>(flags | D3D12_CLEAR_FLAG_DEPTH);
    if (view.clear_stencil) flags = static_cast<D3D12_CLEAR_FLAGS>(flags | D3D12_CLEAR_FLAG_STENCIL);
    if (flags == 0) return true;

    if (!impl.BeginBatch()) {
        ++impl.counts.record_failed;
        return false;
    }
    impl.active_cmd.list->ClearDepthStencilView(dsv_handle, flags, view.depth_value, view.stencil_value, 0, nullptr);
    ++impl.counts.target_clears;
    ++impl.batch_ops;
    if (impl.batch_ops >= Impl::kMaxBatchOps) impl.FlushBatch();
    return true;
}

bool GuestGraphics::ClearTargetAt(std::uint64_t va, std::uint32_t value, std::size_t bytes) {
    if (impl_ == nullptr || !Ready() || va == 0 || bytes == 0) return false;
    Impl& impl = *impl_;
    if (impl.device == nullptr || impl.device->Halted()) {
        ++impl.counts.halted;
        return false;
    }
    const std::uint64_t hi = va + bytes;

    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[Impl::kMaxRtvs];
    std::uint32_t rtv_count = 0;
    struct DsvClearItem {
        D3D12_CPU_DESCRIPTOR_HANDLE handle{};
        std::uint32_t format = 0;
    };
    DsvClearItem dsvs[Impl::kMaxDsvs];
    std::uint32_t dsv_count = 0;

    for (auto& [key, entry] : impl.rtv_pool) {
        const std::uint64_t entry_hi = key.va + (entry.bytes != 0 ? entry.bytes : 4ull);
        if (key.va < hi && entry_hi > va) {
            entry.last_used_seq = ++impl.target_use_seq;
            entry.gpu_rendered = true;
            if (rtv_count < Impl::kMaxRtvs) rtvs[rtv_count++] = impl.RtvCpu(entry.slot);
        }
    }
    for (auto& [key, entry] : impl.dsv_pool) {
        const std::uint64_t entry_hi = key.va + (entry.bytes != 0 ? entry.bytes : 4ull);
        if (key.va < hi && entry_hi > va) {
            entry.last_used_seq = ++impl.target_use_seq;
            if (dsv_count < Impl::kMaxDsvs) dsvs[dsv_count++] = {impl.DsvCpu(entry.slot), key.format};
        }
    }
    if (rtv_count == 0 && dsv_count == 0) return false;

    if (!impl.BeginBatch()) {
        ++impl.counts.record_failed;
        return false;
    }
    ID3D12GraphicsCommandList* list = impl.active_cmd.list.Get();
    const float rgba[4] = {
        static_cast<float>(value & 0xFFu) / 255.0f,
        static_cast<float>((value >> 8) & 0xFFu) / 255.0f,
        static_cast<float>((value >> 16) & 0xFFu) / 255.0f,
        static_cast<float>((value >> 24) & 0xFFu) / 255.0f,
    };
    for (std::uint32_t i = 0; i < rtv_count; ++i) {
        list->ClearRenderTargetView(rtvs[i], rgba, 0, nullptr);
    }
    const float depth_val = (value == 0u) ? 0.0f : 1.0f;
    const UINT8 stencil_val = static_cast<UINT8>(value & 0xFFu);
    for (std::uint32_t i = 0; i < dsv_count; ++i) {
        D3D12_CLEAR_FLAGS flags = D3D12_CLEAR_FLAG_DEPTH;
        if (dsvs[i].format == static_cast<std::uint32_t>(bbx::d3d12::DxgiFormat::kD24UnormS8Uint) ||
            dsvs[i].format == static_cast<std::uint32_t>(bbx::d3d12::DxgiFormat::kD32FloatS8X24Uint)) {
            flags = static_cast<D3D12_CLEAR_FLAGS>(flags | D3D12_CLEAR_FLAG_STENCIL);
        }
        list->ClearDepthStencilView(dsvs[i].handle, flags, depth_val, stencil_val, 0, nullptr);
    }
    ++impl.counts.target_clears;
    ++impl.batch_ops;
    if (impl.batch_ops >= Impl::kMaxBatchOps) impl.FlushBatch();
    return true;
}

bool GuestGraphics::CopyTarget(std::uint64_t dst_va, std::uint64_t src_va, std::size_t bytes) {
    if (impl_ == nullptr || !Ready() || dst_va == 0 || src_va == 0 || dst_va == src_va || bytes == 0) return false;
    Impl& impl = *impl_;
    if (impl.device == nullptr || impl.device->Halted()) {
        ++impl.counts.halted;
        return false;
    }

    // Check color RTV pool for a target rooted at `src_va`.
    auto best_rtv = impl.rtv_pool.end();
    for (auto it = impl.rtv_pool.begin(); it != impl.rtv_pool.end(); ++it) {
        if (it->first.va == src_va) {
            if (best_rtv == impl.rtv_pool.end() || it->second.last_used_seq > best_rtv->second.last_used_seq) {
                best_rtv = it;
            }
        }
    }
    if (best_rtv != impl.rtv_pool.end()) {
        const TargetKey src_key = best_rtv->first;
        const bool src_rendered = best_rtv->second.gpu_rendered;
        best_rtv->second.last_used_seq = ++impl.target_use_seq;
        DrawTarget dst_t{};
        dst_t.index = 0;
        dst_t.base = dst_va;
        dst_t.width = src_key.width;
        dst_t.height = src_key.height;
        dst_t.format = src_key.format;
        D3D12_CPU_DESCRIPTOR_HANDLE dst_handle{};
        if (!impl.EnsureRenderTarget(dst_t, src_rendered, &dst_handle)) return false;

        const auto src_it = Impl::FindCompatibleTarget(impl.rtv_pool, src_key.va, src_key.format, src_key.width, src_key.height);
        const auto dst_it = Impl::FindCompatibleTarget(impl.rtv_pool, dst_va, src_key.format, src_key.width, src_key.height);
        if (src_it == impl.rtv_pool.end() || dst_it == impl.rtv_pool.end() ||
            src_it->second.resource == nullptr || dst_it->second.resource == nullptr ||
            src_it->second.resource.Get() == dst_it->second.resource.Get()) {
            return false;
        }
        if (src_rendered) dst_it->second.gpu_rendered = true;

        if (!impl.BeginBatch()) {
            ++impl.counts.record_failed;
            return false;
        }
        ID3D12GraphicsCommandList* list = impl.active_cmd.list.Get();
        D3D12_RESOURCE_BARRIER pre[2] = {
            TransitionBarrier(src_it->second.resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                              D3D12_RESOURCE_STATE_COPY_SOURCE),
            TransitionBarrier(dst_it->second.resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                              D3D12_RESOURCE_STATE_COPY_DEST),
        };
        list->ResourceBarrier(2, pre);
        if (src_it->first.height == dst_it->first.height) {
            list->CopyResource(dst_it->second.resource.Get(), src_it->second.resource.Get());
        } else {
            const UINT copy_h = std::min<UINT>(src_it->first.height, dst_it->first.height);
            D3D12_TEXTURE_COPY_LOCATION dst_loc{};
            dst_loc.pResource = dst_it->second.resource.Get();
            dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION src_loc{};
            src_loc.pResource = src_it->second.resource.Get();
            src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_BOX box{0, 0, 0, src_key.width, copy_h, 1};
            list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, &box);
        }
        D3D12_RESOURCE_BARRIER post[2] = {
            TransitionBarrier(src_it->second.resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                              D3D12_RESOURCE_STATE_RENDER_TARGET),
            TransitionBarrier(dst_it->second.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                              D3D12_RESOURCE_STATE_RENDER_TARGET),
        };
        list->ResourceBarrier(2, post);
        ++impl.counts.target_copies;
        ++impl.batch_ops;
        if (impl.batch_ops >= Impl::kMaxBatchOps) impl.FlushBatch();
        return true;
    }

    // Check depth DSV pool for a target rooted at `src_va`.
    auto best_dsv = impl.dsv_pool.end();
    for (auto it = impl.dsv_pool.begin(); it != impl.dsv_pool.end(); ++it) {
        if (it->first.va == src_va) {
            if (best_dsv == impl.dsv_pool.end() || it->second.last_used_seq > best_dsv->second.last_used_seq) {
                best_dsv = it;
            }
        }
    }
    if (best_dsv != impl.dsv_pool.end()) {
        const TargetKey src_key = best_dsv->first;
        best_dsv->second.last_used_seq = ++impl.target_use_seq;
        D3D12_CPU_DESCRIPTOR_HANDLE dst_handle{};
        if (!impl.EnsureDepthTarget(dst_va, src_key.format, src_key.width, src_key.height, &dst_handle)) return false;

        const auto src_it = Impl::FindCompatibleTarget(impl.dsv_pool, src_key.va, src_key.format, src_key.width, src_key.height);
        const auto dst_it = Impl::FindCompatibleTarget(impl.dsv_pool, dst_va, src_key.format, src_key.width, src_key.height);
        if (src_it == impl.dsv_pool.end() || dst_it == impl.dsv_pool.end() ||
            src_it->second.resource == nullptr || dst_it->second.resource == nullptr ||
            src_it->second.resource.Get() == dst_it->second.resource.Get()) {
            return false;
        }

        if (!impl.BeginBatch()) {
            ++impl.counts.record_failed;
            return false;
        }
        ID3D12GraphicsCommandList* list = impl.active_cmd.list.Get();
        D3D12_RESOURCE_BARRIER pre[2] = {
            TransitionBarrier(src_it->second.resource.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                              D3D12_RESOURCE_STATE_COPY_SOURCE),
            TransitionBarrier(dst_it->second.resource.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                              D3D12_RESOURCE_STATE_COPY_DEST),
        };
        list->ResourceBarrier(2, pre);
        if (src_it->first.height == dst_it->first.height) {
            list->CopyResource(dst_it->second.resource.Get(), src_it->second.resource.Get());
        } else {
            const UINT copy_h = std::min<UINT>(src_it->first.height, dst_it->first.height);
            D3D12_TEXTURE_COPY_LOCATION dst_loc{};
            dst_loc.pResource = dst_it->second.resource.Get();
            dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION src_loc{};
            src_loc.pResource = src_it->second.resource.Get();
            src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_BOX box{0, 0, 0, src_key.width, copy_h, 1};
            list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, &box);
        }
        D3D12_RESOURCE_BARRIER post[2] = {
            TransitionBarrier(src_it->second.resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                              D3D12_RESOURCE_STATE_DEPTH_WRITE),
            TransitionBarrier(dst_it->second.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                              D3D12_RESOURCE_STATE_DEPTH_WRITE),
        };
        list->ResourceBarrier(2, post);
        ++impl.counts.target_copies;
        ++impl.batch_ops;
        if (impl.batch_ops >= Impl::kMaxBatchOps) impl.FlushBatch();
        return true;
    }

    return false;
}

void GuestGraphics::ForgetRegion(std::uint64_t lo, std::uint64_t hi) {
    if (impl_ == nullptr || lo >= hi) return;
    Impl& impl = *impl_;

    bool flushed = false;
    std::uint64_t retire_fence = impl.device != nullptr ? impl.device->SubmittedValue() : 0;
    const auto ensure_flushed = [&impl, &flushed, &retire_fence]() {
        if (!flushed) {
            impl.FlushBatch();
            retire_fence = impl.device != nullptr ? impl.device->SubmittedValue() : 0;
            flushed = true;
        }
    };

    for (auto it = impl.rtv_pool.begin(); it != impl.rtv_pool.end();) {
        const std::uint64_t entry_lo = it->first.va;
        const std::uint64_t entry_hi = entry_lo + (it->second.bytes != 0 ? it->second.bytes : 4ull);
        if (entry_lo < hi && entry_hi > lo) {
            ensure_flushed();
            impl.free_rtv_slots.push_back(it->second.slot);
            impl.retired_targets.push_back({std::move(it->second.resource), it->second.bytes, retire_fence});
            it = impl.rtv_pool.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = impl.dsv_pool.begin(); it != impl.dsv_pool.end();) {
        const std::uint64_t entry_lo = it->first.va;
        const std::uint64_t entry_hi = entry_lo + (it->second.bytes != 0 ? it->second.bytes : 4ull);
        if (entry_lo < hi && entry_hi > lo) {
            ensure_flushed();
            impl.free_dsv_slots.push_back(it->second.slot);
            impl.retired_targets.push_back({std::move(it->second.resource), it->second.bytes, retire_fence});
            it = impl.dsv_pool.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = impl.tex_pool.begin(); it != impl.tex_pool.end();) {
        const std::uint64_t entry_lo = it->first.va;
        const std::uint64_t entry_hi = entry_lo + (it->second.src_bytes != 0 ? it->second.src_bytes : 4ull);
        if (entry_lo < hi && entry_hi > lo) {
            ensure_flushed();
            if (impl.tex_pool_bytes >= it->second.gpu_bytes) impl.tex_pool_bytes -= it->second.gpu_bytes;
            impl.retired_targets.push_back({std::move(it->second.resource), it->second.gpu_bytes, retire_fence});
            it = impl.tex_pool.erase(it);
        } else {
            ++it;
        }
    }
    InvalidatePrograms(lo, hi);
}

void GuestGraphics::InvalidatePrograms(std::uint64_t lo, std::uint64_t hi) {
    if (impl_ == nullptr || lo >= hi) return;
    Impl& impl = *impl_;
    for (auto it = impl.programs.begin(); it != impl.programs.end();) {
        const std::uint64_t prog_lo = it->first;
        const std::uint64_t prog_hi =
            prog_lo + static_cast<std::uint64_t>(it->second.words.size()) * sizeof(std::uint32_t);
        if (prog_lo < hi && prog_hi > lo) {
            it = impl.programs.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = impl.fetch_programs.begin(); it != impl.fetch_programs.end();) {
        const std::uint64_t prog_lo = it->first;
        const std::uint64_t prog_hi =
            prog_lo + static_cast<std::uint64_t>(it->second.words.size()) * sizeof(std::uint32_t);
        if (prog_lo < hi && prog_hi > lo) {
            it = impl.fetch_programs.erase(it);
        } else {
            ++it;
        }
    }
}

void GuestGraphics::Flush() {
    if (impl_ == nullptr) return;
    // A hung device still gets its already-recorded batch closed (the command
    // list must not be left open for the allocator's sake), but
    // ExecuteAndSignal refuses to hand it to the queue.
    impl_->FlushBatch();
}

bool GuestGraphics::HasPending() const {
    return impl_ != nullptr && impl_->batch_open;
}

bool GuestGraphics::HasRenderedTarget(std::uint64_t va, std::uint32_t width, std::uint32_t height) const {
    if (impl_ == nullptr || va == 0 || width == 0 || height == 0) return false;
    const Impl& impl = *impl_;
    const std::uint32_t max_h = (height + 63u) & ~63u;
    for (const auto& [key, entry] : impl.rtv_pool) {
        if (key.va == va && key.width == width && key.height >= height && key.height <= max_h &&
            entry.gpu_rendered && entry.resource != nullptr && IsDirectPresentFormat(key.format)) {
            return true;
        }
    }
    return false;
}

bool GuestGraphics::TryAcquirePresentTarget(std::uint64_t va, std::uint32_t width, std::uint32_t height,
                                            bbx::d3d12::ComPtr<ID3D12Resource>* out_resource,
                                            DXGI_FORMAT* out_format) const {
    if (impl_ == nullptr || va == 0 || width == 0 || height == 0 ||
        out_resource == nullptr || out_format == nullptr) {
        return false;
    }
    const Impl& impl = *impl_;
    const std::uint32_t max_h = (height + 63u) & ~63u;
    auto best = impl.rtv_pool.end();
    for (auto it = impl.rtv_pool.begin(); it != impl.rtv_pool.end(); ++it) {
        if (it->first.va == va && it->first.width == width &&
            it->first.height >= height && it->first.height <= max_h &&
            it->second.gpu_rendered && it->second.resource != nullptr && IsDirectPresentFormat(it->first.format)) {
            if (best == impl.rtv_pool.end()) {
                best = it;
            } else {
                const bool exact_it = it->first.height == height;
                const bool exact_best = best->first.height == height;
                if ((exact_it && !exact_best) ||
                    (exact_it == exact_best && it->second.last_used_seq > best->second.last_used_seq)) {
                    best = it;
                }
            }
        }
    }
    if (best == impl.rtv_pool.end()) return false;
    *out_resource = best->second.resource;
    *out_format = static_cast<DXGI_FORMAT>(best->first.format);
    return true;
}

std::string GuestGraphics::Report() const {
    if (impl_ == nullptr) return "guest graphics: none";
    const Impl& impl = *impl_;
    const std::uint64_t shaders_noted =
        impl.counts.shaders_noted + impl.shaders_noted_atomic.load(std::memory_order_relaxed);
    char line[576];
    std::snprintf(line, sizeof(line),
                  "guest graphics: %llu draw(s) in %llu batch(es) (%llu indexed, %llu indirect), "
                  "%llu clear(s), %llu copy(s), %llu shader(s) noted, %llu PSO(s) (%llu evicted, %llu failed), "
                  "%llu target(s), %llu miss(es) (vs %llu, ps %llu), %llu space-1 slot(s) (%llu srv, %llu refused)",
                  static_cast<unsigned long long>(impl.counts.drawn),
                  static_cast<unsigned long long>(impl.counts.batches),
                  static_cast<unsigned long long>(impl.counts.indexed),
                  static_cast<unsigned long long>(impl.counts.indirect),
                  static_cast<unsigned long long>(impl.counts.target_clears),
                  static_cast<unsigned long long>(impl.counts.target_copies),
                  static_cast<unsigned long long>(shaders_noted),
                  static_cast<unsigned long long>(impl.counts.created_psos),
                  static_cast<unsigned long long>(impl.counts.evicted_psos),
                  static_cast<unsigned long long>(impl.counts.bad_pso),
                  static_cast<unsigned long long>(impl.counts.targets_created),
                  static_cast<unsigned long long>(impl.counts.miss_vs + impl.counts.miss_ps),
                  static_cast<unsigned long long>(impl.counts.miss_vs),
                  static_cast<unsigned long long>(impl.counts.miss_ps),
                  static_cast<unsigned long long>(impl.counts.bindings_written),
                  static_cast<unsigned long long>(impl.counts.bindings_srv),
                  static_cast<unsigned long long>(impl.counts.bindings_refused));
    std::string out = line;
    if (impl.counts.halted != 0) {
        // A drop on purpose, and named: the GPU stopped, so these draws were
        // refused instead of queued behind work that will never retire.
        out += " (" + std::to_string(impl.counts.halted) + " refused after the GPU stopped)";
    }
    return out;
}

GuestGraphics::Counts GuestGraphics::Stats() const {
    if (impl_ == nullptr) return Counts{};
    Counts c = impl_->counts;
    c.shaders_noted += impl_->shaders_noted_atomic.load(std::memory_order_relaxed);
    return c;
}

// The four below are read from the presenting thread while the guest thread
// records, so they read the atomics published at the end of the last batch
// rather than the recording thread's own fields.
std::uint64_t GuestGraphics::LastSubmitMs() const {
    if (impl_ == nullptr) return 0;
    return impl_->diag_submit_ms.load(std::memory_order_relaxed);
}

std::uint64_t GuestGraphics::LastPsoUs() const {
    if (impl_ == nullptr) return 0;
    return impl_->diag_pso_us.load(std::memory_order_relaxed);
}

std::uint64_t GuestGraphics::LastVsKey() const {
    if (impl_ == nullptr) return 0;
    return impl_->diag_vs_key.load(std::memory_order_relaxed);
}

std::uint64_t GuestGraphics::LastPsKey() const {
    if (impl_ == nullptr) return 0;
    return impl_->diag_ps_key.load(std::memory_order_relaxed);
}

std::uint64_t GuestGraphics::Drawn() const {
    if (impl_ == nullptr) return 0;
    return impl_->diag_drawn.load(std::memory_order_relaxed);
}

std::uint64_t GuestGraphics::PsosCreated() const {
    if (impl_ == nullptr) return 0;
    return impl_->diag_psos.load(std::memory_order_relaxed);
}

void GuestGraphics::OnFrame(std::uint64_t completed) {
    if (impl_ == nullptr) return;
    impl_->ReclaimCompleted(completed);
    if (impl_->psos != nullptr) {
        const std::uint64_t retire_fence = impl_->device != nullptr ? impl_->device->SubmittedValue() : completed;
        for (const PsoKey& evicted : impl_->psos->Trim(0)) {
            const PsoMapKey key{evicted.lo, evicted.hi};
            if (const auto it = impl_->pso_objects.find(key); it != impl_->pso_objects.end()) {
                if (impl_->batch_open) {
                    impl_->batch_retired_psos.push_back(it->second);
                } else {
                    impl_->retired_psos.push_back({it->second, retire_fence});
                }
                impl_->pso_objects.erase(it);
                ++impl_->counts.evicted_psos;
            }
        }
    }
    impl_->completed = completed;
}

std::size_t GuestGraphics::TrimPsoToFloor(std::uint64_t floor) {
    if (impl_ == nullptr || impl_->psos == nullptr) return 0;
    const std::uint64_t live = impl_->psos->Stats().live_bytes;
    if (live <= floor) return 0;
    const std::uint64_t retire_fence =
        impl_->device != nullptr ? impl_->device->SubmittedValue() : 0;
    std::size_t trimmed = 0;
    for (const PsoKey& evicted : impl_->psos->Trim(live - floor)) {
        const PsoMapKey key{evicted.lo, evicted.hi};
        if (const auto it = impl_->pso_objects.find(key); it != impl_->pso_objects.end()) {
            if (impl_->batch_open) {
                impl_->batch_retired_psos.push_back(it->second);
            } else {
                impl_->retired_psos.push_back({it->second, retire_fence});
            }
            impl_->pso_objects.erase(it);
            ++impl_->counts.evicted_psos;
            ++trimmed;
        }
    }
    return trimmed;
}

}  // namespace bbx::platform
