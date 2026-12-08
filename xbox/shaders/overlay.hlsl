// SPDX-License-Identifier: GPL-3.0-or-later
// The overlay pass: the launcher's, the boot report's and the frame telemetry's
// text, drawn into the same backbuffer the game will draw into.
//
// Text is a texture atlas of 1-bit glyphs uploaded once (see
// xbox/platform/font8.h) and instanced quads written into a dynamic vertex
// buffer. The pass deliberately knows nothing about fonts: it takes a position in
// pixels, a uv into the atlas and a colour per vertex, which is also what the
// solid-colour panels (status bars, memory gauge) use.
//
// Compiled at build time: dxc -T vs_6_4 -E OverlayVs / ps_6_4 -E OverlayPs.
// No [[vk::*]], no ResourceDescriptorHeap[], no 16-bit types.

cbuffer OverlayParams : register(b0) {
    float2 viewport;   // pixels; the CoreWindow's bounds, not the TV's mode
    float2 _padding;
};

struct OverlayVertex {
    float2 position : POSITION;   // pixels, origin top-left
    float2 uv : TEXCOORD0;        // atlas coordinates
    float4 color : COLOR0;        // straight alpha
    float texsel : TEXCOORD1;     // 0 = glyph atlas (t0), 1 = icon atlas (t1)
};

struct OverlayOut {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    float4 color : COLOR0;
    float texsel : TEXCOORD1;
};

OverlayOut OverlayVs(OverlayVertex input) {
    OverlayOut output;
    output.position = float4(input.position.x / viewport.x * 2.0 - 1.0,
                             1.0 - input.position.y / viewport.y * 2.0,
                             0.0, 1.0);
    output.uv = input.uv;
    output.color = input.color;
    output.texsel = input.texsel;
    return output;
}

// Two coverage atlases: the glyph atlas (t0) and the icon atlas (t1).
// Both are R8_UNORM coverage textures; the vertex colour is the ink.
// texsel selects which atlas to sample: 0 = glyphs, 1 = controller icons.
Texture2D<float> atlas : register(t0);
Texture2D<float> icon_atlas : register(t1);
SamplerState atlas_sampler : register(s0);

float4 OverlayPs(OverlayOut input) : SV_Target {
    const float coverage = (input.texsel < 0.5f)
                               ? atlas.Sample(atlas_sampler, input.uv)
                               : icon_atlas.Sample(atlas_sampler, input.uv);
    return float4(input.color.rgb, input.color.a * coverage);
}
