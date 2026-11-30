// SPDX-License-Identifier: GPL-3.0-or-later
// Minimal, zero-dependency 8-bit RGB/RGBA PNG decoder using vendored zlib.
// Used to load the bundled 4K launcher background (Assets\LauncherBackground.png)
// without importing windowscodecs.dll or external image libraries.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include <zlib.h>

namespace bbx::platform {

namespace detail {

inline std::uint32_t ReadBe32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
}

inline std::uint8_t PaethPredictor(int a, int b, int c) {
    const int p = a + b - c;
    const int pa = p > a ? (p - a) : (a - p);
    const int pb = p > b ? (p - b) : (b - p);
    const int pc = p > c ? (p - c) : (c - p);
    if (pa <= pb && pa <= pc) return static_cast<std::uint8_t>(a);
    if (pb <= pc) return static_cast<std::uint8_t>(b);
    return static_cast<std::uint8_t>(c);
}

}  // namespace detail

// Decodes a non-interlaced 8-bit RGB or RGBA PNG into tightly packed R8G8B8A8
// pixels (`width * height * 4` bytes). Returns false on malformed or unsupported PNGs.
inline bool DecodePngRgba(const std::uint8_t* data, std::size_t size,
                          std::vector<std::uint8_t>& rgba_out,
                          std::uint32_t& width_out, std::uint32_t& height_out) {
    rgba_out.clear();
    width_out = 0;
    height_out = 0;

    static constexpr std::uint8_t kSig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    if (data == nullptr || size < 33 || std::memcmp(data, kSig, 8) != 0) {
        return false;
    }

    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint8_t color_type = 0;
    bool have_ihdr = false;
    std::vector<std::uint8_t> idat;

    std::size_t pos = 8;
    while (pos + 12 <= size) {
        const std::uint32_t len = detail::ReadBe32(data + pos);
        const std::uint8_t* type = data + pos + 4;
        pos += 8;
        if (len > size - pos || pos + len + 4 > size) {
            return false;
        }
        const std::uint8_t* chunk = data + pos;
        pos += len + 4;  // skip payload + CRC

        if (std::memcmp(type, "IHDR", 4) == 0) {
            if (len < 13 || have_ihdr) return false;
            width = detail::ReadBe32(chunk);
            height = detail::ReadBe32(chunk + 4);
            const std::uint8_t bit_depth = chunk[8];
            color_type = chunk[9];
            const std::uint8_t compression = chunk[10];
            const std::uint8_t filter = chunk[11];
            const std::uint8_t interlace = chunk[12];
            if (width == 0 || height == 0 || width > 8192u || height > 8192u) return false;
            if (bit_depth != 8u || (color_type != 2u && color_type != 6u)) return false;
            if (compression != 0u || filter != 0u || interlace != 0u) return false;
            have_ihdr = true;
        } else if (std::memcmp(type, "IDAT", 4) == 0) {
            if (!have_ihdr) return false;
            idat.insert(idat.end(), chunk, chunk + len);
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            break;
        }
    }

    if (!have_ihdr || idat.empty()) return false;

    const std::size_t bpp = (color_type == 6u) ? 4u : 3u;
    const std::size_t stride = static_cast<std::size_t>(width) * bpp;
    const std::size_t raw_size = (stride + 1u) * static_cast<std::size_t>(height);
    std::vector<std::uint8_t> raw(raw_size);

    uLongf dest_len = static_cast<uLongf>(raw_size);
    if (::uncompress(raw.data(), &dest_len, idat.data(), static_cast<uLong>(idat.size())) != Z_OK ||
        static_cast<std::size_t>(dest_len) != raw_size) {
        return false;
    }

    std::vector<std::uint8_t> recon(stride * static_cast<std::size_t>(height));
    for (std::uint32_t y = 0; y < height; ++y) {
        const std::uint8_t* src_row = raw.data() + static_cast<std::size_t>(y) * (stride + 1u);
        const std::uint8_t filter_type = src_row[0];
        const std::uint8_t* in = src_row + 1;
        std::uint8_t* out = recon.data() + static_cast<std::size_t>(y) * stride;
        const std::uint8_t* prev = (y > 0) ? (out - stride) : nullptr;

        for (std::size_t x = 0; x < stride; ++x) {
            const int a = (x >= bpp) ? out[x - bpp] : 0;
            const int b = (prev != nullptr) ? prev[x] : 0;
            const int c = (prev != nullptr && x >= bpp) ? prev[x - bpp] : 0;
            int val = in[x];
            switch (filter_type) {
                case 0: break;
                case 1: val = (val + a) & 0xFF; break;
                case 2: val = (val + b) & 0xFF; break;
                case 3: val = (val + ((a + b) >> 1)) & 0xFF; break;
                case 4: val = (val + detail::PaethPredictor(a, b, c)) & 0xFF; break;
                default: return false;
            }
            out[x] = static_cast<std::uint8_t>(val);
        }
    }

    rgba_out.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u);
    if (bpp == 4u) {
        std::memcpy(rgba_out.data(), recon.data(), rgba_out.size());
    } else {
        const std::size_t pixels = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
        for (std::size_t i = 0; i < pixels; ++i) {
            rgba_out[i * 4u + 0u] = recon[i * 3u + 0u];
            rgba_out[i * 4u + 1u] = recon[i * 3u + 1u];
            rgba_out[i * 4u + 2u] = recon[i * 3u + 2u];
            rgba_out[i * 4u + 3u] = 255u;
        }
    }

    width_out = width;
    height_out = height;
    return true;
}

}  // namespace bbx::platform
