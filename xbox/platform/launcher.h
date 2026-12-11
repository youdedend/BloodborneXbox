// SPDX-License-Identifier: GPL-3.0-or-later
// The launcher's state machine, without WinRT.
//
// The console UI is a list of actions a gamepad moves through; the interesting
// part is which actions exist and when (a base-only dump gets "Continue anyway"
// and loses "Precompile", a running precompile disables "Start game"), plus the
// navigation edges (D-pad up on the first item wraps to the last). That part is
// pure and tested; the drawing lives in main.cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "xbox/platform/dump.h"

namespace bbx::platform {

enum class LauncherTab : std::uint8_t {
    kPlay = 0,
    kDisplay,
    kInput,
    kGameplay,
    kStability,
    kStorage,
    kDebug,
};
inline constexpr int kLauncherTabCount = 7;
[[nodiscard]] const char* LauncherTabName(LauncherTab tab);

enum class Action : std::uint8_t {
    kNone = 0,
    kStartGame,
    kPrecompile,
    kPickDump,
    kPickPatch,
    kTogglePatch,
    kToggleMods,
    kContinueUnpatched,
    kToggleFpsCap,
    kCycleResolution,
    kToggleVsync,
    kToggleSharpUpscale,
    kTogglePerformanceMode,
    kCycleShadowRes,
    kTogglePerfHud,
    kToggleSkipLogos,
    kToggleEnhancements,
    kCycleDeadzone,
    kToggleAutoBackup,
    kSyncCacheToUsb,
    kSyncCacheFromUsb,
    kBackupSavesToUsb,
    kRestoreSavesFromUsb,
    kMemorySelfTest,
    kQuit,
    kOpenDebugMenu,
    kCycleMasterVolume,
    kCycleCameraSensitivity,
    kCycleCameraFov,
    kCycleCameraDistance,
    kToggleInvertCameraX,
    kToggleInvertCameraY,
    kEditHunterName,
    kToggleTelemetry,
    kToggleVerboseLogging,
    kToggleSafeModeNextBoot,
    kResetSafeSeriesSDefaults,
    kFlushLogs,
    kExportDiagnostics,
    kCycleLodBias,
    kToggleSsao,
    kToggleAntiAlias,
    kToggleDynamicShadows,
    kToggleChromaticAberration,
    kToggleMotionBlur,
    kToggleDepthOfField,
    kToggleVignette,
};

[[nodiscard]] const char* ActionName(Action action);
[[nodiscard]] LauncherTab LauncherTabForAction(Action action);

struct Item {
    Action action = Action::kNone;
    std::string label;
    std::string hint;   // the second line, when the item is selected
    bool enabled = true;
    bool dangerous = false;  // the base-only "continue anyway"
    LauncherTab tab = LauncherTab::kPlay;
};

struct LauncherModel {
    DumpLayout layout;
    bool cache_current = false;
    bool precompiling = false;
    bool syncing = false;
    bool has_usb = false;
    std::size_t stages = 0;
    std::size_t pipelines = 0;
    std::string cache_stamp;
    std::string status_banner;
    std::string hunter_name;

    // Video, gameplay, post-processing, camera, audio and controller preferences.
    // Persisted in LocalState\\bbxbox.ini and editable in the launcher/quick menu.
    int fps_cap = 30;                  // 30 by default for Xbox pacing; 60 (60 FPS++) is optional.
    int render_res_mode = 0;           // 0 = 1920x1080, 1 = 1600x900, 2 = 1280x720, 3 = 960x540
    bool vsync = true;                 // DXGI sync interval 1 vs 0 (Xbox default: on)
    bool allow_tearing = false;        // DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING (Xbox default: off)
    bool sharp_upscale = true;         // HLSL SM 6.4 RCAS sharpening vs plain bilinear
    bool performance_mode = false;     // disables heavy YEBIS post passes (full effect on boot)
    bool ssao = true;                  // live ambient occlusion toggle
    bool anti_alias = true;            // live engine AA toggle
    bool dynamic_shadows = true;       // live dynamic light shadows toggle
    int shadow_resolution = 2;         // 0 Lowest, 1 Low, 2 Default, 3 High (live)
    int lod_bias = 0;                  // -2 finest .. +2 coarsest (live)
    bool perf_hud = false;             // compact corner FPS / RAM / GPU stats overlay
    bool skip_logos = true;            // skip intro company logos at boot
    bool enhancements = true;          // Hunter's Dream mirror, Rebirth Altar, Auto-Replenish
    bool chromatic_aberration = true;  // live graphics_patch CA mask
    bool motion_blur = true;           // live graphics_patch + shader_patch blur toggle
    bool depth_of_field = true;        // live YEBIS depth-of-field toggle
    bool vignette = true;              // live YEBIS vignette toggle
    int fov_percent = 100;             // 100..125% in 5% steps (live LockCamParam)
    int camera_distance_percent = 100; // 90..130% in 10% steps (live LockCamParam)
    int stick_deadzone_percent = 10;   // 0..20% in 5% steps (radial stick deadzone)
    int camera_sensitivity_percent = 100; // 50..150% right-stick camera response
    bool invert_camera_x = false;
    bool invert_camera_y = false;
    int master_volume_percent = 100;   // 0..100% host audio output gain
    bool auto_backup_saves = true;     // auto-mirror savedata to USB on exit

    // Debug-page preferences. Telemetry here controls the live display; the
    // safety watchdog and its stall protection remain enabled independently.
    bool telemetry_visible = true;
    bool verbose_logging = false;
    bool safe_mode_next_boot = false;

    // Live Xbox resource limits loaded from [xbox] in bbxbox.ini. The Stability
    // page reports the active values; the one-button Series S reset reapplies
    // the safe defaults to the runtime and persists them.
    int reserve_os_cores = 2;
    int guest_max_cores = 4;
    int max_cp_backlog = 2;
    int max_present_ms_abort = 1800;
    // Host-read budget in MB/s (0 = off): paces the game's storage intake so
    // the console's storage stack keeps headroom during asset loads (the I/O
    // half of the core-reserve rule). Applied by the hostfs ReadImpl.
    int io_read_mb_per_s = 0;
    // Diagnostic (xbox.skip_gpu_untile=1): suppress the untile Dispatch() so a
    // GPU hang can be bisected between the untile path and everything else.
    int skip_gpu_untile = 0;

    // The `<dump>\\mods` overlay: a directory the player drops loose files into
    // (`msg/`, `font/`, `menu/` - the Arabic localisation patch for CUSA03173
    // v1.09 is exactly that) which resolves ahead of `dvdroot_ps4` without the
    // dump being touched. `mods_present` is whether the directory exists,
    // `mods_enabled` the player's switch; the overlay is on by default when the
    // directory is there, because a player who put files there meant them.
    //
    // A localisation patch usually rewrites `eboot.bin` as well, and that file
    // no longer matches the SHA-256 the port pins for v1.09 - so the second
    // switch exists: with it on, a v1.09 eboot whose digest is not the pinned
    // one is loaded anyway (`BBHOST_ANY_EBOOT=1`'s meaning), and the digest is
    // logged so a bug report says which build was actually run.
    bool mods_present = false;
    bool mods_enabled = true;
    bool modded_eboot_ok = true;

    std::vector<Item> items;
    std::size_t selected = 0;

    // Rebuilds `items` from the state and keeps the selection on a sensible
    // item (the same action if it still exists, else the first enabled one).
    void Rebuild();
    void Move(int delta);  // wraps; skips disabled items; -1 up, +1 down
    void MoveInTab(LauncherTab tab, int delta);
    [[nodiscard]] bool SelectTab(LauncherTab tab);
    [[nodiscard]] const Item* Current() const;

    // What activating the current item means. kNone for a disabled item.
    [[nodiscard]] Action Activate() const;

    [[nodiscard]] std::string Title() const;
    [[nodiscard]] std::string Footer() const;
};

}  // namespace bbx::platform
