// SPDX-License-Identifier: GPL-3.0-or-later
#include "xbox/platform/launcher.h"

#include "xbox/platform/dump_panel.h"

namespace bbx::platform {

const char* ActionName(Action action) {
    switch (action) {
    case Action::kNone: return "none";
    case Action::kStartGame: return "start";
    case Action::kPrecompile: return "precompile";
    case Action::kPickDump: return "pick-dump";
    case Action::kPickPatch: return "pick-patch";
    case Action::kTogglePatch: return "toggle-patch";
    case Action::kToggleMods: return "toggle-mods";
    case Action::kToggleModdedEboot: return "toggle-modded-eboot";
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
    }
    return "none";
}

void LauncherModel::Rebuild() {
    const Action previous = Current() ? Current()->action : Action::kNone;
    items.clear();

    const bool ready = layout.layout_ok() && !layout.base_path.empty();
    const bool supported = ready && VersionSupported(layout.EffectiveVersion());

    if (ready && supported) {
        items.push_back(Item{Action::kStartGame, "Play Bloodborne",
                             "Launch Bloodborne v1.09 on Xbox Series X|S", !precompiling, false});
        items.push_back(Item{Action::kPrecompile,
                             precompiling ? "Compiling Shaders..." : (cache_current ? "Rebuild Shader Cache" : "Precompile Shaders"),
                             "Compile PS4 GCN shaders to native Xbox DXIL 6.4 ahead of gameplay",
                             !precompiling, false});
    }
    if (ready && !supported) {
        items.push_back(Item{Action::kContinueUnpatched,
                             "Play Anyway (" + layout.EffectiveVersion() + ", unverified)",
                             "Launch an unverified build; keep a save backup", !precompiling, true});
    }
    items.push_back(Item{Action::kPickDump, "Select Game Folder",
                         "Choose the folder containing eboot.bin, sce_module, sce_sys and dvdroot_ps4",
                         !precompiling, false});
    if (!layout.patch_path.empty()) {
        items.push_back(Item{Action::kTogglePatch,
                             layout.use_patch ? "Use 1.09 Update: on" : "Use 1.09 Update: off",
                             "Switch between the base dump and the 1.09 update overlay", true, false});
    } else {
        items.push_back(Item{Action::kPickPatch, "Add 1.09 Update Folder",
                             "Select a separate 1.09 update folder for split dumps", true, false});
    }
    if (mods_present) {
        items.push_back(Item{Action::kToggleMods, mods_enabled ? "Mods Overlay: on" : "Mods Overlay: off",
                             "Load loose files from dump\\mods ahead of dvdroot_ps4",
                             true, false});
    }
    if (ready) {
        items.push_back(Item{Action::kToggleModdedEboot,
                             modded_eboot_ok ? "Allow Modded eboot: on" : "Allow Modded eboot: off",
                             "Allow booting an eboot whose SHA-256 differs from pinned v1.09",
                             !precompiling, true});
    }
    items.push_back(Item{Action::kToggleFpsCap,
                         fps_cap >= 60 ? "Frame Rate: 60 FPS" : "Frame Rate: 30 FPS",
                         "Toggle native 30 FPS or 60 FPS timestep patching (adjustable in-game)",
                         !precompiling, false});
    const char* res_label = "Render Resolution: 1080p";
    if (render_res_mode == 1) {
        res_label = "Render Resolution: 900p";
    } else if (render_res_mode == 2) {
        res_label = "Render Resolution: 720p";
    } else if (render_res_mode >= 3) {
        res_label = "Render Resolution: 540p";
    }
    items.push_back(Item{Action::kCycleResolution, res_label,
                         "Internal render resolution upscaled to TV output (adjustable in-game)",
                         !precompiling, false});
    items.push_back(Item{Action::kToggleVsync,
                         vsync ? "VSync: on" : "VSync: off",
                         "Lock to display refresh or unlock for VRR / FreeSync displays",
                         !precompiling, false});
    items.push_back(Item{Action::kToggleSharpUpscale,
                         sharp_upscale ? "Upscaling: FSR Sharp" : "Upscaling: Bilinear",
                         "HLSL SM 6.4 contrast-adaptive sharpening for 1440p and 4K displays",
                         !precompiling, false});
    items.push_back(Item{Action::kTogglePerformanceMode,
                         performance_mode ? "Performance Mode: on" : "Performance Mode: off",
                         "Reduce heavy YEBIS post-processing for maximum 60 FPS headroom",
                         !precompiling, false});
    const char* shadow_label = "Shadow Quality: Default";
    if (shadow_resolution <= 0) {
        shadow_label = "Shadow Quality: Lowest";
    } else if (shadow_resolution == 1) {
        shadow_label = "Shadow Quality: Low";
    } else if (shadow_resolution >= 3) {
        shadow_label = "Shadow Quality: High";
    }
    items.push_back(Item{Action::kCycleShadowRes, shadow_label,
                         "Sun, lamp, and torch shadow map resolution (adjustable in-game)",
                         !precompiling, false});
    items.push_back(Item{Action::kToggleSkipLogos,
                         skip_logos ? "Skip Intro Logos: on" : "Skip Intro Logos: off",
                         "Boot directly to the title screen without startup logos",
                         !precompiling, false});
    items.push_back(Item{Action::kToggleEnhancements,
                         enhancements ? "Gameplay Enhancements: on" : "Gameplay Enhancements: off",
                         "Hunter's Dream mirror, Altar of Despair respec, and auto-replenish",
                         !precompiling, false});
    items.push_back(Item{Action::kCycleDeadzone,
                         "Stick Deadzone: " + std::to_string(stick_deadzone_percent) + "%",
                         "Inner radial deadzone for both analog sticks (0% to 20%)",
                         !precompiling, false});
    items.push_back(Item{Action::kTogglePerfHud,
                         perf_hud ? "Performance HUD: on" : "Performance HUD: off",
                         "Show compact FPS, frame time, and memory stats during gameplay",
                         !precompiling, false});
    if (has_usb && !syncing) {
        items.push_back(Item{Action::kToggleAutoBackup,
                             auto_backup_saves ? "Auto-Backup Saves: on"
                                               : "Auto-Backup Saves: off",
                             "Automatically mirror savedata to USB when exiting the game",
                             !precompiling, false});
        items.push_back(Item{Action::kSyncCacheToUsb, "Export Shader Cache to USB",
                             "Copy compiled DXIL shader cache to your game folder for reuse",
                             !precompiling, false});
        items.push_back(Item{Action::kSyncCacheFromUsb, "Import Shader Cache from USB",
                             "Import a verified DXIL shader cache from your game folder",
                             !precompiling, false});
        items.push_back(Item{Action::kBackupSavesToUsb, "Backup Saves & Logs to USB",
                             "Copy savedata, settings, and diagnostic logs to bbxbox_backups",
                             !precompiling, false});
        items.push_back(Item{Action::kRestoreSavesFromUsb, "Restore Saves from USB",
                             "Restore savedata from bbxbox_backups into local storage",
                             !precompiling, false});
    }
    items.push_back(Item{Action::kMemorySelfTest, "Run Memory Self-Test",
                         "Verify the guest memory arena contract and write a report",
                         !precompiling, false});
    items.push_back(Item{Action::kQuit, "Quit", "Exit Bloodborne", true, false});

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
