// SPDX-License-Identifier: GPL-3.0-or-later
#include "host/d3d12/bbx_cache.h"

#include "host/d3d12/bbx_common.h"

#include <algorithm>
#include <cstring>

namespace bbx::d3d12 {
namespace {

constexpr std::size_t kHeaderSize = 64;
constexpr std::size_t kEntrySize = 48;

void PutU8(std::vector<std::uint8_t>& out, std::uint8_t v) { out.push_back(v); }

void PutU16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v));
    out.push_back(static_cast<std::uint8_t>(v >> 8));
}

void PutU32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

void PutU64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

std::uint8_t GetU8(std::span<const std::uint8_t> bytes, std::size_t at) {
    return at < bytes.size() ? bytes[at] : 0;
}

std::uint32_t GetU32(std::span<const std::uint8_t> bytes, std::size_t at) {
    if (at + 4 > bytes.size()) return 0;
    std::uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(bytes[at + i]) << (8 * i);
    return v;
}

std::uint64_t GetU64(std::span<const std::uint8_t> bytes, std::size_t at) {
    if (at + 8 > bytes.size()) return 0;
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(bytes[at + i]) << (8 * i);
    return v;
}

void PutStamp(std::vector<std::uint8_t>& out, const StampDigest& digest) {
    out.insert(out.end(), digest.begin(), digest.end());
}

}  // namespace

std::string CacheStamp::Serialize() const {
    std::string out;
    const auto add = [&out](std::string_view key, const std::string& value) {
        out += key;
        out += '=';
        out += value;
        out += '\n';
    };
    add("translator", translator);
    add("dxil_target", dxil_target);
    add("hlsl_emitter", hlsl_emitter);
    add("dxc", dxc_version);
    add("dxil", dxil_version);
    add("root_signature", root_signature);
    add("bindless", bindless);
    add("feature_level", feature_level);
    add("pso_library", pso_library);
    return out;
}

CacheStamp CacheStamp::Parse(std::string_view text) {
    CacheStamp stamp;
    while (!text.empty()) {
        const std::size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view key = line.substr(0, eq);
        const std::string_view value = line.substr(eq + 1);
        if (key == "translator") stamp.translator = value;
        else if (key == "dxil_target") stamp.dxil_target = value;
        else if (key == "hlsl_emitter") stamp.hlsl_emitter = value;
        else if (key == "dxc") stamp.dxc_version = value;
        else if (key == "dxil") stamp.dxil_version = value;
        else if (key == "root_signature") stamp.root_signature = value;
        else if (key == "bindless") stamp.bindless = value;
        else if (key == "feature_level") stamp.feature_level = value;
        else if (key == "pso_library") stamp.pso_library = value;
    }
    return stamp;
}

StampDigest CacheStamp::Digest() const {
    const std::string text = Serialize();
    const std::uint64_t a = Fnv1a64(text);
    const std::uint64_t b = Mix64(a ^ 0x9e3779b97f4a7c15ull);
    StampDigest digest{};
    std::memcpy(digest.data(), &a, 8);
    std::memcpy(digest.data() + 8, &b, 8);
    return digest;
}

const char* CacheStatusName(CacheStatus status) {
    switch (status) {
    case CacheStatus::kOk: return "ok";
    case CacheStatus::kMissing: return "missing";
    case CacheStatus::kNotACache: return "not a cache file";
    case CacheStatus::kStampMismatch: return "built by another translator/compiler/device";
    case CacheStatus::kCorrupt: return "corrupt";
    case CacheStatus::kTooNew: return "newer format";
    }
    return "?";
}

std::vector<std::uint8_t> SerializeCache(const CacheStamp& stamp,
                                         std::span<const CacheEntry> entries,
                                         std::span<const std::uint8_t> blobs) {
    std::vector<std::uint8_t> dir;
    dir.reserve(entries.size() * kEntrySize);
    for (const CacheEntry& e : entries) {
        PutU64(dir, e.key);
        PutU64(dir, e.program_hash);
        PutU64(dir, e.bytecode_hash);
        PutU32(dir, e.offset);
        PutU32(dir, e.size);
        PutU32(dir, e.raw_size);
        PutU8(dir, static_cast<std::uint8_t>(e.stage));
        PutU8(dir, e.fallback ? 1u : 0u);
        PutU16(dir, 0);
        PutU64(dir, e.last_used);
    }
    const std::uint32_t crc = Crc32(dir);

    std::vector<std::uint8_t> out;
    out.reserve(kHeaderSize + dir.size() + blobs.size());
    // memcpy rather than insert: GCC 12's -Wstringop-overflow mis-reads the
    // char -> uint8_t widening insert as an 8-byte write into a 7-byte object.
    const std::size_t magic_at = out.size();
    out.resize(magic_at + sizeof(kCacheMagic));
    std::memcpy(out.data() + magic_at, kCacheMagic, sizeof(kCacheMagic));
    PutU32(out, kCacheVersion);
    PutU32(out, static_cast<std::uint32_t>(kEntrySize));
    PutU64(out, static_cast<std::uint64_t>(entries.size()));
    PutStamp(out, stamp.Digest());
    PutU32(out, crc);
    PutU32(out, 0);  // flags
    PutU64(out, static_cast<std::uint64_t>(blobs.size()));
    PutU64(out, 0);  // reserved
    out.insert(out.end(), dir.begin(), dir.end());
    out.insert(out.end(), blobs.begin(), blobs.end());
    return out;
}

ParseResult ParseCache(std::span<const std::uint8_t> bytes, const CacheStamp& expected) {
    ParseResult result;
    if (bytes.empty()) {
        result.status = CacheStatus::kMissing;
        return result;
    }
    if (bytes.size() < kHeaderSize || std::memcmp(bytes.data(), kCacheMagic, 8) != 0) {
        result.status = CacheStatus::kNotACache;
        result.detail = "header too small or magic differs";
        return result;
    }
    const std::uint32_t version = GetU32(bytes, 8);
    if (version > kCacheVersion) {
        result.status = CacheStatus::kTooNew;
        result.detail = "version " + std::to_string(version);
        return result;
    }
    const std::uint32_t entry_size = GetU32(bytes, 12);
    if (version != kCacheVersion || entry_size != kEntrySize) {
        result.status = CacheStatus::kNotACache;
        result.detail = "entry size " + std::to_string(entry_size);
        return result;
    }
    const std::uint64_t count = GetU64(bytes, 16);
    StampDigest digest{};
    std::memcpy(digest.data(), bytes.data() + 24, digest.size());
    if (digest != expected.Digest()) {
        result.status = CacheStatus::kStampMismatch;
        result.detail = "stamp differs from this build's";
        return result;
    }
    const std::uint32_t stored_crc = GetU32(bytes, 40);
    const std::uint64_t blob_size = GetU64(bytes, 48);

    // Count * entry size, checked against the file rather than trusted.
    if (count > (bytes.size() - kHeaderSize) / kEntrySize) {
        result.status = CacheStatus::kCorrupt;
        result.detail = "entry count out of bounds";
        return result;
    }
    const std::size_t dir_bytes = static_cast<std::size_t>(count) * kEntrySize;
    if (kHeaderSize + dir_bytes + blob_size != bytes.size()) {
        result.status = CacheStatus::kCorrupt;
        result.detail = "size does not match the directory and blob region";
        return result;
    }
    const std::span<const std::uint8_t> dir = bytes.subspan(kHeaderSize, dir_bytes);
    if (Crc32(dir) != stored_crc) {
        result.status = CacheStatus::kCorrupt;
        result.detail = "directory CRC mismatch";
        return result;
    }
    result.crc = stored_crc;

    const std::span<const std::uint8_t> blob_region =
        bytes.subspan(kHeaderSize + dir_bytes, static_cast<std::size_t>(blob_size));
    result.entries.reserve(static_cast<std::size_t>(count));
    std::uint64_t previous_key = 0;
    for (std::uint64_t i = 0; i < count; ++i) {
        const std::size_t at = static_cast<std::size_t>(i) * kEntrySize;
        CacheEntry e;
        e.key = GetU64(dir, at + 0);
        e.program_hash = GetU64(dir, at + 8);
        e.bytecode_hash = GetU64(dir, at + 16);
        e.offset = GetU32(dir, at + 24);
        e.size = GetU32(dir, at + 28);
        e.raw_size = GetU32(dir, at + 32);
        e.stage = static_cast<Stage>(GetU8(dir, at + 36));
        e.fallback = GetU8(dir, at + 37) != 0;
        e.last_used = GetU64(dir, at + 40);
        if (static_cast<std::uint32_t>(e.stage) > static_cast<std::uint32_t>(Stage::kDomain)) {
            result.status = CacheStatus::kCorrupt;
            result.detail = "entry " + std::to_string(i) + " has an unknown stage";
            return result;
        }
        if (e.size == 0 || static_cast<std::uint64_t>(e.offset) + e.size > blob_size) {
            result.status = CacheStatus::kCorrupt;
            result.detail = "entry " + std::to_string(i) + " has an out-of-range blob";
            return result;
        }
        if (i > 0 && e.key <= previous_key) {
            result.status = CacheStatus::kCorrupt;
            result.detail = "entries are not sorted and unique";
            return result;
        }
        previous_key = e.key;
        result.entries.push_back(e);
    }
    result.blobs.assign(blob_region.begin(), blob_region.end());
    result.status = CacheStatus::kOk;
    return result;
}

std::vector<std::uint8_t> CanonicalPsoBytes(const PsoKeyInput& input) {
    std::vector<std::uint8_t> out;
    out.reserve(128);
    PutU64(out, input.vs);
    PutU64(out, input.ps);
    PutU64(out, input.gs);
    PutU64(out, input.hs);
    PutU64(out, input.ds);
    PutU64(out, input.input_layout);
    PutU8(out, input.rtv_count);
    for (std::uint32_t i = 0; i < 8; ++i) PutU32(out, input.rtv_formats[i]);
    PutU32(out, input.dsv_format);
    PutU32(out, input.sample_count);
    PutU32(out, input.blend);
    PutU32(out, input.depth_stencil);
    PutU32(out, input.rasterizer);
    PutU32(out, input.root_signature);
    PutU32(out, input.bindless);
    PutU32(out, input.feature_level);
    PutU32(out, input.pso_library);
    PutU32(out, input.topology);
    return out;
}

PsoKey MakePsoKey(const PsoKeyInput& input) {
    const std::vector<std::uint8_t> bytes = CanonicalPsoBytes(input);
    const std::span<const std::uint8_t> span(bytes.data(), bytes.size());
    PsoKey key;
    key.lo = Fnv1a64(span);
    key.hi = Mix64(key.lo ^ Fnv1a64(span, 0x84222325cbf29ce4ull));
    return key;
}

std::uint32_t Crc32(std::span<const std::uint8_t> bytes) {
    std::uint32_t crc = 0xffffffffu;
    for (const std::uint8_t b : bytes) {
        crc ^= b;
        for (int bit = 0; bit < 8; ++bit) {
            const std::uint32_t mask = 0u - (crc & 1u);
            crc = (crc >> 1) ^ (0xedb88320u & mask);
        }
    }
    return ~crc;
}

CacheStamp ExpectedConsoleStamp(const CacheStamp& recorded) {
    CacheStamp s;
    // Whoever ran the bake: the translator fingerprint is a property of the
    // sources, and the two compiler versions are the bake's own.
    s.translator = recorded.translator;
    s.dxc_version = recorded.dxc_version;
    s.dxil_version = recorded.dxil_version;
    // This build's: a cache for another target, another bind mode or another
    // emitter is not invalid, it is simply not this build's, and binding its
    // DXIL into a pipeline built for this root signature would be a crash at
    // the first draw rather than a slow frame.
    s.dxil_target = kConsoleDxilTarget;
    s.hlsl_emitter = kConsoleHlslEmitter;
    s.root_signature = kConsoleRootSignature;
    s.bindless = kConsoleBindless;
    s.feature_level = kConsoleFeatureLevel;
    s.pso_library = kConsolePsoLibrary;
    return s;
}

std::vector<std::vector<std::string>> CacheImportSubdirs() {
    // Ordered as the import probes them. The root first because a round trip
    // through the launcher's own export must keep working exactly as it did; the
    // rest are the layouts a manual backup of `LocalState\data` produces.
    return {
        {},                              // the root itself
        {"data"},                        // the baked folder, copied whole
        {"bbxbox_cache"},                // what this port's docs call it
        {"bbxbox", "cache"},             // <root>\bbxbox\cache\<serial>
        {"cache"},
        {"bbxbox_backups"},
        {"bbxbox_backups", "data"},
        {"bbxbox", "cache", "data"},
        {"data", "bbxbox"},
    };
}

std::vector<std::vector<std::string>> CacheImportParentDirs() {
    return {{"bbxbox", "cache"}, {"cache"}, {"bbxbox_cache"}};
}

namespace {

bool IsPathSep(char ch) { return ch == '\\' || ch == '/'; }

char AsciiLower(char ch) {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

bool HasDrivePrefix(const std::string& path) {
    return path.size() >= 2 &&
           ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) &&
           path[1] == ':';
}

bool IsDriveRoot(const std::string& path) {
    if (!HasDrivePrefix(path)) return false;
    return path.size() == 2 || (path.size() == 3 && IsPathSep(path[2]));
}

bool IsSystemDrive(const std::string& path) {
    if (!HasDrivePrefix(path)) return false;
    const char drive = AsciiLower(path[0]);
    return drive == 'c' || drive == 'q';
}

std::string TrimTrailingSeps(std::string path) {
    while (path.size() > 1 && IsPathSep(path.back())) {
        if (HasDrivePrefix(path) && path.size() == 3) {
            break;  // keep `E:\`
        }
        path.pop_back();
    }
    if (HasDrivePrefix(path) && path.size() == 2) {
        path.push_back('\\');
    }
    return path;
}

std::string CanonicalKey(const std::string& path) {
    std::string trimmed = TrimTrailingSeps(path);
    std::string key;
    key.reserve(trimmed.size());
    for (char ch : trimmed) {
        key.push_back(ch == '/' ? '\\' : AsciiLower(ch));
    }
    return key;
}

bool IsProtectedAncestor(const std::string& path) {
    const std::string key = CanonicalKey(path);
    if (key.empty() || key == "\\") return true;
    if (IsDriveRoot(key) && IsSystemDrive(key)) return true;
    auto ends_with = [&key](const char* suffix) {
        const std::size_t n = std::strlen(suffix);
        return key.size() >= n && key.compare(key.size() - n, n, suffix) == 0;
    };
    if (ends_with("\\users") || ends_with("\\appdata") || ends_with("\\appdata\\local") ||
        ends_with("\\packages") || ends_with("\\windows") || ends_with("\\data")) {
        return true;
    }
    if (IsSystemDrive(key) && key.find("\\localstate") != std::string::npos) {
        // Inside an AppContainer profile: never climb above `LocalState`.
        return false;
    }
    if (IsSystemDrive(key) && (key.find("\\users\\") != std::string::npos ||
                               key.find("\\data\\users") != std::string::npos)) {
        return true;
    }
    return false;
}

bool IsLocalStateDir(const std::string& path) {
    const std::string key = CanonicalKey(path);
    const char* suffix = "\\localstate";
    const std::size_t n = std::strlen(suffix);
    return key.size() >= n && key.compare(key.size() - n, n, suffix) == 0;
}

std::string ParentDir(const std::string& path) {
    const std::string trimmed = TrimTrailingSeps(path);
    if (trimmed.empty() || trimmed == "/" || trimmed == "\\" || IsDriveRoot(trimmed)) {
        return {};
    }
    if (IsLocalStateDir(trimmed)) {
        return {};  // never climb above the package's LocalState sandbox
    }
    const std::size_t pos = trimmed.find_last_of("\\/");
    if (pos == std::string::npos) return {};
    if (pos == 0) return {};  // don't climb to POSIX root `/`
    if (HasDrivePrefix(trimmed) && pos == 2) {
        if (IsSystemDrive(trimmed)) return {};
        return trimmed.substr(0, 3);
    }
    std::string parent = trimmed.substr(0, pos);
    if (IsProtectedAncestor(parent)) return {};
    return TrimTrailingSeps(parent);
}

std::string DriveRootOf(const std::string& path) {
    if (!HasDrivePrefix(path) || IsSystemDrive(path)) return {};
    std::string root;
    root.push_back(path[0]);
    root.push_back(':');
    root.push_back('\\');
    return root;
}

}  // namespace

std::vector<std::string> BuildCacheImportRoots(const std::string& selected_dump,
                                               const std::string& patch_dir,
                                               const std::vector<std::string>& extra_roots) {
    std::vector<std::string> out;
    std::vector<std::string> seen;
    auto push = [&](const std::string& raw) {
        if (raw.empty()) return;
        std::string norm = TrimTrailingSeps(raw);
        const std::string key = CanonicalKey(norm);
        if (key.empty()) return;
        for (const std::string& existing : seen) {
            if (existing == key) return;
        }
        seen.push_back(key);
        out.push_back(std::move(norm));
    };

    auto push_with_ancestors = [&](const std::string& raw, int max_levels) {
        if (raw.empty()) return;
        std::string cur = TrimTrailingSeps(raw);
        push(cur);
        for (int i = 0; i < max_levels; ++i) {
            cur = ParentDir(cur);
            if (cur.empty()) break;
            push(cur);
        }
    };

    // Priority 1: the user's selected dump directory, its parent (e.g.
    // `E:\XStation\CUSA00900`), and its grandparent (e.g. `E:\XStation`).
    push_with_ancestors(selected_dump, 2);
    // Priority 2: explicit patch directory (when base and patch live apart) + parent.
    push_with_ancestors(patch_dir, 2);
    // Priority 3: caller-supplied extra roots (saved ini dump.path, resolved
    // FutureAccessList tokens, discovered dumps, CandidateDumpRoots()) + parents.
    for (const std::string& extra : extra_roots) {
        push_with_ancestors(extra, 2);
    }
    // Priority 4: removable volume roots of the selected dump / patch (e.g. `E:\`).
    push(DriveRootOf(selected_dump));
    push(DriveRootOf(patch_dir));
    return out;
}

}  // namespace bbx::d3d12
