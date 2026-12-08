// SPDX-License-Identifier: GPL-3.0-or-later
// Replay: the one place the port turns a recorded stream of operations into D3D12
// calls, and the one place the port's own passes are drawn.
//
// What it does, in the order a frame happens:
//
//   BeginFrame   reset the frame's allocator and command list
//   ExecuteStream  WalkStream() the block first (a truncated or garbage block is
//                  reported and not replayed), then emit: clears, buffer fills and
//                  copies through an upload ring, barriers via bbx_barriers,
//                  markers as PIX events, dispatches through the untile pipeline
//   DrawPresent  the fullscreen triangle that samples the frame image
//   DrawOverlay  glyph quads and solid panels: telemetry, launcher, boot report
//   EndFrame     transition to PRESENT, execute, signal the fence, Present()
//
// What it does not do yet, and says so in the stats rather than silently: image
// copies (kCopyImage, kCopyBufferToImage, kCopyImageToBuffer) need the guest's
// resource table, which arrives with P3's draw path. They are counted as skipped
// with the reason logged once.
//
// `RunStreamSelftest` is the console's own lie detector: it dispatches the
// build-time `SelftestCs`, waits on the fence, reads the buffer back through a
// READBACK heap and compares against the CPU's copy of the same arithmetic. A GPU
// that never sees the fence advance fails here, once, at boot, on the launcher.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "src/host/d3d12/bbx_d3d12.h"
#include "src/host/d3d12/bbx_stream.h"
#include "src/host/d3d12/bbx_scanout.h"
#include "src/host/d3d12/bbx_untile.h"

namespace bbx::d3d12 {

struct GpuSubmitRecord;

class Device;
class PipelineSet;
class Swapchain;

struct ReplayStats {
    std::uint64_t frames = 0;
    std::uint64_t records = 0;
    std::uint64_t clears = 0;
    std::uint64_t copies = 0;
    std::uint64_t barriers = 0;
    std::uint64_t dispatches = 0;
    std::uint64_t markers = 0;
    std::uint64_t skipped_images = 0;   // image copies: P3's resource table
    std::uint64_t upload_bytes = 0;
    std::uint64_t walk_errors = 0;
    [[nodiscard]] std::string Describe() const;
};

class Replay {
public:
    // One vertex of the overlay pass; 36 bytes, the same layout pipeline.cpp's
    // input layout describes and overlay.hlsl's OverlayVertex expects.
    // The trailing texsel picks the coverage atlas: 0 = glyphs (t0), 1 = icons (t1).
    struct OverlayVertex {
        float x = 0, y = 0;
        float u = 0, v = 0;
        float r = 1, g = 1, b = 1, a = 1;
        float texsel = 0;
    };

    Replay() = default;
    ~Replay();
    Replay(const Replay&) = delete;
    Replay& operator=(const Replay&) = delete;

    Status Create(Device& device, Swapchain& swapchain, PipelineSet& pipelines);
    void Destroy();

    [[nodiscard]] bool Ready() const { return command_list_ != nullptr; }

    Status BeginFrame();
    // Replays one recorded block. Walks it first: a truncated block replays what
    // is structurally valid and reports the error instead of reading past it.
    Status ExecuteStreamBlock(std::span<const std::uint8_t> block);
    Status DrawPresent(float red, float green, float blue, float sharpness = 0.0f);
    // Zero-copy direct GPU scanout: samples a native GPU render target owned by
    // GuestGraphics directly (transitioning RENDER_TARGET -> PIXEL_SHADER_RESOURCE
    // -> RENDER_TARGET) without CPU readback, staging copy, or UntileCs.
    Status DrawPresentDirect(ID3D12Resource* src_rt, DXGI_FORMAT format, std::uint32_t width,
                             std::uint32_t height, float red, float green, float blue,
                             float sharpness = 0.0f);
    // GPU-to-GPU snapshot of a native GuestGraphics render target into `frame_image_`
    // right after `FlushAllLocked()` closes all guest batches. Later 60 Hz UI
    // refreshes between 30 Hz guest flips then sample `frame_image_` via
    // `DrawPresent()` without ever racing an open GuestGraphics command list on
    // `src_rt`'s `RENDER_TARGET` resource state.
    Status CopyFrameFromTarget(ID3D12Resource* src_rt, DXGI_FORMAT format, std::uint32_t width,
                               std::uint32_t height);

    // The guest's scanout buffer, uploaded into the image DrawPresent samples.
    // Called inside a frame, between BeginFrame and DrawPresent: the copy goes on
    // that frame's command list, so the guest thread never waits on the GPU, and
    // a frame that does not fit is dropped rather than stalled. A size change
    // recreates the image (the placeholder is 256x256 until the first flip).
    // The pixels are RGBA8, linearly: the stream's own transfers and the HLE's
    // own frames. A display buffer's format and tiling arrive with the display
    // HLE (bbx_scanout), and that overload makes the image in the guest's own
    // format - never a swizzle of it - and untiles a tiled buffer before the
    // present pass samples it.
    Status UploadFrame(const std::uint8_t* rgba, std::uint32_t width, std::uint32_t height);
    Status UploadFrame(const std::uint8_t* pixels, const ScanoutDesc& desc);
    Status DrawOverlay();

    // The glyph atlas is uploaded once (an R8_UNORM coverage texture).
    Status UploadGlyphAtlas(const std::uint8_t* coverage, std::uint32_t width, std::uint32_t height);
    // The icon atlas (Kenney Xbox Series button sprites) is a second R8_UNORM
    // coverage texture, sampled via texsel=1 in the overlay shader.
    Status UploadIconAtlas(const std::uint8_t* coverage, std::uint32_t width, std::uint32_t height);
    void ResetOverlay();
    void AddOverlayQuad(float x, float y, float width, float height, float u0, float v0, float u1,
                        float v1, const float rgba[4]);
    // Same as AddOverlayQuad but samples the icon atlas (texsel = 1).
    void AddOverlayIconQuad(float x, float y, float width, float height, float u0, float v0,
                            float u1, float v1, const float rgba[4]);
    void AddOverlaySolid(float x, float y, float width, float height, const float rgba[4]);

    // Permanent CBV/SRV/UAV descriptor slots owned by Replay at the start of the
    // device's single shader-visible heap; the guest descriptor arena begins after
    // this block so the two never overlap.
    static constexpr std::uint32_t kReservedCbvSrvUavDescriptors = 16;

    // The untiling compute pass: one Dispatch per planned tile row block, with the
    // plan's own group counts (bbx_untile decides them, not this file).
    Status DispatchUntile(const UntilePlan& plan, ID3D12Resource* tiled_source,
                          std::uint64_t source_bytes, ID3D12Resource* linear_destination,
                          std::uint64_t destination_bytes, std::uint32_t bytes_per_tile,
                          bool source_is_upload = false);

    Status EndFrame(bool vsync, std::atomic<const char*>* phase = nullptr);

    // Boot: dispatch, fence, readback, compare. `elements` is the buffer length.
    Status RunStreamSelftest(std::uint32_t elements = 64);
    [[nodiscard]] bool SelftestPassed() const { return selftest_passed_; }
    [[nodiscard]] const std::string& SelftestReport() const { return selftest_report_; }

    [[nodiscard]] const ReplayStats& Stats() const { return stats_; }
    // Whether the last EndFrame's flip actually reached the compositor: a
    // non-blocking Present answers DXGI_ERROR_WAS_STILL_DRAWING when every buffer
    // is still the compositor's, and that is a skip, not a frame.
    [[nodiscard]] bool LastFramePresented() const { return last_frame_presented_; }
    // True when the last EndFrame's flip was skipped because the swapchain still
    // owned every buffer (DXGI_ERROR_WAS_STILL_DRAWING). That is pacing - a loop
    // faster than the refresh - and must never be reported as a hang.
    [[nodiscard]] bool LastFramePaced() const { return last_frame_paced_; }
    // Split of the last EndFrame wall clock: CloseAndSubmit vs DXGI Present.
    [[nodiscard]] std::uint64_t LastSubmitMs() const { return last_submit_ms_; }
    [[nodiscard]] std::uint64_t LastDxgiPresentMs() const { return last_dxgi_present_ms_; }
    [[nodiscard]] std::uint64_t LastQueueMutexWaitMs() const { return last_queue_mutex_wait_ms_; }
    [[nodiscard]] std::uint64_t LastDxgiCallMs() const { return last_dxgi_call_ms_; }
    // The swapchain this replay presents into (its present/skip counters are what
    // the frame diagnostic quotes).
    [[nodiscard]] const Swapchain* Chain() const { return swapchain_; }
    [[nodiscard]] std::string Describe() const;

private:
    struct Slice {
        D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
        D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
    };
    Slice AllocateCbvSrvUav(std::uint32_t count = 1);
    Slice ReserveSamplers(std::uint32_t count = 1);
    Status CreateUploadRing();
    Status CreateOverlayBuffer();
    Status CreateWhiteTexture();
    Status CreateFrameImage(std::uint32_t width, std::uint32_t height, DxgiFormat format);
    Status CreateSelftestResources(std::uint32_t elements);
    Status CloseAndSubmit();
    Status CloseAndSubmit(const GpuSubmitRecord& meta);
    Status TransitionBarrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                             D3D12_RESOURCE_STATES after, bool uav = false);

    Device* device_ = nullptr;
    Swapchain* swapchain_ = nullptr;
    PipelineSet* pipelines_ = nullptr;

    ComPtr<ID3D12GraphicsCommandList> command_list_;
    ComPtr<ID3D12Resource> upload_;         // the per-frame ring, mapped
    void* upload_mapped_ = nullptr;
    std::uint64_t upload_capacity_ = 0;
    std::uint64_t upload_used_ = 0;

    ComPtr<ID3D12Resource> frame_image_;    // the guest's scanout image (256x256 until the first flip)
    // Its size, and the staging buffer the guest's frame is copied through: one
    // UPLOAD heap buffer, remade when the frame grows, kept out of the 4 MiB
    // per-frame ring a 1080p frame does not fit in.
    std::uint32_t frame_image_width_ = 0, frame_image_height_ = 0;
    DxgiFormat frame_image_format_ = DxgiFormat::kUnknown;
    // A tiled display buffer is untiled on the GPU into this buffer, and the
    // texture copy reads it: UntileCs writes raw bytes, so the frame image's
    // rows have to exist as bytes before they can be a texture.
    ComPtr<ID3D12Resource> frame_linear_;
    std::uint64_t frame_linear_bytes_ = 0;
    ComPtr<ID3D12Resource> frame_staging_;
    void* frame_staging_mapped_ = nullptr;
    std::uint64_t frame_staging_bytes_ = 0;
    ComPtr<ID3D12Resource> atlas_;          // R8_UNORM glyph coverage
    ComPtr<ID3D12Resource> icon_atlas_;     // R8_UNORM icon coverage (Kenney buttons)
    ComPtr<ID3D12Resource> white_;          // 1x1 white: solid overlay panels
    Slice frame_srv_{};
    Slice atlas_srv_{};
    Slice icon_atlas_srv_{};
    Slice white_srv_{};
    Slice untile_srv_{};
    Slice untile_uav_{};
    ID3D12Resource* untile_srv_res_ = nullptr;
    std::uint64_t untile_srv_bytes_ = 0;
    ID3D12Resource* untile_uav_res_ = nullptr;
    std::uint64_t untile_uav_bytes_ = 0;
    std::uint64_t last_upload_fence_ = 0;
    bool frame_uploaded_this_frame_ = false;
    std::array<Slice, 3> direct_frame_srvs_{};

    ComPtr<ID3D12Resource> overlay_vertices_;
    void* overlay_mapped_ = nullptr;
    std::uint64_t overlay_capacity_ = 0;
    std::uint32_t overlay_count_ = 0;

    ComPtr<ID3D12Resource> selftest_uav_;
    ComPtr<ID3D12Resource> selftest_readback_;
    Slice selftest_descriptor_{};

    // The swapchain's buffers keep their state across frames: FLIP_DISCARD hands
    // them back in RENDER_TARGET the first time and PRESENT after every EndFrame,
    // and a transition that lies about `before` is a device removal.
    std::array<D3D12_RESOURCE_STATES, 3> buffer_state_{};
    std::uint32_t next_cbv_srv_uav_ = 0;
    std::uint32_t next_sampler_ = 0;
    std::uint32_t frame_width_ = 0;
    std::uint32_t frame_height_ = 0;
    bool in_frame_ = false;
    bool last_frame_presented_ = false;
    bool last_frame_paced_ = false;
    std::uint64_t last_submit_ms_ = 0;
    std::uint64_t last_dxgi_present_ms_ = 0;
    std::uint64_t last_queue_mutex_wait_ms_ = 0;
    std::uint64_t last_dxgi_call_ms_ = 0;
    bool frame_untiled_this_frame_ = false;
    std::uint32_t frame_untile_gx_ = 0;
    std::uint32_t frame_untile_gy_ = 0;
    std::uint32_t frame_untile_gz_ = 0;
    std::uint32_t frame_untile_ops_ = 0;
    std::uint64_t frame_upload_bytes_ = 0;
    bool selftest_passed_ = false;
    std::string selftest_report_ = "not run";
    ReplayStats stats_{};
};

}  // namespace bbx::d3d12
