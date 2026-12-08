// SPDX-License-Identifier: GPL-3.0-or-later
#include "harness.h"

#include "xbox/platform/launcher.h"

#include <algorithm>
#include <array>
#include <string>

using namespace bbx::platform;

namespace {

DumpLayout ReadyLayout(LayoutKind kind = LayoutKind::kMerged) {
    DumpLayout layout;
    layout.kind = kind;
    layout.base_path = "E:\\dumps\\Bloodborne";
    layout.base.app_ver = kind == LayoutKind::kBaseOnly ? "01.00" : "01.09";
    layout.base.app_type = "gp";
    layout.base.title_id = "CUSA03173";
    if (kind == LayoutKind::kSplit) {
        layout.patch_path = "E:\\dumps\\Bloodborne-patch";
        layout.patch.app_ver = "01.09";
        layout.patch.app_type = "patch";
        layout.patch.title_id = "CUSA03173";
        layout.effective_ver = "01.09";
    } else {
        layout.effective_ver = layout.base.app_ver;
    }
    return layout;
}

bool Has(const LauncherModel& model, Action action) {
    return std::any_of(model.items.begin(), model.items.end(),
                       [action](const Item& item) { return item.action == action; });
}

}  // namespace

TEST(MenuForAMergedDumpIsStartAndPrecompile) {
    LauncherModel model;
    model.layout = ReadyLayout();
    model.Rebuild();
    CHECK(Has(model, Action::kStartGame));
    CHECK(Has(model, Action::kPrecompile));
    CHECK(Has(model, Action::kPickDump));
    CHECK(Has(model, Action::kPickPatch));  // no update yet: offer to add one
    CHECK(!Has(model, Action::kContinueUnpatched));
    CHECK(model.Current() != nullptr);
    CHECK(model.Current()->enabled);
    CHECK(model.Activate() == Action::kStartGame);
}

TEST(BaseOnlySwapsStartForContinueAnyway) {
    LauncherModel model;
    model.layout = ReadyLayout(LayoutKind::kBaseOnly);
    model.Rebuild();
    CHECK(!Has(model, Action::kStartGame));
    CHECK(!Has(model, Action::kPrecompile));
    CHECK(Has(model, Action::kContinueUnpatched));
    bool dangerous = false;
    for (const Item& item : model.items) {
        if (item.action == Action::kContinueUnpatched) dangerous = item.dangerous;
    }
    CHECK(dangerous);
    CHECK(model.Activate() == Action::kContinueUnpatched);
}

TEST(SplitOffersTheToggle) {
    LauncherModel model;
    model.layout = ReadyLayout(LayoutKind::kSplit);
    model.Rebuild();
    CHECK(Has(model, Action::kTogglePatch));
    CHECK(!Has(model, Action::kPickPatch));
}

TEST(PrecompilingDisablesStartButKeepsQuitUsable) {
    LauncherModel model;
    model.layout = ReadyLayout();
    model.precompiling = true;
    model.Rebuild();
    for (const Item& item : model.items) {
        if (item.action == Action::kStartGame || item.action == Action::kPrecompile) {
            CHECK(!item.enabled);
        }
        if (item.action == Action::kQuit) CHECK(item.enabled);
    }
    // The selection never rests on a disabled item.
    CHECK(model.Current() != nullptr);
    CHECK(model.Current()->enabled);
}

TEST(NavigationWrapsAndSkipsDisabled) {
    LauncherModel model;
    model.layout = ReadyLayout();
    model.Rebuild();
    const std::size_t count = model.items.size();
    CHECK(model.selected == 0);
    model.Move(-1);
    CHECK(model.selected == count - 1);
    model.Move(1);
    CHECK(model.selected == 0);
    CHECK(ActionName(model.Activate()) == std::string("start"));
}

TEST(UsbActionsAppearOnlyWithUsb) {
    LauncherModel model;
    model.layout = ReadyLayout();
    model.has_usb = false;
    model.Rebuild();
    CHECK(!Has(model, Action::kSyncCacheToUsb));
    model.has_usb = true;
    model.Rebuild();
    CHECK(Has(model, Action::kSyncCacheToUsb));
    CHECK(Has(model, Action::kSyncCacheFromUsb));
}

TEST(RebuildKeepsTheSelectionOnTheSameAction) {
    LauncherModel model;
    model.layout = ReadyLayout(LayoutKind::kSplit);
    model.Rebuild();
    while (model.Activate() != Action::kQuit) model.Move(1);
    model.stages = 12;
    model.Rebuild();
    CHECK(model.Activate() == Action::kQuit);
}

TEST(FooterStatesTheEffectiveVersion) {
    LauncherModel model;
    model.layout = ReadyLayout(LayoutKind::kSplit);
    model.cache_current = true;
    model.stages = 3206;
    model.pipelines = 1904;
    model.cache_stamp = "0123456789abcdef";
    model.Rebuild();
    const std::string footer = model.Footer();
    CHECK(footer.find("Effective version: 01.09") != std::string::npos);
    CHECK(footer.find("3206 stages") != std::string::npos);
    CHECK(footer.find("01234567") != std::string::npos);
}

TEST(BaseOnlyFooterWarnsInWords) {
    LauncherModel model;
    model.layout = ReadyLayout(LayoutKind::kBaseOnly);
    model.Rebuild();
    const std::string footer = model.Footer();
    CHECK(footer.find("01.09 is required") != std::string::npos);
    CHECK(footer.find("never modified") != std::string::npos);
}

// --- the <dump>\mods overlay ------------------------------------------------
// The Arabic localisation for CUSA03173 v1.09 is loose files in `msg/`, `font/`
// and `menu/` plus a patched `eboot.bin`: exactly what the two switches are for.

TEST(NoModsFolderNoModsItems) {
    LauncherModel model;
    model.layout = ReadyLayout();
    model.mods_present = false;
    model.Rebuild();
    CHECK(!Has(model, Action::kToggleMods));
    // Modded eboots are allowed by default and hidden from the settings menu.
    CHECK(model.modded_eboot_ok);
}

TEST(ModsFolderAddsTheOverlaySwitchOnByDefault) {
    LauncherModel model;
    model.layout = ReadyLayout();
    model.mods_present = true;
    model.mods_enabled = true;
    model.Rebuild();
    CHECK(Has(model, Action::kToggleMods));
    bool on = false;
    for (const Item& item : model.items) {
        if (item.action == Action::kToggleMods) on = item.label.find("on") != std::string::npos;
    }
    CHECK(on);
    CHECK(model.modded_eboot_ok);
}

TEST(OverlayOffKeepsModdedEbootEnabledByDefault) {
    LauncherModel model;
    model.layout = ReadyLayout();
    model.mods_present = true;
    model.mods_enabled = false;
    model.Rebuild();
    CHECK(Has(model, Action::kToggleMods));
    CHECK(model.modded_eboot_ok);
}

TEST(VideoTogglesUsbSaveActionsAndStatusBanner) {
    LauncherModel model;
    model.layout = ReadyLayout();
    model.has_usb = true;
    model.fps_cap = 60;
    model.vsync = false;
    model.sharp_upscale = true;
    model.perf_hud = true;
    model.status_banner = "Backed up 2 save file(s) and 3 log(s) to USB";
    model.Rebuild();

    CHECK(Has(model, Action::kToggleFpsCap));
    CHECK(Has(model, Action::kToggleVsync));
    CHECK(Has(model, Action::kToggleSharpUpscale));
    CHECK(Has(model, Action::kTogglePerfHud));
    CHECK(Has(model, Action::kBackupSavesToUsb));
    CHECK(Has(model, Action::kRestoreSavesFromUsb));

    CHECK_EQ(std::string(ActionName(Action::kToggleFpsCap)), std::string("toggle-fps-cap"));
    CHECK_EQ(std::string(ActionName(Action::kBackupSavesToUsb)), std::string("backup-saves-to-usb"));
    CHECK_EQ(std::string(ActionName(Action::kRestoreSavesFromUsb)), std::string("restore-saves-from-usb"));

    const std::string footer = model.Footer();
    CHECK(footer.find("Backed up 2 save file(s)") != std::string::npos);
}

TEST(GameplayEnhancementsDeadzoneAutoBackupAndHunterName) {
    LauncherModel model;
    model.layout = ReadyLayout();
    model.has_usb = true;
    model.skip_logos = true;
    model.enhancements = false;
    model.stick_deadzone_percent = 15;
    model.auto_backup_saves = true;
    model.hunter_name = "Gehrman";
    model.Rebuild();

    CHECK(Has(model, Action::kToggleSkipLogos));
    CHECK(Has(model, Action::kToggleEnhancements));
    CHECK(Has(model, Action::kCycleDeadzone));
    CHECK(Has(model, Action::kToggleAutoBackup));

    CHECK_EQ(std::string(ActionName(Action::kToggleSkipLogos)), std::string("toggle-skip-logos"));
    CHECK_EQ(std::string(ActionName(Action::kToggleEnhancements)), std::string("toggle-enhancements"));
    CHECK_EQ(std::string(ActionName(Action::kCycleDeadzone)), std::string("cycle-deadzone"));
    CHECK_EQ(std::string(ActionName(Action::kToggleAutoBackup)), std::string("toggle-auto-backup"));

    bool found_dz = false;
    bool found_enh_off = false;
    for (const Item& item : model.items) {
        if (item.action == Action::kCycleDeadzone) {
            found_dz = item.label.find("15%") != std::string::npos;
        }
        if (item.action == Action::kToggleEnhancements) {
            found_enh_off = item.label.find("off") != std::string::npos;
        }
    }
    CHECK(found_dz);
    CHECK(found_enh_off);

    const std::string footer = model.Footer();
    CHECK(footer.find("Hunter: Gehrman") != std::string::npos);
    CHECK(LauncherTabForAction(Action::kEditHunterName) == LauncherTab::kGameplay);
}

TEST(SevenLauncherTabsExposeSettingsAndDiagnosticsByCategory) {
    LauncherModel model;
    model.layout = ReadyLayout();
    model.has_usb = true;
    model.mods_present = true;
    model.Rebuild();

    CHECK_EQ(kLauncherTabCount, 7);
    CHECK(std::string(LauncherTabName(LauncherTab::kPlay)) == "Play");
    CHECK(std::string(LauncherTabName(LauncherTab::kDisplay)) == "Display & Performance");
    CHECK(std::string(LauncherTabName(LauncherTab::kInput)) == "Audio & Input");
    CHECK(std::string(LauncherTabName(LauncherTab::kGameplay)) == "Bloodborne QoL");
    CHECK(std::string(LauncherTabName(LauncherTab::kStability)) == "Xbox Stability & Resource Caps");
    CHECK(std::string(LauncherTabName(LauncherTab::kStorage)) == "Storage & Logs");
    CHECK(std::string(LauncherTabName(LauncherTab::kDebug)) == "Debug");

    std::array<bool, kLauncherTabCount> seen{};
    for (const Item& item : model.items) {
        const auto tab = static_cast<std::size_t>(item.tab);
        CHECK(tab < seen.size());
        if (tab < seen.size()) seen[tab] = true;
    }
    for (bool present : seen) CHECK(present);

    CHECK(LauncherTabForAction(Action::kStartGame) == LauncherTab::kPlay);
    CHECK(LauncherTabForAction(Action::kCycleResolution) == LauncherTab::kDisplay);
    CHECK(LauncherTabForAction(Action::kCycleMasterVolume) == LauncherTab::kInput);
    CHECK(LauncherTabForAction(Action::kCycleCameraFov) == LauncherTab::kInput);
    CHECK(LauncherTabForAction(Action::kEditHunterName) == LauncherTab::kGameplay);
    CHECK(LauncherTabForAction(Action::kToggleSkipLogos) == LauncherTab::kGameplay);
    CHECK(LauncherTabForAction(Action::kResetSafeSeriesSDefaults) == LauncherTab::kStability);
    CHECK(LauncherTabForAction(Action::kBackupSavesToUsb) == LauncherTab::kStorage);
    CHECK(LauncherTabForAction(Action::kFlushLogs) == LauncherTab::kDebug);

    CHECK(Has(model, Action::kCycleMasterVolume));
    CHECK(Has(model, Action::kCycleCameraSensitivity));
    CHECK(Has(model, Action::kCycleCameraFov));
    CHECK(Has(model, Action::kCycleCameraDistance));
    CHECK(Has(model, Action::kToggleInvertCameraX));
    CHECK(Has(model, Action::kToggleInvertCameraY));
    CHECK(Has(model, Action::kEditHunterName));
    CHECK(Has(model, Action::kToggleTelemetry));
    CHECK(Has(model, Action::kToggleVerboseLogging));
    CHECK(Has(model, Action::kToggleSafeModeNextBoot));
    CHECK(Has(model, Action::kFlushLogs));
    CHECK(Has(model, Action::kExportDiagnostics));

    CHECK(model.SelectTab(LauncherTab::kInput));
    CHECK(model.Current() != nullptr);
    CHECK(model.Current()->tab == LauncherTab::kInput);
    model.MoveInTab(LauncherTab::kInput, 1);
    CHECK(model.Current() != nullptr);
    CHECK(model.Current()->tab == LauncherTab::kInput);
    model.MoveInTab(LauncherTab::kInput, -1);
    CHECK(model.Current() != nullptr);
    CHECK(model.Current()->tab == LauncherTab::kInput);
    CHECK(!model.SelectTab(static_cast<LauncherTab>(255)));
}

TEST(StabilityPageReportsActiveCapsAndSafeSeriesReset) {
    LauncherModel model;
    model.layout = ReadyLayout();
    model.reserve_os_cores = 3;
    model.guest_max_cores = 8;
    model.max_cp_backlog = 4;
    model.max_present_ms_abort = 2200;
    model.Rebuild();

    bool reserve = false;
    bool guest = false;
    bool backlog = false;
    bool present = false;
    bool reset = false;
    for (const Item& item : model.items) {
        if (item.tab != LauncherTab::kStability) continue;
        reserve = reserve || item.label == "reserve_os_cores: 3";
        guest = guest || item.label == "guest_max_cores: 8";
        backlog = backlog || item.label == "max_cp_backlog: 4";
        present = present || item.label == "max_present_ms_abort: 2200 ms";
        if (item.action == Action::kResetSafeSeriesSDefaults) {
            reset = item.enabled && item.hint.find("CPU/queue/present caps") != std::string::npos;
        }
    }
    CHECK(reserve);
    CHECK(guest);
    CHECK(backlog);
    CHECK(present);
    CHECK(reset);
}

TEST(StorageTabKeepsTheBuiltInXboxFolderPicker) {
    LauncherModel model;
    model.layout = ReadyLayout();
    model.Rebuild();
    const auto picker = std::find_if(model.items.begin(), model.items.end(), [](const Item& item) {
        return item.action == Action::kPickDump;
    });
    CHECK(picker != model.items.end());
    if (picker != model.items.end()) {
        CHECK(picker->tab == LauncherTab::kStorage);
        CHECK(picker->hint.find("built-in Xbox system folder picker") != std::string::npos);
    }
}

TEST(PerformanceResolutionAndShadowControls) {
    LauncherModel model;
    model.layout = ReadyLayout();
    model.render_res_mode = 2;       // 720p
    model.performance_mode = true;
    model.shadow_resolution = 0;     // Lowest
    model.Rebuild();

    CHECK(Has(model, Action::kCycleResolution));
    CHECK(Has(model, Action::kTogglePerformanceMode));
    CHECK(Has(model, Action::kCycleShadowRes));

    CHECK_EQ(std::string(ActionName(Action::kCycleResolution)), std::string("cycle-resolution"));
    CHECK_EQ(std::string(ActionName(Action::kTogglePerformanceMode)),
             std::string("toggle-performance-mode"));
    CHECK_EQ(std::string(ActionName(Action::kCycleShadowRes)), std::string("cycle-shadow-res"));

    bool found_720p = false;
    bool found_perf_on = false;
    bool found_lowest = false;
    for (const Item& item : model.items) {
        if (item.action == Action::kCycleResolution) {
            found_720p = item.label.find("720p") != std::string::npos;
        }
        if (item.action == Action::kTogglePerformanceMode) {
            found_perf_on = item.label.find("on") != std::string::npos;
        }
        if (item.action == Action::kCycleShadowRes) {
            found_lowest = item.label.find("Lowest") != std::string::npos;
        }
    }
    CHECK(found_720p);
    CHECK(found_perf_on);
    CHECK(found_lowest);

    model.render_res_mode = 3;       // 540p
    model.Rebuild();
    bool found_540p = false;
    for (const Item& item : model.items) {
        if (item.action == Action::kCycleResolution) {
            found_540p = item.label.find("540p") != std::string::npos;
        }
    }
    CHECK(found_540p);
}
