// SPDX-License-Identifier: GPL-3.0-or-later
#include "src/host/d3d12/bbx_guest_draw.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace bbx::d3d12 {
namespace {

// The register offsets, each one copied from host/render.cpp's
// draw_inputs_from_registers rather than from a manual: the SH file is
// 0x2C00-based, so `sh[0x48]` is SPI_SHADER_PGM_LO_VS.
constexpr std::uint32_t kVsProgram = 0x48;      // LO, HI, RSRC1, RSRC2
constexpr std::uint32_t kVsUser = 0x4c;         // sixteen user SGPRs
constexpr std::uint32_t kPsProgram = 0x08;
constexpr std::uint32_t kPsUser = 0x0c;
constexpr std::uint32_t kPrimitiveType = 0x242;  // VGT_PRIMITIVE_TYPE, in the uconfig file
constexpr std::uint32_t kTargetMask = 0x8e;      // CB_TARGET_MASK
constexpr std::uint32_t kShaderMask = 0x8f;      // CB_SHADER_MASK
constexpr std::uint32_t kColFormat = 0x1c5;      // SPI_SHADER_COL_FORMAT
constexpr std::uint32_t kColor = 0x318;          // CB_COLOR0_BASE .. 0x0f words each
constexpr std::uint32_t kColorStride = 0x0f;
constexpr std::uint32_t kBlendControl = 0x1e0;   // CB_BLEND0_CONTROL..7
constexpr std::uint32_t kBlendConst = 0x105;     // CB_BLEND_RED..ALPHA (4 floats)
constexpr std::uint32_t kBaseVertex = 0x102;     // VGT_INDX_OFFSET
constexpr std::uint32_t kStencilControl = 0x10b; // DB_STENCIL_CONTROL
constexpr std::uint32_t kStencilRefMask = 0x10c; // DB_STENCILREFMASK
constexpr std::uint32_t kVport = 0x10f;          // PA_CL_VPORT_XSCALE..ZOFFSET (6 floats)
constexpr std::uint32_t kPsInputEna = 0x1b3;     // SPI_PS_INPUT_ENA
constexpr std::uint32_t kPsInControl = 0x1b6;    // SPI_PS_INPUT_CNTL_0's address select
constexpr std::uint32_t kPsInputCntl = 0x191;    // SPI_PS_INPUT_CNTL_0..31
constexpr std::uint32_t kClipCntl = 0x204;       // PA_CL_CLIP_CNTL
constexpr std::uint32_t kSuScMode = 0x205;       // PA_SU_SC_MODE_CNTL
constexpr std::uint32_t kVsOutCntl = 0x207;      // PA_CL_VS_OUT_CNTL
constexpr std::uint32_t kDepthControl = 0x200;   // DB_DEPTH_CONTROL
constexpr std::uint32_t kRenderControl = 0x00;   // DB_RENDER_CONTROL
constexpr std::uint32_t kStencilClear = 0x0a;    // DB_STENCIL_CLEAR
constexpr std::uint32_t kDepthClear = 0x0b;      // DB_DEPTH_CLEAR
constexpr std::uint32_t kZInfo = 0x10;           // DB_Z_INFO
constexpr std::uint32_t kStencilInfo = 0x11;     // DB_STENCIL_INFO
constexpr std::uint32_t kZReadBase = 0x12;       // DB_Z_READ_BASE
constexpr std::uint32_t kDepthSize = 0x16;       // DB_DEPTH_SIZE
constexpr std::uint32_t kScreenScissor = 0x0c;   // TL, BR
constexpr std::uint32_t kGenericScissor = 0x90;  // TL, BR
constexpr std::uint32_t kVportScissor = 0x94;    // TL, BR
constexpr std::uint32_t kScModeCntl0 = 0x292;    // PA_SC_MODE_CNTL_0

std::string Hex(std::uint64_t value) {
    char text[24];
    std::snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(value));
    return text;
}

float BitsToFloat(std::uint32_t bits) {
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

// The address a stage's LO/HI pair names: bits 8..39 in LO, the top eight bits of
// the 48-bit guest space in HI's low byte - matching GCN hardware and
// gnm_exec.cpp's `(sh[0x49] & 0xff) << 40 | (sh[0x48] << 8)`.
std::uint64_t CodeAddress(std::uint32_t lo, std::uint32_t hi) {
    return (static_cast<std::uint64_t>(hi & 0xffu) << 40) | (static_cast<std::uint64_t>(lo) << 8);
}

void DecodeProgram(const std::uint32_t* words, const std::uint32_t* user, DrawProgram* out) {
    out->code_va = CodeAddress(words[0], words[1]);
    out->rsrc1 = words[2];
    out->rsrc2 = words[3];
    for (int i = 0; i < 16; ++i) out->user[i] = user[i];
}

// GCN CB_BLENDn_CONTROL factor decoding matching host/render.cpp's blend_factor(),
// with Xbox Guard G4 applied: constant-alpha and blend-factor PSOs are rejected
// by Xbox consoles, so factors 13/14/19/20 clamp safely to kOne/kZero.
DrawBlendFactor DecodeBlendFactor(std::uint32_t f, bool* clamped) {
    switch (f & 0x1fu) {
    case 0: return DrawBlendFactor::kZero;
    case 1: return DrawBlendFactor::kOne;
    case 2: return DrawBlendFactor::kSrcColor;
    case 3: return DrawBlendFactor::kInvSrcColor;
    case 4: return DrawBlendFactor::kSrcAlpha;
    case 5: return DrawBlendFactor::kInvSrcAlpha;
    case 6: return DrawBlendFactor::kDestAlpha;
    case 7: return DrawBlendFactor::kInvDestAlpha;
    case 8: return DrawBlendFactor::kDestColor;
    case 9: return DrawBlendFactor::kInvDestColor;
    case 10: return DrawBlendFactor::kSrcAlphaSat;
    case 13:  // CONSTANT_COLOR (Guard G4)
    case 19:  // CONSTANT_ALPHA (Guard G4)
        if (clamped) *clamped = true;
        return DrawBlendFactor::kOne;
    case 14:  // ONE_MINUS_CONSTANT_COLOR (Guard G4)
    case 20:  // ONE_MINUS_CONSTANT_ALPHA (Guard G4)
        if (clamped) *clamped = true;
        return DrawBlendFactor::kZero;
    case 15: return DrawBlendFactor::kSrc1Color;
    case 16: return DrawBlendFactor::kInvSrc1Color;
    case 17: return DrawBlendFactor::kSrc1Alpha;
    case 18: return DrawBlendFactor::kInvSrc1Alpha;
    default: return DrawBlendFactor::kOne;
    }
}

DrawBlendOp DecodeBlendOp(std::uint32_t op) {
    switch (op & 7u) {
    case 0: return DrawBlendOp::kAdd;
    case 1: return DrawBlendOp::kSubtract;
    case 2: return DrawBlendOp::kMin;
    case 3: return DrawBlendOp::kMax;
    case 4: return DrawBlendOp::kRevSubtract;
    default: return DrawBlendOp::kAdd;
    }
}

DrawCompareOp DecodeCompareOp(std::uint32_t op) {
    switch (op & 7u) {
    case 0: return DrawCompareOp::kNever;
    case 1: return DrawCompareOp::kLess;
    case 2: return DrawCompareOp::kEqual;
    case 3: return DrawCompareOp::kLessEqual;
    case 4: return DrawCompareOp::kGreater;
    case 5: return DrawCompareOp::kNotEqual;
    case 6: return DrawCompareOp::kGreaterEqual;
    case 7: return DrawCompareOp::kAlways;
    default: return DrawCompareOp::kAlways;
    }
}

DrawStencilOp DecodeStencilOp(std::uint32_t op) {
    switch (op & 0xfu) {
    case 0: return DrawStencilOp::kKeep;
    case 1: return DrawStencilOp::kZero;
    case 2: return DrawStencilOp::kKeep;     // ONES -> keep (matches render.cpp)
    case 3: return DrawStencilOp::kReplace;  // REPLACE_TEST
    case 4: return DrawStencilOp::kReplace;  // REPLACE_OP
    case 5: return DrawStencilOp::kIncrSat;
    case 6: return DrawStencilOp::kDecrSat;
    case 7: return DrawStencilOp::kInvert;
    case 8: return DrawStencilOp::kIncr;
    case 9: return DrawStencilOp::kDecr;
    default: return DrawStencilOp::kKeep;
    }
}

// The scissor: the generic and screen scissors intersected (a zero bottom-right
// corner on one leaves the other alone), everything when that is empty - exactly
// host/render.cpp's draw_scissor - and viewport scissor 0 when PA_SC_MODE_CNTL_0
// enables it (bit 1).
void DecodeScissorFromInputs(const GxDrawInputs& in, std::int32_t out[4]) {
    const auto tl = [](std::uint32_t v) {
        return std::make_pair(static_cast<std::int32_t>(v & 0x7fffu),
                              static_cast<std::int32_t>((v >> 16) & 0x7fffu));
    };
    const auto [sx0, sy0] = tl(in.screen_scissor[0]);
    const auto [sx1, sy1] = tl(in.screen_scissor[1]);
    const auto [gx0, gy0] = tl(in.generic_scissor[0]);
    const auto [gx1, gy1] = tl(in.generic_scissor[1]);
    std::int32_t x0 = std::max(sx0, gx0), y0 = std::max(sy0, gy0);
    std::int32_t x1 = sx1 && gx1 ? std::min(sx1, gx1) : std::max(sx1, gx1);
    std::int32_t y1 = sy1 && gy1 ? std::min(sy1, gy1) : std::max(sy1, gy1);
    if (x1 <= x0 || y1 <= y0) {
        x0 = 0;
        y0 = 0;
        x1 = 16384;
        y1 = 16384;
    }
    if ((in.sc_mode_cntl_0 & 2u) != 0) {
        const auto [vx0, vy0] = tl(in.vport_scissor[0]);
        const auto [vx1, vy1] = tl(in.vport_scissor[1]);
        x0 = std::max(x0, vx0);
        y0 = std::max(y0, vy0);
        x1 = std::max(x0, std::min(x1, vx1));
        y1 = std::max(y0, std::min(y1, vy1));
    }
    out[0] = x0;
    out[1] = y0;
    out[2] = x1;
    out[3] = y1;
}

void DecodeViewportFromInputs(const GxDrawInputs& in, DrawViewport* out) {
    const float xs = in.vport[0];
    const float xo = in.vport[1];
    const float ys = in.vport[2];
    const float yo = in.vport[3];
    const float zs = in.vport[4];
    const float zo = in.vport[5];
    const float w = 2.0f * std::fabs(xs);
    const float h = 2.0f * std::fabs(ys);
    if (std::isfinite(w) && std::isfinite(h) && w > 0.0f && h > 0.0f) {
        out->x = xo - std::fabs(xs);
        out->y = yo - std::fabs(ys);
        out->width = w;
        out->height = h;
        if (zs != 0.0f || zo != 0.0f) {
            const float z0 = zo;
            const float z1 = zo + zs;
            out->min_depth = std::clamp(std::min(z0, z1), 0.0f, 1.0f);
            out->max_depth = std::clamp(std::max(z0, z1), 0.0f, 1.0f);
        } else {
            out->min_depth = 0.0f;
            out->max_depth = 1.0f;
        }
        out->valid = true;
    } else {
        *out = DrawViewport{};
    }
}

float HalfBitsToFloat(std::uint16_t h) {
    const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000u) << 16;
    const std::uint32_t exp = (h >> 10) & 0x1fu;
    const std::uint32_t mant = h & 0x03ffu;
    std::uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            float val = std::ldexp(static_cast<float>(mant), -24);
            if (sign != 0) val = -val;
            return val;
        }
    } else if (exp == 31) {
        bits = sign | 0x7f800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    return BitsToFloat(bits);
}

std::uint32_t FloatToBits(float v) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

bool VertexFormatLayout(std::uint32_t dfmt, int* out_count, int out_bits[4]) {
    switch (dfmt) {
    case 1: *out_count = 1; out_bits[0] = 8; return true;
    case 2: *out_count = 1; out_bits[0] = 16; return true;
    case 3: *out_count = 2; out_bits[0] = out_bits[1] = 8; return true;
    case 4: *out_count = 1; out_bits[0] = 32; return true;
    case 5: *out_count = 2; out_bits[0] = out_bits[1] = 16; return true;
    case 6: *out_count = 3; out_bits[0] = 10; out_bits[1] = 11; out_bits[2] = 11; return true;
    case 7: *out_count = 3; out_bits[0] = 11; out_bits[1] = 11; out_bits[2] = 10; return true;
    case 8: *out_count = 4; out_bits[0] = 10; out_bits[1] = 10; out_bits[2] = 10; out_bits[3] = 2; return true;
    case 9: *out_count = 4; out_bits[0] = 2; out_bits[1] = 10; out_bits[2] = 10; out_bits[3] = 10; return true;
    case 10: *out_count = 4; out_bits[0] = out_bits[1] = out_bits[2] = out_bits[3] = 8; return true;
    case 11: *out_count = 2; out_bits[0] = out_bits[1] = 32; return true;
    case 12: *out_count = 4; out_bits[0] = out_bits[1] = out_bits[2] = out_bits[3] = 16; return true;
    case 13: *out_count = 3; out_bits[0] = out_bits[1] = out_bits[2] = 32; return true;
    case 14: *out_count = 4; out_bits[0] = out_bits[1] = out_bits[2] = out_bits[3] = 32; return true;
    default: return false;
    }
}

std::int32_t SignExtendBits(std::uint32_t raw, int bits) {
    if (bits >= 32) return static_cast<std::int32_t>(raw);
    const std::uint32_t mask = (1u << bits) - 1u;
    const std::uint32_t sign = 1u << (bits - 1);
    const std::uint32_t v = raw & mask;
    return static_cast<std::int32_t>((v ^ sign) - sign);
}

std::uint32_t ConvertVertexComponent(std::uint32_t raw, int bits, std::uint32_t nfmt) {
    switch (nfmt & 7u) {
    case 0: {  // UNORM
        if (bits >= 32) return FloatToBits(static_cast<float>(static_cast<double>(raw) / 4294967295.0));
        const float denom = static_cast<float>((1u << bits) - 1u);
        return FloatToBits(static_cast<float>(raw & ((1u << bits) - 1u)) / denom);
    }
    case 1: {  // SNORM
        if (bits <= 1) return FloatToBits(0.0f);
        const std::int32_t sv = SignExtendBits(raw, bits);
        const float denom = static_cast<float>((1 << (bits - 1)) - 1);
        return FloatToBits(std::clamp(static_cast<float>(sv) / denom, -1.0f, 1.0f));
    }
    case 2:  // USCALED
        return FloatToBits(static_cast<float>(bits >= 32 ? raw : (raw & ((1u << bits) - 1u))));
    case 3:  // SSCALED
        return FloatToBits(static_cast<float>(SignExtendBits(raw, bits)));
    case 4:  // UINT
        return bits >= 32 ? raw : (raw & ((1u << bits) - 1u));
    case 5:  // SINT
        return static_cast<std::uint32_t>(SignExtendBits(raw, bits));
    case 7:  // FLOAT
        if (bits == 32) return raw;
        if (bits == 16) return FloatToBits(HalfBitsToFloat(static_cast<std::uint16_t>(raw & 0xffffu)));
        if (bits == 11) {
            const std::uint32_t e = (raw >> 6) & 0x1fu;
            const std::uint32_t m = raw & 0x3fu;
            if (e == 0) return FloatToBits(std::ldexp(static_cast<float>(m), -20));
            if (e == 31) return 0x7f800000u | (m << 17);
            return ((e + 112u) << 23) | (m << 17);
        }
        if (bits == 10) {
            const std::uint32_t e = (raw >> 5) & 0x1fu;
            const std::uint32_t m = raw & 0x1fu;
            if (e == 0) return FloatToBits(std::ldexp(static_cast<float>(m), -19));
            if (e == 31) return 0x7f800000u | (m << 18);
            return ((e + 112u) << 23) | (m << 18);
        }
        return FloatToBits(0.0f);
    default:
        return 0u;
    }
}

std::uint32_t Fnv1a32(std::uint32_t h, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        h ^= (v >> (i * 8)) & 0xffu;
        h *= 16777619u;
    }
    return h;
}

DrawIdentity Refuse(const DrawIdentity& identity, DrawVerdict verdict, std::string why) {
    DrawIdentity out = identity;
    out.verdict = verdict;
    out.why = std::move(why);
    return out;
}

}  // namespace

const char* DrawVerdictName(DrawVerdict verdict) {
    switch (verdict) {
    case DrawVerdict::kOk: return "ok";
    case DrawVerdict::kNoVertexProgram: return "no vertex program";
    case DrawVerdict::kNoPixelProgram: return "no pixel program";
    case DrawVerdict::kNoTarget: return "no render target is enabled";
    case DrawVerdict::kUnknownTargetFormat: return "a render target's format is not one this port maps";
    case DrawVerdict::kNoTargetExtent: return "a render target's pitch and format give no pixels";
    case DrawVerdict::kExtraStage: return "the draw enables a stage this port does not draw";
    }
    return "?";
}

DrawTopologyInfo DecodeTopology(std::uint32_t prim) {
    switch (prim) {
    case 1: return {DrawTopologyType::kPoint, DrawTopology::kPointList, false, true};
    case 2: return {DrawTopologyType::kLine, DrawTopology::kLineList, false, true};
    case 3: return {DrawTopologyType::kLine, DrawTopology::kLineStrip, false, true};
    case 4: return {DrawTopologyType::kTriangle, DrawTopology::kTriangleList, false, true};
    case 5: return {DrawTopologyType::kTriangle, DrawTopology::kTriangleList, false, true};  // fan -> list fallback
    case 6: return {DrawTopologyType::kTriangle, DrawTopology::kTriangleStrip, false, true};
    case 9: return {DrawTopologyType::kTriangle, DrawTopology::kTriangleList, false, true};  // patch control points
    case 17: return {DrawTopologyType::kTriangle, DrawTopology::kTriangleList, true, true};  // rect list
    default: return {};
    }
}

GxDrawInputs InputsFromRegisters(const std::uint32_t* sh, const std::uint32_t* ctx,
                                 const std::uint32_t* uconfig) {
    GxDrawInputs in{};
    if (sh == nullptr || ctx == nullptr || uconfig == nullptr) return in;
    std::memcpy(in.vs_pgm, sh + kVsProgram, sizeof(in.vs_pgm));
    std::memcpy(in.ps_pgm, sh + kPsProgram, sizeof(in.ps_pgm));
    std::memcpy(in.vs_user, sh + kVsUser, sizeof(in.vs_user));
    std::memcpy(in.ps_user, sh + kPsUser, sizeof(in.ps_user));
    in.prim = uconfig[kPrimitiveType];
    in.target_mask = ctx[kTargetMask];
    in.cb_shader_mask = ctx[kShaderMask];
    in.ps_col_format = ctx[kColFormat];
    for (std::uint32_t t = 0; t < 8; ++t) {
        std::memcpy(in.color[t], ctx + kColor + t * kColorStride, sizeof(in.color[t]));
        in.blend[t] = ctx[kBlendControl + t];
    }
    for (int i = 0; i < 4; ++i) {
        in.blend_const[i] = BitsToFloat(ctx[kBlendConst + static_cast<std::uint32_t>(i)]);
    }
    in.depth_control = ctx[kDepthControl];
    in.stencil_control = ctx[kStencilControl];
    in.stencil_ref = ctx[kStencilRefMask];
    in.stencil_ref_bf = ctx[kStencilRefMask + 1];
    in.render_control = ctx[kRenderControl];
    in.depth_clear = ctx[kDepthClear];
    in.stencil_clear = ctx[kStencilClear];
    in.z_info = ctx[kZInfo];
    in.stencil_info = ctx[kStencilInfo];
    in.z_read_base = ctx[kZReadBase];
    in.depth_size = ctx[kDepthSize];
    in.su_sc_mode = ctx[kSuScMode];
    in.clip_cntl = ctx[kClipCntl];
    in.ps_input_ena = ctx[kPsInputEna];
    in.ps_in_control = ctx[kPsInControl];
    in.vs_out_cntl = ctx[kVsOutCntl];
    std::memcpy(in.ps_input_cntl, ctx + kPsInputCntl, sizeof(in.ps_input_cntl));
    for (int i = 0; i < 6; ++i) {
        in.vport[i] = BitsToFloat(ctx[kVport + static_cast<std::uint32_t>(i)]);
    }
    in.screen_scissor[0] = ctx[kScreenScissor];
    in.screen_scissor[1] = ctx[kScreenScissor + 1];
    in.generic_scissor[0] = ctx[kGenericScissor];
    in.generic_scissor[1] = ctx[kGenericScissor + 1];
    in.vport_scissor[0] = ctx[kVportScissor];
    in.vport_scissor[1] = ctx[kVportScissor + 1];
    in.sc_mode_cntl_0 = ctx[kScModeCntl0];
    in.base_vertex = static_cast<std::int32_t>(ctx[kBaseVertex]);
    return in;
}

GxDrawInputs MergeGxDrawInputs(const GxDrawInputs& reg_inputs, const GxDrawInputs& partial_gx) {
    // Matches `render.cpp:24071-24084` (`d.gx_partial` for YEBIS post-processing):
    // program addresses, user SGPRs, PS linkage, shader mask, and col_format come
    // from GX's object state while targets, blend, depth, and scissors come from
    // the context register file.
    GxDrawInputs merged = reg_inputs;
    std::memcpy(merged.vs_pgm, partial_gx.vs_pgm, sizeof(merged.vs_pgm));
    std::memcpy(merged.ps_pgm, partial_gx.ps_pgm, sizeof(merged.ps_pgm));
    std::memcpy(merged.vs_user, partial_gx.vs_user, sizeof(merged.vs_user));
    std::memcpy(merged.ps_user, partial_gx.ps_user, sizeof(merged.ps_user));
    std::memcpy(merged.ps_input_cntl, partial_gx.ps_input_cntl, sizeof(merged.ps_input_cntl));
    merged.ps_input_count = partial_gx.ps_input_count;
    merged.vs_out_cntl = partial_gx.vs_out_cntl;
    merged.ps_input_ena = partial_gx.ps_input_ena;
    merged.ps_in_control = partial_gx.ps_in_control;
    merged.cb_shader_mask = partial_gx.cb_shader_mask;
    merged.ps_col_format = partial_gx.ps_col_format;
    return merged;
}

DrawIdentity DecodeDrawInputs(const GxDrawInputs& in, std::uint32_t stages) {
    DrawIdentity out;
    if ((stages & 0x7u) != 0 || in.gs || in.tess) {
        const std::string detail = (stages & 0x7u) != 0
                                       ? ("VGT_SHADER_STAGES_EN " + Hex(stages))
                                       : std::string(in.tess ? "GX tessellation" : "GX geometry stage");
        return Refuse(out, DrawVerdict::kExtraStage,
                      detail + " enables a stage other than VS/PS, and this port draws VS/PS");
    }

    DecodeProgram(in.vs_pgm, in.vs_user, &out.vs);
    DecodeProgram(in.ps_pgm, in.ps_user, &out.ps);
    out.ps_input_ena = in.ps_input_ena;
    out.ps_in_control = in.ps_in_control;
    out.vs_out_cntl = in.vs_out_cntl;
    out.target_mask = in.target_mask;
    out.shader_mask = in.cb_shader_mask;
    out.col_format = in.ps_col_format;
    out.z_info = in.z_info;
    out.prim = in.prim;
    out.base_vertex = in.base_vertex;
    std::memcpy(out.ps_input_cntl, in.ps_input_cntl, sizeof(out.ps_input_cntl));
    std::memcpy(out.blend_const, in.blend_const, sizeof(out.blend_const));
    DecodeScissorFromInputs(in, out.scissor);
    DecodeViewportFromInputs(in, &out.viewport);

    // Rasterizer state: PA_SU_SC_MODE_CNTL & PA_CL_CLIP_CNTL (render.cpp:3874-3880).
    const std::uint32_t su_mode = in.su_sc_mode;
    out.raster.cull_front = (su_mode & 1u) != 0;
    out.raster.cull_back = (su_mode & 2u) != 0;
    out.raster.front_cw = (su_mode & 4u) != 0;
    out.raster.wireframe = ((su_mode & 0x10u) != 0) && (((su_mode >> 5) & 7u) == 1u);
    const std::uint32_t clip = in.clip_cntl;
    out.raster.depth_clip = (clip & ((1u << 16) | (1u << 26) | (1u << 27))) == 0;

    // Blend state per target slot 0..7 (CB_BLENDn_CONTROL, render.cpp:3992-4005).
    for (std::uint32_t t = 0; t < 8; ++t) {
        DrawBlendTarget& b = out.blend[t];
        const std::uint32_t bc = in.blend[t];
        const std::uint32_t target_nibble = (out.target_mask >> (4 * t)) & 0xfu;
        const std::uint32_t shader_nibble = (out.shader_mask >> (4 * t)) & 0xfu;
        b.write_mask = static_cast<std::uint8_t>(target_nibble & shader_nibble);
        const bool blend_bypass = ((in.color[t][4] >> 16) & 1u) != 0;
        b.enable = !blend_bypass && (bc & (1u << 30)) != 0;
        if (b.enable) {
            bool clamped = false;
            b.src_color = DecodeBlendFactor(bc & 0x1fu, &clamped);
            b.color_op = DecodeBlendOp((bc >> 5) & 7u);
            b.dst_color = DecodeBlendFactor((bc >> 8) & 0x1fu, &clamped);
            if ((bc & (1u << 29)) != 0) {  // SEPARATE_ALPHA_BLEND
                b.src_alpha = DecodeBlendFactor((bc >> 16) & 0x1fu, &clamped);
                b.alpha_op = DecodeBlendOp((bc >> 21) & 7u);
                b.dst_alpha = DecodeBlendFactor((bc >> 24) & 0x1fu, &clamped);
            } else {
                b.src_alpha = b.src_color;
                b.alpha_op = b.color_op;
                b.dst_alpha = b.dst_color;
            }
            b.clamped_constant_factor = clamped;
            if (clamped) out.clamped_constant_blend = true;
        }
    }

    // Color render targets: CB_COLORn_PITCH is in 8-pixel units and CB_COLORn_SLICE
    // is in 64-pixel (8x8 micro-tile) units (`render.cpp:22958-22971`). When GX
    // provides `color_extent[t] = (w << 16) | h`, prefer exact unpadded dimensions
    // so GX draws and ClearView hit the identical `TargetKey` in `GuestGraphics`.
    for (std::uint32_t t = 0; t < 8; ++t) {
        const std::uint32_t* c = in.color[t];
        const std::uint32_t mask = (out.target_mask >> (4 * t)) & 0xfu;
        if (mask == 0 || c[0] == 0) continue;
        const std::uint32_t info = c[4];
        const std::uint32_t number_type = (info >> 8) & 7u;
        const std::uint32_t nfmt = number_type == 6u ? 9u : number_type;
        const FormatInfo format = FromGcnFormat((info >> 2) & 0x1fu, nfmt, (info >> 11) & 3u);
        if (!format.valid()) {
            return Refuse(out, DrawVerdict::kUnknownTargetFormat,
                          "target " + std::to_string(t) + " has CB_COLOR" + std::to_string(t) + "_INFO format " +
                              std::to_string((info >> 2) & 0x1fu) + " number type " + std::to_string((info >> 8) & 7u) +
                              ", which this port does not map");
        }
        const std::uint32_t pitch_px = ((c[1] & 0x7ffu) + 1u) * 8u;
        const std::uint32_t slice_px = ((c[2] & 0x3fffffu) + 1u) * 64u;
        const std::uint32_t padded_h = slice_px / pitch_px;
        if (padded_h == 0) {
            return Refuse(out, DrawVerdict::kNoTargetExtent,
                          "target " + std::to_string(t) + " has a pitch of " + std::to_string(pitch_px) +
                              " pixels and a slice of " + std::to_string(slice_px) + " pixels");
        }
        std::uint32_t width = pitch_px;
        std::uint32_t height = padded_h;
        if (in.color_extent[t] != 0) {
            const std::uint32_t ew = in.color_extent[t] >> 16;
            const std::uint32_t eh = in.color_extent[t] & 0xffffu;
            if (ew > 0 && eh > 0 && ew <= pitch_px && eh <= padded_h) {
                width = ew;
                height = eh;
            }
        }
        const bool linear_general = ((info >> 7) & 1u) != 0;
        DrawTarget& target = out.targets[out.target_count++];
        target.index = t;
        target.base = (static_cast<std::uint64_t>(c[0]) << 8) |
                      (linear_general ? static_cast<std::uint64_t>(c[3] & 0xffu) : 0ull);
        target.format = static_cast<std::uint32_t>(format.format);
        target.srgb = format.srgb;
        target.width = width;
        target.height = height;
        target.set_mask = mask;
    }

    // Depth-stencil state + DB_RENDER_CONTROL fast clears.
    const std::uint32_t z_format = out.z_info & 3u;
    const bool stencil = (in.stencil_info & 1u) != 0;
    const std::uint32_t dc = in.depth_control;
    const std::uint32_t sc = in.stencil_control;
    const std::uint32_t sref = in.stencil_ref;
    out.depth_write = (dc & 2u) != 0;
    out.depth_stencil.depth_test = (dc & 2u) != 0;
    out.depth_stencil.depth_write_enable = (dc & 4u) != 0;
    out.depth_stencil.depth_func = DecodeCompareOp((dc >> 4) & 7u);
    out.depth_stencil.stencil_enable = (dc & 1u) != 0;
    out.depth_stencil.backface_enable = (dc & (1u << 7)) != 0;
    out.depth_stencil.stencil_ref = static_cast<std::uint8_t>(sref & 0xffu);
    out.depth_stencil.stencil_read_mask = static_cast<std::uint8_t>((sref >> 8) & 0xffu);
    out.depth_stencil.stencil_write_mask = static_cast<std::uint8_t>((sref >> 16) & 0xffu);
    out.depth_stencil.front.fail_op = DecodeStencilOp(sc & 0xfu);
    out.depth_stencil.front.pass_op = DecodeStencilOp((sc >> 4) & 0xfu);
    out.depth_stencil.front.depth_fail_op = DecodeStencilOp((sc >> 8) & 0xfu);
    out.depth_stencil.front.func = DecodeCompareOp((dc >> 8) & 7u);
    out.depth_stencil.back = out.depth_stencil.front;
    if (out.depth_stencil.backface_enable) {
        out.depth_stencil.back.fail_op = DecodeStencilOp((sc >> 12) & 0xfu);
        out.depth_stencil.back.pass_op = DecodeStencilOp((sc >> 16) & 0xfu);
        out.depth_stencil.back.depth_fail_op = DecodeStencilOp((sc >> 20) & 0xfu);
        out.depth_stencil.back.func = DecodeCompareOp((dc >> 20) & 7u);
    }
    out.depth_stencil.depth_base = static_cast<std::uint64_t>(in.z_read_base) << 8;
    if (in.depth_extent != 0) {
        const std::uint32_t dw = in.depth_extent >> 16;
        const std::uint32_t dh = in.depth_extent & 0xffffu;
        if (dw > 0 && dh > 0) {
            out.depth_stencil.depth_width = dw;
            out.depth_stencil.depth_height = dh;
        }
    }
    if ((out.depth_stencil.depth_width == 0 || out.depth_stencil.depth_height == 0) &&
        in.depth_size != 0) {
        out.depth_stencil.depth_width = ((in.depth_size & 0x7ffu) + 1u) * 8u;
        out.depth_stencil.depth_height = (((in.depth_size >> 11) & 0x7ffu) + 1u) * 8u;
    }
    if (z_format != 0 || stencil) {
        out.depth_format = static_cast<std::uint32_t>(FromDepthFormat(z_format, stencil).format);
    }
    if (out.depth_format != 0 && out.depth_stencil.depth_base != 0 &&
        (in.render_control & 3u) != 0) {
        out.render_control_clear_depth = (in.render_control & 1u) != 0 && z_format != 0;
        out.render_control_clear_stencil = (in.render_control & 2u) != 0 && stencil;
        out.depth_clear_value = BitsToFloat(in.depth_clear);
        out.stencil_clear_value = static_cast<std::uint8_t>(in.stencil_clear & 0xffu);
    }

    const bool has_color = out.target_count > 0 && out.shader_mask != 0;
    if (!has_color) {
        out.target_count = 0;
        const bool has_dsv_clear = out.render_control_clear_depth || out.render_control_clear_stencil;
        const bool has_dsv_write = out.depth_format != 0 && out.depth_stencil.depth_base != 0 &&
                                   (out.depth_stencil.depth_write_enable || out.depth_stencil.stencil_enable);
        // Pure DB_RENDER_CONTROL depth/stencil fast-clear draw (`render.cpp:24237-24250`):
        // clears DSV without rasterizing when there is no color target, no PS, and no DSV write.
        if (has_dsv_clear && !out.ps.present() && !has_dsv_write) {
            out.clear_only_draw = true;
            out.verdict = DrawVerdict::kOk;
            return out;
        }
        if (has_dsv_write) {
            if (!out.vs.present()) {
                return Refuse(out, DrawVerdict::kNoVertexProgram,
                              "SPI_SHADER_PGM_LO/HI_VS are " + Hex(in.vs_pgm[0]) + "/" + Hex(in.vs_pgm[1]));
            }
            out.verdict = DrawVerdict::kOk;
            return out;
        }
        if (!out.vs.present()) {
            return Refuse(out, DrawVerdict::kNoVertexProgram,
                          "SPI_SHADER_PGM_LO/HI_VS are " + Hex(in.vs_pgm[0]) + "/" + Hex(in.vs_pgm[1]));
        }
        if (!out.ps.present()) {
            return Refuse(out, DrawVerdict::kNoPixelProgram,
                          "SPI_SHADER_PGM_LO/HI_PS are " + Hex(in.ps_pgm[0]) + "/" + Hex(in.ps_pgm[1]));
        }
        return Refuse(out, DrawVerdict::kNoTarget,
                      "CB_TARGET_MASK " + Hex(out.target_mask) + " and CB_SHADER_MASK " + Hex(out.shader_mask) +
                          " select no target");
    }

    if (!out.vs.present()) {
        return Refuse(out, DrawVerdict::kNoVertexProgram,
                      "SPI_SHADER_PGM_LO/HI_VS are " + Hex(in.vs_pgm[0]) + "/" + Hex(in.vs_pgm[1]));
    }
    if (!out.ps.present()) {
        return Refuse(out, DrawVerdict::kNoPixelProgram,
                      "SPI_SHADER_PGM_LO/HI_PS are " + Hex(in.ps_pgm[0]) + "/" + Hex(in.ps_pgm[1]));
    }
    out.verdict = DrawVerdict::kOk;
    return out;
}

DrawIdentity DecodeDraw(const std::uint32_t* sh, const std::uint32_t* ctx, const std::uint32_t* uconfig,
                        std::uint32_t stages) {
    if (sh == nullptr || ctx == nullptr || uconfig == nullptr) {
        DrawIdentity out;
        out.verdict = DrawVerdict::kNoVertexProgram;
        out.why = "the draw has no register file";
        return out;
    }
    return DecodeDrawInputs(InputsFromRegisters(sh, ctx, uconfig), stages);
}

PsoKey GraphicsPsoKey(std::uint64_t vs_key, std::uint64_t ps_key, const DrawIdentity& identity,
                      std::span<const std::uint32_t> input_formats) {
    PsoKeyInput in{};
    in.vs = vs_key;
    in.ps = ps_key;
    if (!input_formats.empty()) {
        std::uint64_t il_hash = 1469598103934665603ull;
        const auto mix32 = [&il_hash](std::uint32_t v) {
            for (int b = 0; b < 4; ++b) {
                il_hash ^= (v >> (b * 8)) & 0xffu;
                il_hash *= 1099511628211ull;
            }
        };
        mix32(static_cast<std::uint32_t>(input_formats.size()));
        for (const std::uint32_t fmt : input_formats) mix32(fmt);
        in.input_layout = il_hash;
    }
    // Attachment N is CB slot N, gaps included (matches render.cpp:3963).
    std::uint8_t num_rtvs = 0;
    for (std::uint32_t i = 0; i < identity.target_count; ++i) {
        const DrawTarget& t = identity.targets[i];
        if (t.index < 8) {
            in.rtv_formats[t.index] = t.format;
            if (static_cast<std::uint8_t>(t.index + 1) > num_rtvs) {
                num_rtvs = static_cast<std::uint8_t>(t.index + 1);
            }
        }
    }
    in.rtv_count = num_rtvs;
    const bool active_dsv = identity.depth_format != 0 && identity.depth_stencil.depth_base != 0 &&
                            (identity.depth_stencil.depth_test || identity.depth_stencil.stencil_enable);
    in.dsv_format = active_dsv ? identity.depth_format : 0u;
    in.sample_count = 1;

    std::uint32_t blend_hash = 2166136261u;
    for (std::uint8_t t = 0; t < num_rtvs; ++t) {
        const DrawBlendTarget& b = identity.blend[t];
        const std::uint32_t packed = (b.enable ? 1u : 0u) | (static_cast<std::uint32_t>(b.src_color) << 1) |
                                     (static_cast<std::uint32_t>(b.dst_color) << 5) |
                                     (static_cast<std::uint32_t>(b.color_op) << 9) |
                                     (static_cast<std::uint32_t>(b.src_alpha) << 12) |
                                     (static_cast<std::uint32_t>(b.dst_alpha) << 16) |
                                     (static_cast<std::uint32_t>(b.alpha_op) << 20) |
                                     (static_cast<std::uint32_t>(b.write_mask) << 24);
        blend_hash = Fnv1a32(blend_hash, packed);
    }
    in.blend = blend_hash;

    const DrawDepthStencil& ds = identity.depth_stencil;
    std::uint32_t ds_hash = 2166136261u;
    ds_hash = Fnv1a32(ds_hash, (ds.depth_test ? 1u : 0u) | (ds.depth_write_enable ? 2u : 0u) |
                                   (static_cast<std::uint32_t>(ds.depth_func) << 2) | (ds.stencil_enable ? 32u : 0u) |
                                   (ds.backface_enable ? 64u : 0u) |
                                   (static_cast<std::uint32_t>(ds.stencil_read_mask) << 8) |
                                   (static_cast<std::uint32_t>(ds.stencil_write_mask) << 16));
    ds_hash = Fnv1a32(ds_hash, static_cast<std::uint32_t>(ds.front.fail_op) |
                                   (static_cast<std::uint32_t>(ds.front.depth_fail_op) << 4) |
                                   (static_cast<std::uint32_t>(ds.front.pass_op) << 8) |
                                   (static_cast<std::uint32_t>(ds.front.func) << 12) |
                                   (static_cast<std::uint32_t>(ds.back.fail_op) << 16) |
                                   (static_cast<std::uint32_t>(ds.back.depth_fail_op) << 20) |
                                   (static_cast<std::uint32_t>(ds.back.pass_op) << 24) |
                                   (static_cast<std::uint32_t>(ds.back.func) << 28));
    in.depth_stencil = ds_hash;

    const DrawRasterizer& r = identity.raster;
    in.rasterizer = (r.cull_front ? 1u : 0u) | (r.cull_back ? 2u : 0u) | (r.front_cw ? 4u : 0u) |
                    (r.wireframe ? 8u : 0u) | (r.depth_clip ? 16u : 0u);
    in.root_signature = 1;  // rs-1.0 guest graphics
    in.bindless = 0;        // descriptor tables
    in.feature_level = 0x1100;
    in.pso_library = 0;     // console does not use a pipeline library
    in.topology = static_cast<std::uint32_t>(DecodeTopology(identity.prim).type);
    return MakePsoKey(in);
}

std::uint64_t DrawFingerprint(const DrawIdentity& identity) {
    // FNV-1a over the fields that select the pipeline and the targets it writes:
    // the two programs, the masks and formats, the depth format, the scissor. It
    // is a log-deduplication key, not an identity anything is built from.
    std::uint64_t hash = 1469598103934665603ull;
    const auto mix = [&hash](std::uint64_t value) {
        for (int byte = 0; byte < 8; ++byte) {
            hash ^= (value >> (byte * 8)) & 0xffu;
            hash *= 1099511628211ull;
        }
    };
    mix(static_cast<std::uint64_t>(identity.verdict));
    mix(identity.vs.code_va);
    mix(identity.ps.code_va);
    mix(identity.vs.rsrc1);
    mix(identity.ps.rsrc1);
    mix(identity.ps_input_ena);
    mix(identity.vs_out_cntl);
    mix(identity.depth_format);
    mix(identity.target_count);
    for (std::uint32_t i = 0; i < identity.target_count; ++i) {
        mix(identity.targets[i].base);
        mix(identity.targets[i].format);
        mix(identity.targets[i].width);
        mix(identity.targets[i].height);
    }
    for (int i = 0; i < 4; ++i) mix(static_cast<std::uint64_t>(identity.scissor[i]));
    return hash;
}

std::string DrawIdentityLine(const DrawIdentity& identity) {
    if (identity.verdict != DrawVerdict::kOk) {
        return std::string("draw refused (") + DrawVerdictName(identity.verdict) + "): " + identity.why;
    }
    std::string line = "vs " + Hex(identity.vs.code_va) + " ps " + Hex(identity.ps.code_va) + ", " +
                       std::to_string(identity.target_count) + " target(s):";
    for (std::uint32_t i = 0; i < identity.target_count; ++i) {
        const DrawTarget& t = identity.targets[i];
        line += " [" + std::to_string(t.index) + "] " + Hex(t.base) + " " + std::to_string(t.width) + "x" +
                std::to_string(t.height) + " format " + std::to_string(t.format) + (t.srgb ? " srgb" : "");
    }
    line += ", depth format " + std::to_string(identity.depth_format) + (identity.depth_write ? " (written)" : "");
    line += ", scissor " + std::to_string(identity.scissor[0]) + "," + std::to_string(identity.scissor[1]) + ".." +
            std::to_string(identity.scissor[2]) + "," + std::to_string(identity.scissor[3]);
    return line;
}

DecodedClearView DecodeClearView(const ClearViewInput& in) {
    DecodedClearView out{};
    out.depth = in.depth;
    if (!in.depth) {
        if (in.color[0] == 0) {
            out.why = "no color base address";
            return out;
        }
        out.base = static_cast<std::uint64_t>(in.color[0]) << 8;
        const std::uint32_t info = in.color[4];
        const std::uint32_t number_type = (info >> 8) & 7u;
        const std::uint32_t nfmt = number_type == 6u ? 9u : number_type;
        const FormatInfo fmt = FromGcnFormat((info >> 2) & 0x1fu, nfmt, (info >> 11) & 3u);
        if (!fmt.valid()) {
            out.why = "unsupported color target format";
            return out;
        }
        out.format = static_cast<std::uint32_t>(fmt.format);
        out.srgb = fmt.srgb;

        if (in.extent != 0) {
            out.width = in.extent >> 16;
            out.height = in.extent & 0xffffu;
        }
        if (out.width == 0 || out.height == 0) {
            const std::uint32_t pitch_px = ((in.color[1] & 0x7ffu) + 1u) * 8u;
            const std::uint32_t slice_px = ((in.color[2] & 0x3fffffu) + 1u) * 64u;
            const std::uint32_t padded_h = slice_px / pitch_px;
            out.width = pitch_px;
            out.height = padded_h;
        }
        if (out.width == 0 || out.height == 0 || out.width > 8192 || out.height > 8192) {
            out.why = "invalid color target extent";
            return out;
        }
        for (int i = 0; i < 4; ++i) out.rgba[i] = in.rgba[i];
        out.ok = true;
        out.why = "";
        return out;
    }

    if (in.z_read_base == 0) {
        out.why = "no depth base address";
        return out;
    }
    out.base = static_cast<std::uint64_t>(in.z_read_base) << 8;
    const std::uint32_t z_format = in.z_info & 3u;
    const bool has_stencil = (in.stencil_info & 1u) != 0;
    if (z_format == 0 && !has_stencil) {
        out.why = "no depth or stencil plane";
        return out;
    }
    const FormatInfo fmt = FromDepthFormat(z_format, has_stencil);
    if (!fmt.valid()) {
        out.why = "unsupported depth format";
        return out;
    }
    out.format = static_cast<std::uint32_t>(fmt.format);

    if (in.extent != 0) {
        out.width = in.extent >> 16;
        out.height = in.extent & 0xffffu;
    }
    if ((out.width == 0 || out.height == 0) && in.depth_size != 0) {
        out.width = ((in.depth_size & 0x7ffu) + 1u) * 8u;
        out.height = (((in.depth_size >> 11) & 0x7ffu) + 1u) * 8u;
    }
    if (out.width == 0 || out.height == 0 || out.width > 8192 || out.height > 8192) {
        out.why = "invalid depth target extent";
        return out;
    }
    const std::uint32_t flags = in.flags != 0 ? in.flags : 3u;
    out.clear_depth = ((flags & 1u) != 0) && (z_format != 0);
    out.clear_stencil = ((flags & 2u) != 0) && has_stencil;
    if (!out.clear_depth && !out.clear_stencil) {
        out.why = "clear flags select neither depth nor stencil";
        return out;
    }
    out.depth_value = std::clamp(in.depth_value, 0.0f, 1.0f);
    out.stencil_value = static_cast<std::uint8_t>(in.stencil & 0xffu);
    out.ok = true;
    out.why = "";
    return out;
}

DxgiFormat VertexBufferDxgiFormat(std::uint32_t dfmt) {
    // Matches `render.cpp:18716-18733`: raw unsigned IA format wide enough to
    // carry each component of `BUF_DATA_FORMAT` into `uint4 INn` without clamp.
    switch (dfmt & 0xfu) {
    case 1: return DxgiFormat::kR8Uint;
    case 2: return DxgiFormat::kR16Uint;
    case 3: return DxgiFormat::kR8G8Uint;
    case 4: return DxgiFormat::kR32Uint;
    case 5: return DxgiFormat::kR16G16Uint;
    case 6:
    case 7:
    case 8:
    case 9: return DxgiFormat::kR32Uint;
    case 10: return DxgiFormat::kR8G8B8A8Uint;
    case 11: return DxgiFormat::kR32G32Uint;
    case 12: return DxgiFormat::kR16G16B16A16Uint;
    case 13: return DxgiFormat::kR32G32B32Uint;
    case 14: return DxgiFormat::kR32G32B32A32Uint;
    default: return DxgiFormat::kUnknown;
    }
}

std::uint32_t VertexFormatBytes(std::uint32_t dfmt) {
    switch (dfmt & 0xfu) {
    case 1: return 1u;
    case 2:
    case 3: return 2u;
    case 4:
    case 5:
    case 6:
    case 7:
    case 8:
    case 9:
    case 10: return 4u;
    case 11:
    case 12: return 8u;
    case 13: return 12u;
    case 14: return 16u;
    default: return 0u;
    }
}

std::uint32_t VertexFormatDescriptor(std::uint32_t w3, std::uint32_t packed) {
    // Exact port of `gcn::vertex_format_descriptor` (`gcn/translate.h:145-180`),
    // consumed at runtime by baked DXIL shaders via `StageParams::vertex_formats`
    // at byte offset 288.
    const std::uint32_t dfmt = (w3 >> 15) & 0xfu;
    const std::uint32_t nfmt = (w3 >> 12) & 7u;
    std::uint32_t count = 0, bits = 0;
    switch (dfmt) {
    case 1: count = 1; bits = 8; break;
    case 2: count = 1; bits = 16; break;
    case 3: count = 2; bits = 8; break;
    case 4: count = 1; bits = 32; break;
    case 5: count = 2; bits = 16; break;
    case 10: count = 4; bits = 8; break;
    case 11: count = 2; bits = 32; break;
    case 12: count = 4; bits = 16; break;
    case 13: count = 3; bits = 32; break;
    case 14: count = 4; bits = 32; break;
    default: return 0;
    }
    std::uint32_t kind = 0;
    if (bits == 32 && (nfmt == 7 || nfmt == 0 || nfmt == 1)) kind = 1;
    else if (nfmt == 4 || (nfmt == 5 && bits == 32)) kind = 2;
    else if (nfmt == 0 && bits == 8) kind = 3;
    else if (nfmt == 5 && bits == 16) kind = 4;
    else return 0;

    std::uint32_t ones = 0;
    for (std::uint32_t k = 0; k < 4; ++k) {
        const std::uint32_t s3 = (w3 >> (3 * k)) & 7u;
        if (k < count) {
            if (s3 != 4u + k) return 0;
        } else if (s3 == 1u) {
            ones |= (1u << k);
        } else if (s3 != 0u) {
            return 0;
        }
    }
    const std::uint32_t packing =
        (packed == 8u && bits == 8u) ? 1u : ((packed == 16u && bits == 16u) ? 2u : 0u);
    return kind | (count << 4) | (ones << 8) | (packing << 12);
}

std::uint32_t FallbackDecodedVertexDescriptor(std::uint32_t w3) {
    const std::uint32_t nfmt = (w3 >> 12) & 7u;
    const std::uint32_t kind = (nfmt == 4u || nfmt == 5u) ? 2u : 1u;
    return kind | (4u << 4);
}

bool DecodeGcnVertexElement(const std::uint8_t* src, std::uint32_t w3,
                            std::uint32_t out_words[4]) {
    if (src == nullptr || out_words == nullptr) return false;
    const std::uint32_t dfmt = (w3 >> 15) & 0xfu;
    const std::uint32_t nfmt = (w3 >> 12) & 7u;
    int count = 0;
    int bits[4] = {};
    if (!VertexFormatLayout(dfmt, &count, bits)) return false;

    const std::uint32_t elem_bytes = VertexFormatBytes(dfmt);
    std::uint32_t raw_dwords[4] = {};
    if (elem_bytes > 0 && elem_bytes <= 16) {
        std::memcpy(raw_dwords, src, elem_bytes);
    }

    const std::uint32_t one = (nfmt == 4u || nfmt == 5u) ? 1u : FloatToBits(1.0f);
    std::uint32_t comps[4] = {0u, 0u, 0u, one};
    int bit = 0;
    for (int k = 0; k < count; ++k) {
        const std::uint32_t word = raw_dwords[bit / 32];
        const int shift = bit % 32;
        const std::uint32_t c = bits[k] >= 32 ? word : ((word >> shift) & ((1u << bits[k]) - 1u));
        comps[k] = ConvertVertexComponent(c, bits[k], nfmt);
        bit += bits[k];
    }
    for (int k = 0; k < 4; ++k) {
        const std::uint32_t s3 = (w3 >> (3 * k)) & 7u;
        out_words[k] = s3 >= 4u ? comps[s3 - 4u] : (s3 == 1u ? one : 0u);
    }
    return true;
}

}  // namespace bbx::d3d12
