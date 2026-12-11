// SPDX-License-Identifier: GPL-3.0-or-later
#include "xbox/platform/launcher.h"

#include "xbox/platform/dump_panel.h"

#include <algorithm>
#include <utility>

namespace bbx::platform {

const char* LauncherTabName(LauncherTab tab) {
    switch (tab) {
    case LauncherTab::kPlay: return "Play";
    case LauncherTab::kDisplay: return "Display & Performance";
    case LauncherTab::kInput: return "Audio & Input";
    case LauncherTab::kGameplay: return "Bloodborne QoL";
    case LauncherTab::kStability: return "Xbox Stability & Resource Caps";
    case LauncherTab::kStorage: return "Storage & Logs";
    case LauncherTab::kDebug: return "Debug";
    }
    return "Play";
}

const char* ActionName(Action action) {
    switch (action) {
    case Action::kNone: return "none";
    case Action::kStartGame: return "start";
    case Action::kPrecompile: return "precompile";
    case Action::kPickDump: return "pick-dump";
    case Action::kPickPatch: return "pick-patch";
    case Action::kTogglePatch: return "toggle-patch";
    case Action::kToggleMods: return "toggle-mods";
    case Action::kContinueUnpatched: return "continue-unpatched";
    case Action::kToggleFpsCap: return "toggle-fps-cap";
    case Action::kCycleResolution: return "cycle-resolution";
    case Action::kToggleVsync: return "toggle-vsync";
    case Action::kToggleSharpUpscale: return "toggle-sharp-upscale";
    case Action::kTogglePerformanceMode: return "toggle-performance-mode";
    case Action::kCycleShadowRes: return "cycle-shadow-res";
    case Action::kTogglePerfHud: return "toggle-perf-hud";
    case Action::kToggleSkipLogos: return "toggle-skip-logos";
    case Action::kToggleEnhancements: return "toggle-enhancements";
    case Action::kCycleDeadzone: return "cycle-deadzone";
    case Action::kToggleAutoBackup: return "toggle-auto-backup";
    case Action::kSyncCacheToUsb: return "sync-cache-to-usb";
    case Action::kSyncCacheFromUsb: return "sync-cache-from-usb";
    case Action::kBackupSavesToUsb: return "backup-saves-to-usb";
    case Action::kRestoreSavesFromUsb: return "restore-saves-from-usb";
    case Action::kMemorySelfTest: return "memory-self-test";
    case Action::kQuit: return "quit";
    case Action::kOpenDebugMenu: return "open-debug-menu";
    case Action::kCycleMasterVolume: return "cycle-master-volume";
    case Action::kCycleCameraSensitivity: return "cycle-camera-sensitivity";
    case Action::kCycleCameraFov: return "cycle-camera-fov";
    case Action::kCycleCameraDistance: return "cycle-camera-distance";
    case Action::kToggleInvertCameraX: return "toggle-invert-camera-x";
    case Action::kToggleInvertCameraY: return "toggle-invert-camera-y";
    case Action::kEditHunterName: return "edit-hunter-name";
    case Action::kToggleTelemetry: return "toggle-telemetry";
    case Action::kToggleVerboseLogging: return "toggle-verbose-logging";
    case Action::kToggleSafeModeNextBoot: return "toggle-safe-mode-next-boot";
    case Action::kResetSafeSeriesSDefaults: return "reset-safe-series-s-defaults";
    case Action::kFlushLogs: return "flush-logs";
    case Action::kExportDiagnostics: return "export-diagnostics";
    case Action::kCycleLodBias: return "cycle-lod-bias";
    case Action::kToggleSsao: return "toggle-ssao";
    case Action::kToggleAntiAlias: return "toggle-anti-alias";
    case Action::kToggleDynamicShadows: return "toggle-dynamic-shadows";
    case Action::kToggleChromaticAberration: return "toggle-chromatic-aberration";
    case Action::kToggleMotionBlur: return "toggle-motion-blur";
    case Action::kToggleDepthOfField: return "toggle-depth-of-field";
    case Action::kToggleVignette: return "toggle-vignette";
    }
    return "none";
}

LauncherTab LauncherTabForAction(Action action) {
    switch (action) {
    case Action::kStartGame:
    case Action::kPrecompile:
    case Action::kContinueUnpatched:
    case Action::kOpenDebugMenu:
    case Action::kQuit:
        return LauncherTab::kPlay;

    case Action::kToggleFpsCap:
    case Action::kCycleResolution:
    case Action::kToggleVsync:
    case Action::kToggleSharpUpscale:
    case Action::kTogglePerformanceMode:
    case Action::kCycleShadowRes:
    case Action::kTogglePerfHud:
    case Action::kCycleLodBias:
    case Action::kToggleSsao:
    case Action::kToggleAntiAlias:
    case Action::kToggleDynamicShadows:
    case Action::kToggleChromaticAberration:
    case Action::kToggleMotionBlur:
    case Action::kToggleDepthOfField:
    case Action::kToggleVignette:
        return LauncherTab::kDisplay;

    case Action::kCycleDeadzone:
    case Action::kCycleMasterVolume:
    case Action::kCycleCameraSensitivity:
    case Action::kCycleCameraFov:
    case Action::kCycleCameraDistance:
    case Action::kToggleInvertCameraX:
    case Action::kToggleInvertCameraY:
        return LauncherTab::kInput;

    case Action::kEditHunterName:
    case Action::kToggleSkipLogos:
    case Action::kToggleEnhancements:
    case Action::kToggleMods:
        return LauncherTab::kGameplay;

    case Action::kResetSafeSeriesSDefaults:
        return LauncherTab::kStability;

    case Action::kPickDump:
    case Action::kPickPatch:
    case Action::kTogglePatch:
    case Action::kToggleAutoBackup:
    case Action::kSyncCacheToUsb:
    case Action::kSyncCacheFromUsb:
    case Action::kBackupSavesToUsb:
    case Action::kRestoreSavesFromUsb:
        return LauncherTab::kStorage;

    case Action::kMemorySelfTest:
    case Action::kToggleTelemetry:
    case Action::kToggleVerboseLogging:
    case Action::kToggleSafeModeNextBoot:
    case Action::kFlushLogs:
    case Action::kExportDiagnostics:
        return LauncherTab::kDebug;

    case Action::kNone:
        break;
    }
    return LauncherTab::kPlay;
}

void LauncherModel::Rebuild() {
    const Action previous = Current() ? Current()->action : Action::kNone;
    items.clear();

    const bool ready = layout.layout_ok() && !layout.base_path.empty();
    const bool supported = ready && VersionSupported(layout.EffectiveVersion());
    const auto add = [this](Action action, std::string label, std::string hint,
                            bool enabled = true, bool dangerous = false) {
        Item item;
        item.action = action;
        item.label = std::move(label);
        item.hint = std::move(hint);
        item.enabled = enabled;
        item.dangerous = dangerous;
        item.tab = LauncherTabForAction(action);
        items.push_back(std::move(item));
    };
    const auto add_info = [this](LauncherTab tab, std::string label, std::string hint) {
        Item item;
        item.action = Action::kNone;
        item.label = std::move(label);
        item.hint = std::move(hint);
        item.enabled = false;
        item.tab = tab;
        items.push_back(std::move(item));
    };

    // Play / Home
    if (ready && supported) {
        add(Action::kStartGame, "Play Bloodborne",
            "Launch the verified Bloodborne v1.09 layout on Xbox Series X|S", !precompiling);
        add(Action::kPrecompile,
            precompiling ? "Compiling Shaders..." : (cache_current ? "Rebuild Shader Cache" : "Precompile Shaders"),
            "Build the native Xbox shader cache before entering Yharnam", !precompiling);
    }
    if (ready && !supported) {
        add(Action::kContinueUnpatched,
            "Play Anyway (" + layout.EffectiveVersion() + ", unverified)",
            "Launch an unverified build; make a save backup first", !precompiling, true);
    }
    add(Action::kOpenDebugMenu, "Open Xbox Debug Menu",
        "Live hardware, memory, frame, command-processor and log diagnostics");
    add(Action::kQuit, "Quit", "Exit the launcher", true);

    // Display & Performance
    add(Action::kToggleFpsCap,
        fps_cap >= 60 ? "Frame Rate: 60 FPS" : "Frame Rate: 30 FPS",
        "Choose native 30 FPS pacing or the 60 FPS patch", !precompiling);
    const char* res_label = "Render Resolution: 1080p";
    if (render_res_mode == 1) res_label = "Render Resolution: 900p";
    else if (render_res_mode == 2) res_label = "Render Resolution: 720p";
    else if (render_res_mode >= 3) res_label = "Render Resolution: 540p";
    add(Action::kCycleResolution, res_label,
        "Internal resolution upscaled to the television output", !precompiling);
    add(Action::kToggleVsync, vsync ? "VSync: on" : "VSync: off",
        "Synchronize to display refresh; off may help VRR displays", !precompiling);
    add(Action::kToggleSharpUpscale,
        sharp_upscale ? "Upscaling: FSR Sharp" : "Upscaling: Bilinear",
        "Enable or disable the console RCAS sharpening pass", !precompiling);
    add(Action::kTogglePerformanceMode,
        performance_mode ? "Performance Mode: on" : "Performance Mode: off",
        "Reduce heavy post-processing for steadier frame pacing", !precompiling);
    const char* shadow_label = "Shadow Quality: Default";
    if (shadow_resolution <= 0) shadow_label = "Shadow Quality: Lowest";
    else if (shadow_resolution == 1) shadow_label = "Shadow Quality: Low";
    else if (shadow_resolution >= 3) shadow_label = "Shadow Quality: High";
    add(Action::kCycleShadowRes, shadow_label,
        "Sun, lamp and torch shadow-map quality", !precompiling);
    add(Action::kToggleDynamicShadows,
        dynamic_shadows ? "Dynamic Shadows: on" : "Dynamic Shadows: off",
        "Enable Bloodborne's dynamic light shadows", !precompiling);
    add(Action::kToggleSsao, ssao ? "Ambient Occlusion: on" : "Ambient Occlusion: off",
        "Screen-space ambient occlusion", !precompiling);
    add(Action::kToggleAntiAlias, anti_alias ? "Anti-Aliasing: on" : "Anti-Aliasing: off",
        "Toggle the game's anti-aliasing pass", !precompiling);
    add(Action::kCycleLodBias, "Model Detail: " + std::to_string(lod_bias),
        "Model LOD bias from finest (-2) to fastest (+2)", !precompiling);
    add(Action::kToggleChromaticAberration,
        chromatic_aberration ? "Chromatic Aberration: on" : "Chromatic Aberration: off",
        "Toggle the chromatic-aberration post effect", !precompiling);
    add(Action::kToggleMotionBlur, motion_blur ? "Motion Blur: on" : "Motion Blur: off",
        "Toggle camera and object motion blur", !precompiling);
    add(Action::kToggleDepthOfField, depth_of_field ? "Depth of Field: on" : "Depth of Field: off",
        "Toggle cinematic depth-of-field blur", !precompiling);
    add(Action::kToggleVignette, vignette ? "Vignette: on" : "Vignette: off",
        "Toggle the edge-darkening post effect", !precompiling);
    add(Action::kTogglePerfHud, perf_hud ? "Performance HUD: on" : "Performance HUD: off",
        "Show FPS, frame time and memory while the game runs", !precompiling);

    // Audio & Input
    add(Action::kCycleMasterVolume, "Master Volume: " + std::to_string(master_volume_percent) + "%",
        "Host audio output level; adjust with left/right or A", !precompiling);
    add(Action::kCycleDeadzone,
        "Stick Deadzone: " + std::to_string(stick_deadzone_percent) + "%",
        "Inner radial deadzone for both controller sticks", !precompiling);
    add(Action::kCycleCameraSensitivity,
        "Camera Sensitivity: " + std::to_string(camera_sensitivity_percent) + "%",
        "Right-stick camera response from 50% to 150%", !precompiling);
    add(Action::kCycleCameraFov,
        "Camera FOV: " + std::to_string(fov_percent) + "%",
        "Camera field-of-view scale from 100% to 125%", !precompiling);
    add(Action::kCycleCameraDistance,
        "Camera Distance: " + std::to_string(camera_distance_percent) + "%",
        "Camera distance scale from 90% to 130%", !precompiling);
    add(Action::kToggleInvertCameraX,
        invert_camera_x ? "Invert Camera X: on" : "Invert Camera X: off",
        "Reverse horizontal right-stick camera input", !precompiling);
    add(Action::kToggleInvertCameraY,
        invert_camera_y ? "Invert Camera Y: on" : "Invert Camera Y: off",
        "Reverse vertical right-stick camera input", !precompiling);

    // Bloodborne-specific quality of life and player identity.
    add(Action::kToggleSkipLogos, skip_logos ? "Skip Intro Logos: on" : "Skip Intro Logos: off",
        "Skip the startup company logos", !precompiling);
    add(Action::kToggleEnhancements,
        enhancements ? "Quality-of-Life Patches: on" : "Quality-of-Life Patches: off",
        "Hunter's Dream mirror, Rebirth Altar and auto-replenish", !precompiling);
    add(Action::kEditHunterName,
        hunter_name.empty() ? "Hunter Name: default" : "Hunter Name: " + hunter_name,
        "Set the preferred name used by the game and character-entry prompt", !precompiling);
    if (mods_present) {
        add(Action::kToggleMods, mods_enabled ? "Mods Overlay: on" : "Mods Overlay: off",
            "Load loose files from dump\\mods ahead of dvdroot_ps4", true);
    } else {
        add_info(LauncherTab::kGameplay, "Mods Overlay: no mods folder found",
                 "Create dump\\mods to enable the existing loose-file overlay");
    }

    // Xbox stability/resource caps. These are the active values loaded from
    // [xbox] in bbxbox.ini; the safe-default button below applies them immediately.
    add_info(LauncherTab::kStability,
             "guest_max_cores: " + std::to_string(guest_max_cores),
             "Caps guest worker affinity; the effective CPU mask is visible in Debug");
    add_info(LauncherTab::kStability,
             "reserve_os_cores: " + std::to_string(reserve_os_cores),
             "Cores reserved for the Xbox OS, UI and watchdog");
    add_info(LauncherTab::kStability,
             "max_cp_backlog: " + std::to_string(max_cp_backlog),
             "Hard command-processor queue limit; the live count is visible in Debug");
    add_info(LauncherTab::kStability,
             "max_present_ms_abort: " + std::to_string(max_present_ms_abort) + " ms",
             "Present-stall tripwire threshold before the emergency exit");
    add_info(LauncherTab::kStability,
             "io_read_mb_per_s: " + std::to_string(io_read_mb_per_s),
             "Host-read budget; 0 = unlimited (pace loads so the storage stack breathes)");
    add_info(LauncherTab::kStability,
             "skip_gpu_untile: " + std::to_string(skip_gpu_untile),
             "Diagnostic: 1 suppresses the untile dispatch (stale frame) to bisect a GPU hang");
    add(Action::kResetSafeSeriesSDefaults, "Reset to Safe Series S Defaults",
        "Restore safe CPU/queue/present caps, 30 FPS, 720p (540p in Safe Mode), VSync and conservative effects now");

    // Storage & Logs. Folder selection remains the built-in Xbox system picker;
    // its FutureAccessList grant is persisted so the app never browses USB itself.
    add_info(LauncherTab::kStorage, has_usb ? "USB Folder: selected" : "USB Folder: not selected",
             "The existing Xbox folder picker opens from Choose USB Game Folder; its grant is remembered");
    add(Action::kPickDump, "Choose USB Game Folder",
        "Open the built-in Xbox system folder picker; the selected custom folder is remembered", true);
    if (!layout.patch_path.empty()) {
        add(Action::kTogglePatch,
            layout.use_patch ? "Use 1.09 Update: on" : "Use 1.09 Update: off",
            "Switch between the base dump and the selected update folder", true);
    } else {
        add(Action::kPickPatch, "Add 1.09 Update Folder",
            "Choose a separate update folder for split dumps", true);
    }
    add_info(LauncherTab::kStorage,
             cache_current ? "Shader Bake: ready (" + std::to_string(stages) + " stages)"
                           : (precompiling ? "Shader Bake: compiling" : "Shader Bake: not built"),
             "Precompile status and the validated cache remain visible on the Play page");
    add_info(LauncherTab::kStorage, has_usb ? "Logs: LocalState + USB mirror" : "Logs: LocalState only",
             "loader.log and errors.log are kept locally; a selected USB folder enables a mirror");
    add_info(LauncherTab::kStorage, "Wi-Fi Log Server: unavailable",
             "This UWP package has no internetClientServer capability; export diagnostics to USB");
    add_info(LauncherTab::kStorage,
             safe_mode_next_boot ? "Next-Boot Safe Mode: armed" : "Next-Boot Safe Mode: off",
             "Arm or cancel this recovery option from the Debug menu");
    if (has_usb) {
        add(Action::kToggleAutoBackup,
            auto_backup_saves ? "Auto-Backup Saves: on" : "Auto-Backup Saves: off",
            "Mirror savedata to the selected USB folder when exiting the game", !precompiling);
        if (!syncing) {
            add(Action::kSyncCacheToUsb, "Export Shader Cache to USB",
                "Copy the validated DXIL shader cache to the selected folder", !precompiling);
            add(Action::kSyncCacheFromUsb, "Import Shader Cache from USB",
                "Import a shader cache and validate its manifest before use", !precompiling);
            add(Action::kBackupSavesToUsb, "Backup Saves & Logs to USB",
                "Copy savedata, settings and diagnostic logs", !precompiling);
            add(Action::kRestoreSavesFromUsb, "Restore Saves from USB",
                "Restore savedata from the selected folder's backup", !precompiling, true);
        } else {
            add_info(LauncherTab::kStorage, "USB task in progress",
                     "The browser and launcher stay responsive while files are copied");
        }
    } else {
        add_info(LauncherTab::kStorage, "USB actions unavailable",
                 "Choose a custom folder above to enable cache and save transfers");
    }

    // Dedicated Xbox Debug menu: live readouts are drawn beside these actions.
    add(Action::kToggleTelemetry,
        telemetry_visible ? "Live Telemetry: on" : "Live Telemetry: off",
        "Show or hide the debug metrics panel; the safety watchdog stays active");
    add(Action::kToggleVerboseLogging,
        verbose_logging ? "Verbose Logging: on" : "Verbose Logging: off",
        "Include debug-level host messages in loader.log");
    add(Action::kToggleSafeModeNextBoot,
        safe_mode_next_boot ? "Next-Boot Safe Mode: armed" : "Next-Boot Safe Mode: off",
        "Use conservative Series S display and post-processing settings next launch");
    add(Action::kFlushLogs, "Flush Logs Now",
        "Flush loader, error and USB-mirror logs to storage");
    add(Action::kExportDiagnostics, "Export Diagnostics to USB",
        has_usb ? "Copy diagnostic logs only; savedata and settings stay untouched"
                : "Choose a USB folder in Storage first",
        has_usb && !syncing && !precompiling);
    add(Action::kMemorySelfTest, "Run Memory Self-Test",
        "Verify the guest memory arena contract and write a report", !precompiling);

    selected = 0;
    if (previous != Action::kNone) {
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (items[i].action == previous && items[i].enabled) {
                selected = i;
                break;
            }
        }
    }
    if (selected < items.size() && !items[selected].enabled) Move(1);
}

void LauncherModel::Move(int delta) {
    if (items.empty()) return;
    const std::size_t count = items.size();
    std::size_t at = selected;
    for (std::size_t step = 0; step < count; ++step) {
        at = delta >= 0 ? (at + 1) % count : (at + count - 1) % count;
        if (items[at].enabled) {
            selected = at;
            return;
        }
    }
}

void LauncherModel::MoveInTab(LauncherTab tab, int delta) {
    std::vector<std::size_t> enabled_items;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (items[i].tab == tab && items[i].enabled) enabled_items.push_back(i);
    }
    if (enabled_items.empty()) return;

    std::size_t pos = delta >= 0 ? enabled_items.size() - 1u : 0u;
    for (std::size_t i = 0; i < enabled_items.size(); ++i) {
        if (enabled_items[i] == selected) {
            pos = i;
            break;
        }
    }
    const std::size_t n = enabled_items.size();
    selected = enabled_items[delta >= 0 ? (pos + 1u) % n : (pos + n - 1u) % n];
}

bool LauncherModel::SelectTab(LauncherTab tab) {
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (items[i].tab == tab && items[i].enabled) {
            selected = i;
            return true;
        }
    }
    return false;
}

const Item* LauncherModel::Current() const {
    return selected < items.size() ? &items[selected] : nullptr;
}

Action LauncherModel::Activate() const {
    const Item* item = Current();
    if (!item || !item->enabled) return Action::kNone;
    return item->action;
}

std::string LauncherModel::Title() const {
    return "Bloodborne";
}

std::string LauncherModel::Footer() const {
    std::string text = BbPanel::PanelText(layout);
    const std::string banner = BbPanel::BaseOnlyBanner(layout);
    if (!banner.empty()) text += "\n\n" + banner;
    text += "\n" + BbPanel::CacheLine(stages, pipelines, cache_stamp, cache_current);
    if (!hunter_name.empty()) {
        text += "\nHunter: " + hunter_name + " (press Menu to rename)";
    } else {
        text += "\nHunter: default (press Menu to set default name)";
    }
    if (!status_banner.empty()) text += "\nStatus: " + status_banner;
    const Item* item = Current();
    if (item && !item->hint.empty()) text += "\n\n" + item->label + ": " + item->hint;
    return text;
}

}  // namespace bbx::platform
