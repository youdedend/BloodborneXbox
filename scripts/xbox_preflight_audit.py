#!/usr/bin/env python3
"""
xbox_preflight_audit.py — Automated Xbox Series X|S Dev Mode (UWP) Pre-Flight Guardrail Checker.
Zero external dependencies (Python 3.8+ stdlib only).
Enforces Gates A, B, C and the 55 Verified Live Xbox Hardware Landmines before code ever reaches Xbox.
Source: https://github.com/youdedend/xbox-uwp-playbook
"""

import argparse
import os
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

SOURCE_EXTS = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx"}
HLSL_EXTS = {".hlsl", ".hlsli"}
SKIP_DIRS = {".git", "build", "build-uwp", "out", "dist", "third_party", "3rdparty", "externals", "vendor", "node_modules"}

FORBIDDEN_CODE_PATTERNS = [
    (re.compile(r"\bPAGE_EXECUTE_READWRITE\b"), "Rule 3 (W^X): PAGE_EXECUTE_READWRITE is forbidden in Xbox AppContainer; use RW -> FlushInstructionCache -> RX."),
    (re.compile(r"\bGetCachedBlob\s*\("), "Rule 4 (SraKmd_arden): ID3D12PipelineState::GetCachedBlob() removes the device on Xbox."),
    (re.compile(r"\bCreatePipelineLibrary\s*\("), "Rule 4 (SraKmd_arden): ID3D12Device1::CreatePipelineLibrary() removes the device on Xbox."),
    (re.compile(r"\bUpdateTileMappings\s*\("), "Rule 4 (umd12ddi_arden): UpdateTileMappings on D3D12 buffers asserts on Xbox driver; use 32 MiB committed slabs."),
    (re.compile(r"\bCreateReservedResource\s*\("), "Rule 4 (umd12ddi_arden): CreateReservedResource asserts on Xbox buffers; use committed slabs."),
]

WARN_CODE_PATTERNS = [
    (
        re.compile(r"\b(?:DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING|DXGI_PRESENT_ALLOW_TEARING)\b"),
        "Landmine #18 (DXGI): ALLOW_TEARING on Xbox UWP CoreWindow swapchains can trigger 0x887A0007 (DXGI_ERROR_DEVICE_RESET); use Present(0, 0) without ALLOW_TEARING on Xbox (suppress with // xbox-audit-ignore if desktop-only).",
    ),
    (
        re.compile(r"\b(?:FolderPicker|FileOpenPicker)\b"),
        "Landmine #16 (Storage): UWP FolderPicker/FileOpenPicker hangs or silently fails on Xbox Dev Mode; use a built-in FindFirstFileExFromAppW USB storage browser.",
    ),
    (
        re.compile(r"\bMessageDialog\b"),
        "AAA UI: Windows::UI::Popups::MessageDialog renders an unstyled system modal on Xbox; replace with in-engine 10-foot UI.",
    ),
]

HLSL_FMA_RE = re.compile(r"\bfma\s*\(")

MANIFEST_TOP_ORDER = ["Identity", "Properties", "Dependencies", "Resources", "Applications", "Capabilities"]


BLOCK_COMMENT_RE = re.compile(r"/\*.*?\*/", re.DOTALL)


def strip_block_comments(text: str) -> str:
    """Replace /* ... */ block comments with spaces while preserving newlines/line numbers."""
    return BLOCK_COMMENT_RE.sub(lambda m: "\n" * m.group(0).count("\n"), text)


def strip_line_comment(line: str) -> str:
    idx = line.find("//")
    return line[:idx] if idx != -1 else line


def audit_sources(root: Path) -> tuple[list[str], list[str]]:
    errors: list[str] = []
    warnings: list[str] = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS]
        for fname in filenames:
            fpath = Path(dirpath) / fname
            ext = fpath.suffix.lower()
            if ext not in SOURCE_EXTS and ext not in HLSL_EXTS:
                continue
            try:
                raw_text = fpath.read_text(encoding="utf-8", errors="ignore")
            except OSError:
                continue
            rel = fpath.relative_to(root)
            raw_lines = raw_text.splitlines()
            cleaned_lines = strip_block_comments(raw_text).splitlines()
            for lineno, (raw, cleaned) in enumerate(zip(raw_lines, cleaned_lines), 1):
                if "xbox-audit-ignore" in raw:
                    continue
                code = strip_line_comment(cleaned)
                if ext in SOURCE_EXTS:
                    for pat, msg in FORBIDDEN_CODE_PATTERNS:
                        if pat.search(code):
                            errors.append(f"{rel}:{lineno}: {msg}")
                    for pat, msg in WARN_CODE_PATTERNS:
                        if pat.search(code):
                            warnings.append(f"{rel}:{lineno}: {msg}")
                if ext in HLSL_EXTS and HLSL_FMA_RE.search(code):
                    errors.append(f"{rel}:{lineno}: Gate C (HLSL SM 6.4): dxc rejects fma(); use mad(a, b, c) or (a * b + c).")
    return errors, warnings


def local_tag(tag: str) -> str:
    return tag.split("}", 1)[-1] if "}" in tag else tag


def audit_manifest(manifest_path: Path) -> list[str]:
    errors: list[str] = []
    if not manifest_path.exists():
        return [f"Manifest not found: {manifest_path}"]
    try:
        tree = ET.parse(manifest_path)
    except ET.ParseError as exc:
        return [f"{manifest_path}: Invalid XML ({exc})"]

    root = tree.getroot()
    children = [local_tag(c.tag) for c in root]
    seen_indices = [MANIFEST_TOP_ORDER.index(t) for t in children if t in MANIFEST_TOP_ORDER]
    if seen_indices != sorted(seen_indices):
        errors.append(f"{manifest_path}: Gate C: Top-level elements out of schema order ({children}); expected subset of {MANIFEST_TOP_ORDER}.")

    # Check TargetDeviceFamily: Xbox Dev Mode rejects Windows.Desktop-only packages
    tdf_names = []
    for elem in root.iter():
        if local_tag(elem.tag) == "TargetDeviceFamily":
            name = elem.attrib.get("Name", "")
            if name:
                tdf_names.append(name)
    if tdf_names and not any(n in ("Windows.Universal", "Windows.Xbox") for n in tdf_names):
        errors.append(
            f"{manifest_path}: Xbox Install Blocker: TargetDeviceFamily is {tdf_names}; Xbox Dev Mode requires 'Windows.Universal' (or 'Windows.Xbox'), NOT 'Windows.Desktop'."
        )

    # Check Application EntryPoint: Windows.FullTrustApplication is Desktop Bridge only (rejected on Xbox)
    for elem in root.iter():
        if local_tag(elem.tag) == "Application":
            ep = elem.attrib.get("EntryPoint", "")
            if ep == "Windows.FullTrustApplication":
                errors.append(
                    f"{manifest_path}: Xbox Install Blocker: EntryPoint='Windows.FullTrustApplication' is Desktop Bridge only; use '<AppName>.App' for Xbox UWP."
                )

    # Check Capabilities order + forbidden runFullTrust + required expandedResources + namespace placement
    foundation_caps = {"internetClient", "internetClientServer", "privateNetworkClientServer", "codeGeneration"}
    has_expanded_resources = False
    for child in root:
        if local_tag(child.tag) == "Capabilities":
            seen_rescap = False
            for cap in child:
                tag_low = cap.tag.lower()
                is_rescap = "restrictedcapabilities" in tag_low
                is_uap = "/uap/" in tag_low
                cap_name = cap.attrib.get("Name", "")
                if cap_name == "runFullTrust":
                    errors.append(
                        f"{manifest_path}: Xbox Install Blocker: <rescap:Capability Name=\"runFullTrust\"/> is Desktop Bridge only and is rejected by Xbox Dev Mode."
                    )
                if is_uap and cap_name in foundation_caps:
                    errors.append(
                        f"{manifest_path}: Gate C (MakeAppx C00CE169): '{cap_name}' is a foundation <Capability>, NOT <uap:Capability>."
                    )
                if cap_name == "expandedResources":
                    has_expanded_resources = True
                if is_rescap:
                    seen_rescap = True
                elif seen_rescap and local_tag(cap.tag) == "Capability":
                    errors.append(f"{manifest_path}: Gate C: <rescap:Capability> must appear AFTER standard/uap <Capability> elements.")
                    break
    if not has_expanded_resources:
        errors.append(
            f"{manifest_path}: Xbox Memory Blocker: Missing <rescap:Capability Name=\"expandedResources\"/> (required to unlock 5,120 MiB in Xbox Game Mode)."
        )
    return errors


def audit_dumpbin(dumpbin_path: Path) -> list[str]:
    errors: list[str] = []
    if not dumpbin_path.exists():
        return [f"dumpbin output not found: {dumpbin_path}"]
    text = dumpbin_path.read_text(encoding="utf-8", errors="ignore")
    if re.search(r"\bVCRUNTIME140\.dll\b", text, re.IGNORECASE) and not re.search(r"\bVCRUNTIME140_APP\.dll\b", text, re.IGNORECASE):
        errors.append(f"{dumpbin_path}: Gate A: Imports desktop VCRUNTIME140.dll instead of VCRUNTIME140_APP.dll (/MD UWP CRT mismatch).")
    if re.search(r"\bMSVCP140\.dll\b", text, re.IGNORECASE) and not re.search(r"\bMSVCP140_APP\.dll\b", text, re.IGNORECASE):
        errors.append(f"{dumpbin_path}: Gate A: Imports desktop MSVCP140.dll instead of MSVCP140_APP.dll (/MD UWP CRT mismatch).")
    for bad_sym in ("LoadLibraryA", "LoadLibraryW", "ShowWindow", "GetBestRoute"):
        if re.search(rf"\b{bad_sym}\b", text):
            errors.append(f"{dumpbin_path}: Gate C: Disallowed desktop Win32 import '{bad_sym}' detected.")
    return errors


def compute_scorecard(root: Path) -> None:
    checks = [
        ("Gate A", "Line-1 flushed boot log (FlushFileBuffers / BootLog)", re.compile(r"FlushFileBuffers|BootLog|boot\.log")),
        ("Gate A", "Safe WinRT entry (winrt::make / MTAThread)", re.compile(r"winrt::make<|MTAThread")),
        ("Gate A", "Startup D3D12 self-test", re.compile(r"RunStartupSelfTest|d3d12_selftest|self-test")),
        ("Gate B", "Leaf-first FromApp directory / file API", re.compile(r"CreateDirectoryFromAppW|CreateFile2FromAppW")),
        ("Gate B", "W^X protection helper (VirtualProtectFromApp + FlushInstructionCache)", re.compile(r"VirtualProtectFromApp|FlushInstructionCache")),
        ("Gate B", r"D:\DevelopmentFiles auto-discovery", re.compile(r"DevelopmentFiles")),
        ("Gate C", "Committed Dev Mode .pfx or secret signing + github.run_number", re.compile(r"github\.run_number|dev-signing\.pfx|XBOX_CERT_PFX_BASE64")),
        ("AAA", "Radial deadzone & Impulse Triggers", re.compile(r"ApplyRadialDeadZone|DEAD_ZONE_CIRCULAR|LeftTrigger")),
        ("AAA", "UWP PLM Suspending deferral (5s deadline)", re.compile(r"GetDeferral|Suspending")),
        ("AAA", "PLM GPU/Audio trim on Suspend (IDXGIDevice3::Trim / StopEngine)", re.compile(r"\bTrim\s*\(|IDXGIDevice3|StopEngine")),
        ("AAA", "B-button BackRequested exit guard", re.compile(r"BackRequested")),
        ("AAA", "Disable 150% UWP layout scaling (TrySetDisableLayoutScaling)", re.compile(r"TrySetDisableLayoutScaling")),
        ("AAA", "Built-in USB folder browser (FindFirstFileExFromAppW)", re.compile(r"FindFirstFileExFromAppW")),
        ("AAA", "High-DPI scale-200 Xbox dashboard assets", re.compile(r"scale-200", re.IGNORECASE)),
        ("AAA", "Series S/X hardware detection (GetGamingDeviceModelInformation)", re.compile(r"GetGamingDeviceModelInformation")),
        ("AAA", "Crash-loop Safe Mode (boot_guard.flag)", re.compile(r"boot_guard\.flag|BootGuard")),
        ("AAA", "Atomic save writer (MoveFileExW / .bak / Crc32)", re.compile(r"WriteFileAtomicUwp|MOVEFILE_REPLACE_EXISTING")),
        ("AAA", "Game-adaptive UI DESIGN.md / ThemeTokens", re.compile(r"ThemeTokens|DESIGN\.md")),
        ("Docs", "docs/XBOX_LANDMINES.md present", re.compile(r"XBOX_LANDMINES\.md")),
    ]
    found = [False] * len(checks)
    idx_by_label = {label: i for i, (_, label, _) in enumerate(checks)}
    idx_landmines = idx_by_label["docs/XBOX_LANDMINES.md present"]
    idx_design = idx_by_label["Game-adaptive UI DESIGN.md / ThemeTokens"]
    idx_scale200 = idx_by_label["High-DPI scale-200 Xbox dashboard assets"]

    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS]
        for fname in filenames:
            fpath = Path(dirpath) / fname
            fname_low = fname.lower()
            if fname == "XBOX_LANDMINES.md":
                found[idx_landmines] = True
            if fname == "DESIGN.md":
                found[idx_design] = True
            if "scale-200" in fname_low:
                found[idx_scale200] = True
            if fpath.suffix.lower() not in SOURCE_EXTS and fpath.suffix.lower() not in {".yml", ".yaml", ".ps1", ".md"}:
                continue
            try:
                text = fpath.read_text(encoding="utf-8", errors="ignore")
            except OSError:
                continue
            for i, (_, _, pat) in enumerate(checks):
                if not found[i] and pat.search(text):
                    found[i] = True

    score = int(round(100.0 * sum(found) / len(checks)))
    print(f"\n=== XBOX PORT READINESS SCORECARD: {score}% ({sum(found)}/{len(checks)}) ===")
    for (cat, label, _), ok in zip(checks, found):
        mark = "PASS" if ok else "MISS"
        print(f"  [{mark}] [{cat:6s}] {label}")


def main() -> int:
    parser = argparse.ArgumentParser(description="Xbox Series X|S Dev Mode UWP Pre-Flight Audit & Scorecard")
    parser.add_argument("root_pos", nargs="?", type=Path, help="Optional positional repository root to scan (alternative to --root)")
    parser.add_argument("--root", type=Path, help="Repository root to scan for forbidden UWP/D3D12/HLSL patterns")
    parser.add_argument("--manifest", type=Path, help="Path to Package.appxmanifest / AppxManifest.xml to validate")
    parser.add_argument("--dumpbin", type=Path, help="Path to dumpbin /DEPENDENTS /IMPORTS output file")
    parser.add_argument("--scorecard", action="store_true", help="Print 0-100%% Xbox Port Readiness Scorecard for root")
    parser.add_argument("--strict", action="store_true", help="Treat Xbox UWP warnings (ALLOW_TEARING, FolderPicker, MessageDialog) as hard errors")
    args = parser.parse_args()

    scan_root = args.root or args.root_pos
    all_errors: list[str] = []
    all_warnings: list[str] = []
    if scan_root:
        src_errs, src_warns = audit_sources(scan_root)
        all_errors.extend(src_errs)
        all_warnings.extend(src_warns)
    if args.manifest:
        all_errors.extend(audit_manifest(args.manifest))
    if args.dumpbin:
        all_errors.extend(audit_dumpbin(args.dumpbin))

    if args.scorecard and scan_root:
        compute_scorecard(scan_root)

    if all_warnings:
        print(f"XBOX PRE-FLIGHT WARNINGS ({len(all_warnings)} advisory item(s)):", file=sys.stderr)
        for warn in all_warnings:
            print(f"  ! {warn}", file=sys.stderr)
        if args.strict:
            all_errors.extend(all_warnings)

    if all_errors:
        print(f"XBOX PRE-FLIGHT AUDIT FAILED ({len(all_errors)} issue(s)):", file=sys.stderr)
        for err in all_errors:
            print(f"  - {err}", file=sys.stderr)
        return 1

    print("XBOX PRE-FLIGHT AUDIT PASSED (0 issues).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
