// SPDX-License-Identifier: GPL-3.0-or-later
// tests/guest_draw_test.cpp -- what a draw is, from the guest's own registers.
//
// Slice 5B-2b, the graphics half's first step. `host_gpu_draw` counted every draw
// and dropped it; before it can build a pipeline it has to answer "which pipeline
// is this, and can this port build it at all", and the answer is in registers the
// guest wrote. Every offset here is one host/render.cpp's
// draw_inputs_from_registers reads, so the test is also the record of that
// agreement: the SH file is 0x2C00-based, the context file 0xA000-based, the
// user-config file 0xC000-based.
//
// The refusals are cases for the same reason the descriptor refusals are: a draw
// built for the wrong target is a frame that is wrong in no log, and a draw
// silently skipped is a frame that is wrong in no log either.

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "harness.h"
#include "host/d3d12/bbx_format.h"
#include "host/d3d12/bbx_guest_draw.h"

using namespace bbx::d3d12;

namespace {

constexpr std::uint32_t kSh = 0x400;      // the SH file's entries
constexpr std::uint32_t kCtx = 0x1000;    // the context file's
constexpr std::uint32_t kUconfig = 0x400; // the user-config file's

// One draw's register files, with the draw a title makes most of the time: a
// vertex program at 0x1000, a pixel program at 0x2000, one R8G8B8A8_UNORM target
// of 1920x1080 at 0x40000000 and a 32-bit float depth target written.
struct Registers {
    std::vector<std::uint32_t> sh = std::vector<std::uint32_t>(kSh, 0);
    std::vector<std::uint32_t> ctx = std::vector<std::uint32_t>(kCtx, 0);
    std::vector<std::uint32_t> uconfig = std::vector<std::uint32_t>(kUconfig, 0);

    void Program(std::uint32_t at, std::uint64_t va, std::uint32_t rsrc1, std::uint32_t rsrc2) {
        sh[at + 0] = static_cast<std::uint32_t>(va >> 8);             // PGM_LO carries bits 39:8
        sh[at + 1] = static_cast<std::uint32_t>((va >> 40) & 0xffu);  // PGM_HI's low byte carries bits 47:40
        sh[at + 2] = rsrc1;
        sh[at + 3] = rsrc2;
    }
    void User(std::uint32_t at, std::uint32_t first) {
        for (std::uint32_t i = 0; i < 16; ++i) sh[at + i] = first + i;
    }
    // CB_COLORn_BASE, PITCH, SLICE, VIEW, INFO.
    void Color(std::uint32_t t, std::uint64_t base, std::uint32_t pitch_px, std::uint32_t height_px,
               std::uint32_t format, std::uint32_t number_type, std::uint32_t comp_swap) {
        std::uint32_t* c = ctx.data() + 0x318 + t * 0x0f;
        c[0] = static_cast<std::uint32_t>(base >> 8);
        c[1] = pitch_px / 8 - 1;
        // CB_COLORn_SLICE counts 64-pixel tile units of the padded slice, and the
        // padded height is that slice over the row's pixel pitch (render.cpp:17946).
        c[2] = pitch_px * height_px / 64 - 1;
        c[3] = 0;
        c[4] = ((format & 0x1fu) << 2) | ((number_type & 7u) << 8) | ((comp_swap & 3u) << 11);
    }
    void Scissor(std::uint32_t right, std::uint32_t bottom) {
        ctx[0x0c] = 0;
        ctx[0x0d] = right | (bottom << 16);
    }
};

Registers OneDraw() {
    Registers r;
    r.Program(0x48, 0x1000, 0x0000c1c0u, 0x0000000au);  // VS
    r.Program(0x08, 0x2000, 0x0000c3c0u, 0x0000000bu);  // PS
    r.User(0x4c, 0x1100);
    r.User(0x0c, 0x2200);
    r.Color(0, 0x4000'0000ull, 1920, 1080, /*format=*/10, /*unorm=*/0, /*swap=*/0);
    r.ctx[0x8e] = 0x1;  // CB_TARGET_MASK: target 0, one channel
    r.ctx[0x8f] = 0xf;  // CB_SHADER_MASK: all four components exported
    r.ctx[0x1c5] = 0;
    r.ctx[0x10] = 3;            // DB_Z_INFO: Z_32
    r.ctx[0x11] = 0;            // DB_STENCIL_INFO: no stencil plane
    r.ctx[0x12] = 0x0060'0000u; // DB_Z_READ_BASE: 0x60000000
    r.ctx[0x200] = 6;           // DB_DEPTH_CONTROL: Z_ENABLE (bit 1) | Z_WRITE_ENABLE (bit 2)
    r.Scissor(1920, 1080);
    r.uconfig[0x242] = 4;  // VGT_PRIMITIVE_TYPE: triangles
    return r;
}

}  // namespace

TEST(GuestDraw_DecodesBothProgramsFromTheRegisterFile) {
    const Registers r = OneDraw();
    const DrawIdentity id = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data());
    CHECK(id.verdict == DrawVerdict::kOk);
    CHECK_EQ(id.vs.code_va, 0x1000ull);
    CHECK_EQ(id.ps.code_va, 0x2000ull);
    CHECK_EQ(id.vs.rsrc1, 0x0000c1c0u);
    CHECK_EQ(id.ps.rsrc2, 0x0000000bu);
    // The user data is the draw's, not the previous draw's: sixteen dwords each.
    CHECK_EQ(id.vs.user[0], 0x1100u);
    CHECK_EQ(id.vs.user[15], 0x110fu);
    CHECK_EQ(id.ps.user[0], 0x2200u);
    CHECK_EQ(id.prim, 4u);
}

TEST(GuestDraw_TheProgramAddressIsTheComputeStageFormOfLoAndHi) {
    // A guest VA above 4 GiB keeps bits 39:8 in PGM_LO and its top eight bits
    // (47:40) in PGM_HI's low byte, matching GCN hardware and gnm_exec.cpp.
    Registers r = OneDraw();
    r.Program(0x48, 0x01'2345'6800ull, 0, 0);
    const DrawIdentity id = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data());
    CHECK(id.verdict == DrawVerdict::kOk);
    CHECK_EQ(id.vs.code_va, 0x01'2345'6800ull);
}

TEST(GuestDraw_DecodesTheTargetsExtentFormatAndAddress) {
    const Registers r = OneDraw();
    const DrawIdentity id = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data());
    CHECK_EQ(id.target_count, 1u);
    const DrawTarget& t = id.targets[0];
    CHECK_EQ(t.index, 0u);
    CHECK_EQ(t.base, 0x4000'0000ull);
    CHECK_EQ(t.width, 1920u);   // 7680 bytes of row over four bytes a pixel
    CHECK_EQ(t.height, 1080u);
    CHECK_EQ(t.format, static_cast<std::uint32_t>(DxgiFormat::kR8G8B8A8Unorm));
    CHECK(!t.srgb);
    CHECK_EQ(t.set_mask, 0x1u);
}

TEST(GuestDraw_SrgbAndTheScissorComeThroughToo) {
    Registers r = OneDraw();
    r.Color(0, 0x4000'0000ull, 1920, 1080, 10, /*number_type=*/6, 0);  // 6 = srgb in a CB target
    r.Scissor(1280, 720);
    const DrawIdentity id = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data());
    CHECK(id.verdict == DrawVerdict::kOk);
    CHECK(id.targets[0].srgb);
    CHECK_EQ(id.scissor[0], 0);
    CHECK_EQ(id.scissor[1], 0);
    CHECK_EQ(id.scissor[2], 1280);
    CHECK_EQ(id.scissor[3], 720);
}

TEST(GuestDraw_TheDepthTargetIsDecidedByItsTwoBitsAndTheStencilPlane) {
    Registers r = OneDraw();
    DrawIdentity id = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data());
    CHECK_EQ(id.depth_format, static_cast<std::uint32_t>(DxgiFormat::kD32Float));
    CHECK(id.depth_write);
    CHECK(id.has_active_depth_target());
    r.ctx[0x10] = 1;  // Z_16
    id = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data());
    CHECK_EQ(id.depth_format, static_cast<std::uint32_t>(DxgiFormat::kD16Unorm));
    r.ctx[0x11] = 1;  // and a stencil plane
    id = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data());
    CHECK_EQ(id.depth_format, static_cast<std::uint32_t>(DxgiFormat::kD24UnormS8Uint));
    r.ctx[0x10] = 0;  // no Z format, stencil plane only
    id = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data());
    CHECK_EQ(id.depth_format, static_cast<std::uint32_t>(DxgiFormat::kD32FloatS8X24Uint));
}

TEST(GuestDraw_ADrawWithoutItsDepthTargetSaysSoWithoutRefusing) {
    Registers r = OneDraw();
    r.ctx[0x10] = 0;  // no Z format
    r.ctx[0x11] = 0;  // and no stencil plane
    r.ctx[0x200] = 0;
    const DrawIdentity id = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data());
    CHECK(id.verdict == DrawVerdict::kOk);  // a colour-only draw is a draw
    CHECK_EQ(id.depth_format, 0u);
    CHECK(!id.depth_write);
    CHECK(!id.has_active_depth_target());
}

TEST(GuestDraw_ADrawWithoutAVertexProgramIsRefusedByName) {
    Registers r = OneDraw();
    r.Program(0x48, 0, 0, 0);
    const DrawIdentity id = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data());
    CHECK(id.verdict == DrawVerdict::kNoVertexProgram);
    CHECK(DrawIdentityLine(id).find("no vertex program") != std::string::npos);
    CHECK(DrawIdentityLine(id).find("SPI_SHADER_PGM_LO/HI_VS") != std::string::npos);
}

TEST(GuestDraw_ADrawWithoutAPixelProgramIsRefusedByName) {
    Registers r = OneDraw();
    r.Program(0x08, 0, 0, 0);
    const DrawIdentity id = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data());
    CHECK(id.verdict == DrawVerdict::kNoPixelProgram);
    CHECK(DrawIdentityLine(id).find("no pixel program") != std::string::npos);
}

TEST(GuestDraw_ADrawThatEnablesNoTargetIsRefused) {
    Registers r = OneDraw();
    r.ctx[0x200] = 0;  // no depth/stencil active either
    r.ctx[0x8e] = 0;
    CHECK(DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data()).verdict == DrawVerdict::kNoTarget);
    // A mask that names target 0 with a base of zero is the same thing: there is
    // nothing to render into, and the console must not invent a target.
    r = OneDraw();
    r.ctx[0x200] = 0;
    r.ctx[0x318] = 0;
    CHECK(DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data()).verdict == DrawVerdict::kNoTarget);
    // So is a shader mask of zero when no depth target is active.
    r = OneDraw();
    r.ctx[0x200] = 0;
    r.ctx[0x8f] = 0;
    CHECK(DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data()).verdict == DrawVerdict::kNoTarget);
}

TEST(GuestDraw_ATargetFormatThisPortDoesNotMapIsRefusedWithItsFields) {
    Registers r = OneDraw();
    r.Color(0, 0x4000'0000ull, 1920, 1080, /*format=*/31, 0, 0);
    const DrawIdentity id = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data());
    CHECK(id.verdict == DrawVerdict::kUnknownTargetFormat);
    const std::string line = DrawIdentityLine(id);
    CHECK(line.find("target 0") != std::string::npos);
    CHECK(line.find("format 31") != std::string::npos);
}

TEST(GuestDraw_APitchTooNarrowForTheFormatIsRefusedNotRoundedUp) {
    // CB_COLORn_SLICE counts 64-pixel tile units of the slice, and the padded height is
    // that slice over the row's pixel pitch. A slice of one unit with a 16K-pixel row is
    // zero rows: a target with no pixels in it, refused rather than rounded up.
    Registers r = OneDraw();
    r.Color(0, 0x4000'0000ull, 1920, 1080, /*format=*/10, 0, 0);
    r.ctx[0x318 + 1] = 2047;  // CB_COLOR0_PITCH: (2047 + 1) * 8 = 16384 pixels
    r.ctx[0x318 + 2] = 0;     // CB_COLOR0_SLICE: (0 + 1) * 64 = 64 pixels
    const DrawIdentity id = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data());
    CHECK(id.verdict == DrawVerdict::kNoTargetExtent);
    CHECK(DrawIdentityLine(id).find("slice of 64 pixels") != std::string::npos);
}

TEST(GuestDraw_TheSecondTargetIsADifferentEntryNotADifferentDraw) {
    Registers r = OneDraw();
    r.Color(1, 0x5000'0000ull, 960, 1080, 10, 0, 0);
    r.ctx[0x8e] = 0x11;  // targets 0 and 1
    const DrawIdentity id = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data());
    CHECK(id.verdict == DrawVerdict::kOk);
    CHECK_EQ(id.target_count, 2u);
    CHECK_EQ(id.targets[1].index, 1u);
    CHECK_EQ(id.targets[1].base, 0x5000'0000ull);
    CHECK_EQ(id.targets[1].width, 960u);
    CHECK(DrawIdentityLine(id).find("[1] 0x50000000 960x1080") != std::string::npos);
}

TEST(GuestDraw_TheLineNamesTheProgramsTheTargetsAndTheScissor) {
    const Registers r = OneDraw();
    const std::string line = DrawIdentityLine(DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data()));
    CHECK(line.rfind("vs 0x1000 ps 0x2000, 1 target(s):", 0) == 0);
    CHECK(line.find("[0] 0x40000000 1920x1080 format") != std::string::npos);
    CHECK(line.find("scissor 0,0..1920,1080") != std::string::npos);
}

TEST(GuestDraw_TheFingerprintIsTheSameDrawTwiceAndNotADifferentOne) {
    const Registers r = OneDraw();
    const DrawIdentity a = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data());
    Registers same = OneDraw();
    CHECK_EQ(DrawFingerprint(a), DrawFingerprint(DecodeDraw(same.sh.data(), same.ctx.data(), same.uconfig.data())));
    // The same programs into another target is another pipeline configuration, and
    // the log has to say so once rather than once per target.
    Registers moved = OneDraw();
    moved.Color(0, 0x5000'0000ull, 1920, 1080, 10, 0, 0);
    CHECK(DrawFingerprint(a) != DrawFingerprint(DecodeDraw(moved.sh.data(), moved.ctx.data(), moved.uconfig.data())));
    // So is another pixel program, and so is another scissor.
    Registers other_ps = OneDraw();
    other_ps.Program(0x08, 0x3000, 0x0000c3c0u, 0x0000000bu);
    CHECK(DrawFingerprint(a) !=
          DrawFingerprint(DecodeDraw(other_ps.sh.data(), other_ps.ctx.data(), other_ps.uconfig.data())));
    Registers smaller = OneDraw();
    smaller.Scissor(1280, 720);
    CHECK(DrawFingerprint(a) !=
          DrawFingerprint(DecodeDraw(smaller.sh.data(), smaller.ctx.data(), smaller.uconfig.data())));
}

TEST(GuestDraw_ARefusedDrawStillHasAFingerprint) {
    // A refused draw is logged once too, so the two refusals of one broken draw do
    // not each take a line.
    Registers r = OneDraw();
    r.Program(0x48, 0, 0, 0);
    const DrawIdentity refused = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data());
    Registers same = OneDraw();
    same.Program(0x48, 0, 0, 0);
    CHECK_EQ(DrawFingerprint(refused), DrawFingerprint(DecodeDraw(same.sh.data(), same.ctx.data(), same.uconfig.data())));
    const Registers good = OneDraw();
    CHECK(DrawFingerprint(refused) !=
          DrawFingerprint(DecodeDraw(good.sh.data(), good.ctx.data(), good.uconfig.data())));
}

TEST(GuestDraw_ADrawWithAnotherStageIsRefusedByNameNotDrawnAsAVsPsDraw) {
    // VGT_SHADER_STAGES_EN's low three bits are the ES/GS/HS/LS enables
    // (host/render.cpp reads them for the same question). A tessellated or
    // geometry-shader draw is not a VS/PS draw, and drawing it as one would build
    // the frame from the wrong programs.
    const Registers r = OneDraw();
    const DrawIdentity plain = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data(), 0);
    CHECK(plain.verdict == DrawVerdict::kOk);
    const DrawIdentity tess = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data(), 0x1);
    CHECK(tess.verdict == DrawVerdict::kExtraStage);
    CHECK(DrawIdentityLine(tess).find("a stage this port does not draw") != std::string::npos);
    CHECK(DrawIdentityLine(tess).find("VGT_SHADER_STAGES_EN 0x1") != std::string::npos);
    // And a geometry shader in the ES/GS bit pair, which is the other shape the
    // game's draws take.
    CHECK(DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data(), 0x2).verdict == DrawVerdict::kExtraStage);
    // The fingerprint of a refused draw is stable, so it is logged once.
    CHECK_EQ(DrawFingerprint(tess),
             DrawFingerprint(DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data(), 0x1)));
}

TEST(GuestDraw_DecodesBlendStateAndClampsConstantAlphaForGuardG4) {
    Registers r = OneDraw();
    r.ctx[0x8e] = 0x0f;  // target 0 RGBA
    r.ctx[0x8f] = 0x07;  // shader RGB only
    // Target 0: enable (bit 30), separate alpha (bit 29),
    // color: src=SRC_ALPHA (4), op=ADD (0), dst=INV_SRC_ALPHA (5),
    // alpha: src=CONSTANT_ALPHA (19 -> Guard G4 kOne), op=SUBTRACT (1), dst=ONE_MINUS_CONSTANT_ALPHA (20 -> Guard G4 kZero).
    r.ctx[0x1e0] = (1u << 30) | (1u << 29) | 4u | (0u << 5) | (5u << 8) | (19u << 16) | (1u << 21) | (20u << 24);
    const DrawIdentity id = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data());
    CHECK(id.verdict == DrawVerdict::kOk);
    CHECK(id.blend[0].enable);
    CHECK(id.blend[0].src_color == DrawBlendFactor::kSrcAlpha);
    CHECK(id.blend[0].dst_color == DrawBlendFactor::kInvSrcAlpha);
    CHECK(id.blend[0].color_op == DrawBlendOp::kAdd);
    CHECK(id.blend[0].src_alpha == DrawBlendFactor::kOne);
    CHECK(id.blend[0].dst_alpha == DrawBlendFactor::kZero);
    CHECK(id.blend[0].alpha_op == DrawBlendOp::kSubtract);
    CHECK_EQ(id.blend[0].write_mask, 0x07u);
    CHECK(id.blend[0].clamped_constant_factor);
    CHECK(id.clamped_constant_blend);
}

TEST(GuestDraw_DecodesDepthStencilRasterizerViewportAndTopology) {
    Registers r = OneDraw();
    // Depth test (bit 1) + depth write (bit 2) + ZFUNC=GEQUAL (6<<4) + stencil (bit 0) + backface (bit 7)
    // + front func EQUAL (2<<8) + back func NOTEQUAL (5<<20).
    r.ctx[0x200] = 1u | 2u | 4u | (6u << 4) | (1u << 7) | (2u << 8) | (5u << 20);
    // Front: fail=ZERO(1), pass=REPLACE(3), zfail=INCR_SAT(5); Back: fail=KEEP(0), pass=INVERT(7), zfail=DECR(9).
    r.ctx[0x10b] = 1u | (3u << 4) | (5u << 8) | (0u << 12) | (7u << 16) | (9u << 20);
    r.ctx[0x10c] = 0xabu | (0xcdu << 8) | (0xefu << 16);
    r.ctx[0x12] = 0x0060'0000u;                    // depth_base = 0x60000000
    r.ctx[0x16] = (159u) | (89u << 11);            // (159+1)*8 = 1280, (89+1)*8 = 720
    r.ctx[0x205] = 2u | 4u | 0x10u | (1u << 5);    // cull_back, front_cw, wireframe
    r.ctx[0x204] = (1u << 26);                     // ZCLIP_NEAR_DISABLE -> depth_clip = false
    r.ctx[0x102] = static_cast<std::uint32_t>(-4); // base_vertex = -4
    const auto fbits = [](float v) {
        std::uint32_t b = 0;
        std::memcpy(&b, &v, sizeof(b));
        return b;
    };
    r.ctx[0x10f + 0] = fbits(960.0f);   // xscale
    r.ctx[0x10f + 1] = fbits(960.0f);   // xoffset
    r.ctx[0x10f + 2] = fbits(-540.0f);  // yscale (Y-flipped)
    r.ctx[0x10f + 3] = fbits(540.0f);   // yoffset
    r.ctx[0x10f + 4] = fbits(1.0f);     // zscale
    r.ctx[0x10f + 5] = fbits(0.0f);     // zoffset

    const DrawIdentity id = DecodeDraw(r.sh.data(), r.ctx.data(), r.uconfig.data());
    CHECK(id.verdict == DrawVerdict::kOk);
    CHECK(id.depth_stencil.depth_test);
    CHECK(id.depth_stencil.depth_write_enable);
    CHECK(id.depth_stencil.depth_func == DrawCompareOp::kGreaterEqual);
    CHECK(id.depth_stencil.stencil_enable);
    CHECK(id.depth_stencil.backface_enable);
    CHECK_EQ(id.depth_stencil.stencil_ref, 0xabu);
    CHECK_EQ(id.depth_stencil.stencil_read_mask, 0xcdu);
    CHECK_EQ(id.depth_stencil.stencil_write_mask, 0xefu);
    CHECK(id.depth_stencil.front.fail_op == DrawStencilOp::kZero);
    CHECK(id.depth_stencil.front.pass_op == DrawStencilOp::kReplace);
    CHECK(id.depth_stencil.front.depth_fail_op == DrawStencilOp::kIncrSat);
    CHECK(id.depth_stencil.front.func == DrawCompareOp::kEqual);
    CHECK(id.depth_stencil.back.pass_op == DrawStencilOp::kInvert);
    CHECK(id.depth_stencil.back.depth_fail_op == DrawStencilOp::kDecr);
    CHECK(id.depth_stencil.back.func == DrawCompareOp::kNotEqual);
    CHECK_EQ(id.depth_stencil.depth_base, 0x6000'0000ull);
    CHECK_EQ(id.depth_stencil.depth_width, 1280u);
    CHECK_EQ(id.depth_stencil.depth_height, 720u);
    CHECK(!id.raster.cull_front);
    CHECK(id.raster.cull_back);
    CHECK(id.raster.front_cw);
    CHECK(id.raster.wireframe);
    CHECK(!id.raster.depth_clip);
    CHECK_EQ(id.base_vertex, -4);
    CHECK(id.viewport.valid);
    CHECK_EQ(id.viewport.x, 0.0f);
    CHECK_EQ(id.viewport.y, 0.0f);
    CHECK_EQ(id.viewport.width, 1920.0f);
    CHECK_EQ(id.viewport.height, 1080.0f);

    CHECK(DecodeTopology(4).supported);
    CHECK(DecodeTopology(4).topology == DrawTopology::kTriangleList);
    CHECK(DecodeTopology(6).topology == DrawTopology::kTriangleStrip);
    CHECK(DecodeTopology(17).rect_list);
    CHECK(!DecodeTopology(0).supported);
}

TEST(GuestDraw_GraphicsPsoKeyTracksFixedStateAndIgnoresDynamicState) {
    Registers a = OneDraw();
    Registers same_pso = OneDraw();
    // Moving the target VA or scissor changes dynamic state, not the PSO.
    same_pso.Color(0, 0x5500'0000ull, 1920, 1080, 10, 0, 0);
    same_pso.Scissor(640, 360);
    const DrawIdentity id_a = DecodeDraw(a.sh.data(), a.ctx.data(), a.uconfig.data());
    const DrawIdentity id_same = DecodeDraw(same_pso.sh.data(), same_pso.ctx.data(), same_pso.uconfig.data());
    CHECK(GraphicsPsoKey(11, 22, id_a) == GraphicsPsoKey(11, 22, id_same));

    // Changing cull mode, blend enable, shader keys, or per-slot DXGI vertex format
    // must produce a distinct PSO key.
    Registers diff_cull = OneDraw();
    diff_cull.ctx[0x205] = 2u;
    const DrawIdentity id_cull = DecodeDraw(diff_cull.sh.data(), diff_cull.ctx.data(), diff_cull.uconfig.data());
    CHECK(!(GraphicsPsoKey(11, 22, id_a) == GraphicsPsoKey(11, 22, id_cull)));
    CHECK(!(GraphicsPsoKey(11, 22, id_a) == GraphicsPsoKey(11, 23, id_a)));

    std::uint32_t fmt_a[16]{};
    std::uint32_t fmt_b[16]{};
    fmt_a[0] = 2u;  // R32G32B32A32_FLOAT / _UINT
    fmt_b[0] = 30u; // R8G8B8A8_UINT
    CHECK(!(GraphicsPsoKey(11, 22, id_a, fmt_a) == GraphicsPsoKey(11, 22, id_a, fmt_b)));
}

TEST(GuestDraw_DecodeClearViewColorAndDepthStencil) {
    // 1. Color RTV clear decoded from pixel pitch/slice and sRGB number type.
    Registers r = OneDraw();
    r.Color(0, 0x4000'0000ull, 1920, 1080, /*format=*/10, /*number_type=*/6, /*swap=*/0);
    ClearViewInput color_in{};
    color_in.depth = false;
    for (int i = 0; i < 5; ++i) color_in.color[i] = r.ctx[0x318 + i];
    color_in.rgba[0] = 0.25f;
    color_in.rgba[1] = 0.50f;
    color_in.rgba[2] = 0.75f;
    color_in.rgba[3] = 1.00f;
    const DecodedClearView color_view = DecodeClearView(color_in);
    CHECK(color_view.ok);
    CHECK(!color_view.depth);
    CHECK_EQ(color_view.base, 0x4000'0000ull);
    CHECK_EQ(color_view.width, 1920u);
    CHECK_EQ(color_view.height, 1080u);
    CHECK(color_view.srgb);
    CHECK_EQ(color_view.rgba[0], 0.25f);
    CHECK_EQ(color_view.rgba[3], 1.00f);

    // 2. Depth + stencil DSV clear with explicit extent and stencil-only flag.
    ClearViewInput depth_in{};
    depth_in.depth = true;
    depth_in.extent = (1920u << 16) | 1080u;
    depth_in.z_info = 3u;       // Z_32
    depth_in.stencil_info = 1u; // stencil plane present -> D32_FLOAT_S8X24_UINT
    depth_in.z_read_base = static_cast<std::uint32_t>(0x6000'0000ull >> 8);
    depth_in.flags = 2u;        // stencil only
    depth_in.depth_value = 0.0f;
    depth_in.stencil = 0x7Fu;
    const DecodedClearView depth_view = DecodeClearView(depth_in);
    CHECK(depth_view.ok);
    CHECK(depth_view.depth);
    CHECK_EQ(depth_view.base, 0x6000'0000ull);
    CHECK_EQ(depth_view.format, static_cast<std::uint32_t>(DxgiFormat::kD32FloatS8X24Uint));
    CHECK_EQ(depth_view.width, 1920u);
    CHECK_EQ(depth_view.height, 1080u);
    CHECK(!depth_view.clear_depth);
    CHECK(depth_view.clear_stencil);
    CHECK_EQ(depth_view.stencil_value, 0x7Fu);

    // 3. Zero base address is rejected cleanly.
    ClearViewInput bad_in = color_in;
    bad_in.color[0] = 0;
    CHECK(!DecodeClearView(bad_in).ok);
}

TEST(GuestDraw_GxDrawInputsFullAndPartialMerge) {
    // Direct GX host-draw token (`d.gx_render && !d.gx_partial`) decoded via DecodeDrawInputs.
    GxDrawInputs gx{};
    gx.vs_pgm[0] = static_cast<std::uint32_t>(0x1800'4000ull >> 8);
    gx.ps_pgm[0] = static_cast<std::uint32_t>(0x1800'8000ull >> 8);
    gx.vs_user[0] = 0xdeadbeefu;
    gx.ps_user[0] = 0xcafebabeu;
    gx.color[0][0] = static_cast<std::uint32_t>(0x4400'0000ull >> 8);
    gx.color[0][1] = 1920u / 8u - 1u;
    gx.color[0][2] = 1920u * 1088u / 64u - 1u;  // macro-tile padded 1088 rows
    gx.color[0][4] = (10u << 2);                 // R8G8B8A8_UNORM
    gx.color_extent[0] = (1920u << 16) | 1080u;  // true extent clamps 1088 -> 1080
    gx.target_mask = 0x0fu;
    gx.cb_shader_mask = 0x0fu;
    gx.prim = 17u;  // VGT_PRIMITIVE_TYPE = RECTLIST
    gx.screen_scissor[1] = 1920u | (1080u << 16);

    const DrawIdentity full_id = DecodeDrawInputs(gx);
    CHECK(full_id.verdict == DrawVerdict::kOk);
    CHECK_EQ(full_id.vs.code_va, 0x1800'4000ull);
    CHECK_EQ(full_id.ps.code_va, 0x1800'8000ull);
    CHECK_EQ(full_id.vs.user[0], 0xdeadbeefu);
    CHECK_EQ(full_id.targets[0].width, 1920u);
    CHECK_EQ(full_id.targets[0].height, 1080u);
    CHECK_EQ(full_id.prim, 17u);

    // Partial GX override (YEBIS post-FX): keeps PM4 target/raster/topology state, overrides VS/PS + user SGPRs.
    Registers pm4 = OneDraw();
    GxDrawInputs partial{};
    partial.vs_pgm[0] = static_cast<std::uint32_t>(0x2200'0000ull >> 8);
    partial.ps_pgm[0] = static_cast<std::uint32_t>(0x2300'0000ull >> 8);
    partial.vs_user[2] = 0x7777'8888u;
    partial.cb_shader_mask = 0x0fu;
    const GxDrawInputs pm4_reg = InputsFromRegisters(pm4.sh.data(), pm4.ctx.data(), pm4.uconfig.data());
    const GxDrawInputs pm4_merged = MergeGxDrawInputs(pm4_reg, partial);
    const DrawIdentity part_id = DecodeDrawInputs(pm4_merged);
    CHECK(part_id.verdict == DrawVerdict::kOk);
    CHECK_EQ(part_id.vs.code_va, 0x2200'0000ull);
    CHECK_EQ(part_id.ps.code_va, 0x2300'0000ull);
    CHECK_EQ(part_id.vs.user[2], 0x7777'8888u);
    CHECK_EQ(part_id.targets[0].base, 0x4000'0000ull);
    CHECK_EQ(part_id.prim, 4u);
}

TEST(GuestDraw_DbRenderControlFastClearsAndDepthOnlyDraws) {
    // 1. DB_RENDER_CONTROL depth+stencil fast clear draw (no PS, no color target).
    Registers clr{};
    clr.Program(0x48, 0x1000, 0x0000c1c0u, 0x0000000au);
    clr.ctx[0x00] = 3u;            // DB_RENDER_CONTROL: DEPTH_CLEAR_ENABLE | STENCIL_CLEAR_ENABLE
    clr.ctx[0x0a] = 0x55u;         // DB_STENCIL_CLEAR
    const float clear_z = 1.0f;
    std::memcpy(&clr.ctx[0x0b], &clear_z, sizeof(float));
    clr.ctx[0x10] = 3u;            // Z_32
    clr.ctx[0x11] = 1u;            // stencil plane
    clr.ctx[0x12] = 0x0060'0000u;  // 0x60000000
    clr.ctx[0x16] = (239u) | (134u << 11);  // 1920x1080
    clr.uconfig[0x242] = 17u;      // RECTLIST
    const DrawIdentity clr_id = DecodeDraw(clr.sh.data(), clr.ctx.data(), clr.uconfig.data());
    CHECK(clr_id.verdict == DrawVerdict::kOk);
    CHECK(clr_id.clear_only_draw);
    CHECK(clr_id.render_control_clear_depth);
    CHECK(clr_id.render_control_clear_stencil);
    CHECK_EQ(clr_id.depth_clear_value, 1.0f);
    CHECK_EQ(clr_id.stencil_clear_value, 0x55u);
    CHECK(clr_id.has_active_depth_target());

    // 2. Depth-only shadow/prepass draw (VS only, PS=0, CB_TARGET_MASK=0, depth write active).
    Registers shadow = OneDraw();
    shadow.Program(0x08, 0, 0, 0);
    shadow.ctx[0x8e] = 0;
    shadow.ctx[0x8f] = 0;
    shadow.ctx[0x16] = (127u) | (127u << 11);  // 1024x1024 shadow map
    const DrawIdentity sh_id = DecodeDraw(shadow.sh.data(), shadow.ctx.data(), shadow.uconfig.data());
    CHECK(sh_id.verdict == DrawVerdict::kOk);
    CHECK_EQ(sh_id.target_count, 0u);
    CHECK(sh_id.has_active_depth_target());
    CHECK_EQ(sh_id.ps.code_va, 0ull);

    // 3. Stale DB_Z_INFO / DB_Z_READ_BASE left over from an earlier pass must NOT bind a DSV
    // on a color-only UI/fullscreen draw when depth_test/depth_write/stencil are all off.
    Registers stale_z = OneDraw();
    stale_z.ctx[0x200] = 0;  // DB_DEPTH_CONTROL = 0
    const DrawIdentity ui_id = DecodeDraw(stale_z.sh.data(), stale_z.ctx.data(), stale_z.uconfig.data());
    CHECK(ui_id.verdict == DrawVerdict::kOk);
    CHECK(!ui_id.has_active_depth_target());
}

TEST(GuestDraw_VertexFormatDescriptorsAndCpuUnpack) {
    // 1. Hardware _UINT slot formats + element byte sizes.
    CHECK(VertexBufferDxgiFormat(/*dfmt=*/10) == DxgiFormat::kR8G8B8A8Uint);
    CHECK_EQ(VertexFormatBytes(/*dfmt=*/10), 4u);
    CHECK(VertexBufferDxgiFormat(/*dfmt=*/14) == DxgiFormat::kR32G32B32A32Uint);
    CHECK_EQ(VertexFormatBytes(/*dfmt=*/14), 16u);
    CHECK(VertexBufferDxgiFormat(/*dfmt=*/0) == DxgiFormat::kUnknown);

    // 2. Fast-path VertexFormatDescriptor returns 0 for non-standard swizzle or packed 2_10_10_10,
    // triggering CPU DecodeGcnVertexElement.
    const std::uint8_t rgba_in[4] = {255u, 128u, 0u, 64u};
    // w3: swizzle x=B(6), y=G(5), z=R(4), w=ONE(1), nfmt=UNORM(0), dfmt=8_8_8_8(10).
    const std::uint32_t w3_bgr1 =
        (6u << 0) | (5u << 3) | (4u << 6) | (1u << 9) | (0u << 12) | (10u << 15);
    CHECK_EQ(VertexFormatDescriptor(w3_bgr1), 0u);

    std::uint32_t raw_u32[4]{};
    CHECK(DecodeGcnVertexElement(rgba_in, w3_bgr1, raw_u32));
    float unpacked[4]{};
    std::memcpy(unpacked, raw_u32, sizeof(unpacked));
    CHECK_EQ(unpacked[0], 0.0f);
    CHECK_EQ(unpacked[2], 1.0f);
    CHECK_EQ(unpacked[3], 1.0f);

    // 3. FallbackDecodedVertexDescriptor marks 4 float32 components (`kind=1 | (4 << 4)`).
    CHECK_EQ(FallbackDecodedVertexDescriptor(w3_bgr1), 1u | (4u << 4));
}


