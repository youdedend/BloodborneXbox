#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build the six manifest-referenced Bloodborne package images.

The image inputs are checked-in under tools/art/; this script uses only Python's
standard library, so a clean checkout can reproduce every output without Pillow
or a network connection. The photo contains a baked-in title. The generator
removes that title from the approved photo crop, applies the supplied transparent
wordmark, and emits a separate transparent wordmark for the UWP splash screen.

    python3 tools/make-assets.py            # write xbox/Assets/*.png
    python3 tools/make-assets.py --check    # validate sources and package PNGs
"""

from __future__ import annotations

import array
import struct
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ASSETS = ROOT / "xbox" / "Assets"
ART = ROOT / "tools" / "art"
PHOTO_PATH = ART / "bloodborne_photo.png"
LOGO_PATH = ART / "bloodborne_logo.png"

# The manifest's base images plus high-DPI resource-qualified 2x variants.
BASE_IMAGES = [
    ("StoreLogo.png", 50, 50, "square"),
    ("Square44x44Logo.png", 44, 44, "square"),
    ("Square150x150Logo.png", 150, 150, "square"),
    ("Wide310x150Logo.png", 310, 150, "wide"),
    ("LargeTile.png", 310, 310, "square"),
    ("SplashScreen.png", 620, 300, "splash"),
]
SCALE_200_IMAGES = [
    (name[:-4] + ".scale-200.png", width * 2, height * 2, kind)
    for name, width, height, kind in BASE_IMAGES
]
IMAGES = BASE_IMAGES + SCALE_200_IMAGES

# Logo placement follows the already-reviewed photo crops. These coordinates are
# in the 1920x1080 source photo, before each square/wide center crop is applied.
PHOTO_LOGO_CENTER = (960.0, 398.0)
PHOTO_LOGO_WIDTH = 1050.0
LOGO_COLOR = (230, 215, 174)  # warm ivory-gold; transparent source alpha is kept
SPLASH_LOGO_WIDTH = 430

PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"


class PngError(ValueError):
    """Raised when an input PNG is malformed or uses an unsupported encoding."""


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def read_png_rgba(path: Path) -> tuple[int, int, bytes]:
    """Decode a non-interlaced 8-bit PNG into RGBA using only the stdlib."""
    data = path.read_bytes()
    if not data.startswith(PNG_SIGNATURE):
        raise PngError(f"{path}: not a PNG")

    width = height = bit_depth = color_type = None
    palette = b""
    palette_alpha = b""
    compressed = bytearray()
    pos = len(PNG_SIGNATURE)
    while pos + 12 <= len(data):
        length = struct.unpack_from(">I", data, pos)[0]
        tag = data[pos + 4 : pos + 8]
        start, end = pos + 8, pos + 8 + length
        if end + 4 > len(data):
            raise PngError(f"{path}: truncated PNG chunk")
        payload = data[start:end]
        if tag == b"IHDR":
            if length != 13:
                raise PngError(f"{path}: invalid IHDR")
            width, height, bit_depth, color_type, compression, filt, interlace = struct.unpack(
                ">IIBBBBB", payload
            )
            if not width or not height or bit_depth != 8:
                raise PngError(f"{path}: only non-empty 8-bit PNGs are supported")
            if compression != 0 or filt != 0 or interlace != 0:
                raise PngError(f"{path}: compressed/filter/interlace mode is unsupported")
        elif tag == b"PLTE":
            palette = payload
        elif tag == b"tRNS":
            palette_alpha = payload
        elif tag == b"IDAT":
            compressed.extend(payload)
        elif tag == b"IEND":
            break
        pos = end + 4

    if width is None or height is None or color_type is None:
        raise PngError(f"{path}: missing IHDR")
    channels_by_type = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}
    channels = channels_by_type.get(color_type)
    if channels is None:
        raise PngError(f"{path}: unsupported PNG color type {color_type}")
    if color_type == 3 and (not palette or len(palette) % 3):
        raise PngError(f"{path}: indexed PNG has an invalid palette")

    stride = width * channels
    try:
        filtered = zlib.decompress(compressed)
    except zlib.error as exc:
        raise PngError(f"{path}: invalid IDAT stream: {exc}") from exc
    if len(filtered) != height * (stride + 1):
        raise PngError(f"{path}: unexpected decompressed data length")

    rows = bytearray(height * stride)
    src_pos = 0
    previous = bytearray(stride)
    for y in range(height):
        filter_type = filtered[src_pos]
        src_pos += 1
        encoded = filtered[src_pos : src_pos + stride]
        src_pos += stride
        row = bytearray(stride)
        for i, value in enumerate(encoded):
            left = row[i - channels] if i >= channels else 0
            above = previous[i]
            upper_left = previous[i - channels] if i >= channels else 0
            if filter_type == 0:
                predictor = 0
            elif filter_type == 1:
                predictor = left
            elif filter_type == 2:
                predictor = above
            elif filter_type == 3:
                predictor = (left + above) // 2
            elif filter_type == 4:
                predictor = _paeth(left, above, upper_left)
            else:
                raise PngError(f"{path}: unsupported PNG filter {filter_type}")
            row[i] = (value + predictor) & 0xFF
        rows[y * stride : (y + 1) * stride] = row
        previous = row

    rgba = bytearray(width * height * 4)
    if color_type == 6:
        return width, height, bytes(rows)
    if color_type == 2:
        src = 0
        dst = 0
        for _ in range(width * height):
            rgba[dst : dst + 3] = rows[src : src + 3]
            rgba[dst + 3] = 255
            src += 3
            dst += 4
    elif color_type == 3:
        dst = 0
        palette_size = len(palette) // 3
        for index in rows:
            if index >= palette_size:
                raise PngError(f"{path}: palette index {index} is out of range")
            offset = index * 3
            rgba[dst : dst + 3] = palette[offset : offset + 3]
            rgba[dst + 3] = palette_alpha[index] if index < len(palette_alpha) else 255
            dst += 4
    elif color_type == 0:
        dst = 0
        for value in rows:
            rgba[dst : dst + 4] = bytes((value, value, value, 255))
            dst += 4
    else:  # grayscale with alpha
        dst = 0
        for src in range(0, len(rows), 2):
            value, alpha = rows[src], rows[src + 1]
            rgba[dst : dst + 4] = bytes((value, value, value, alpha))
            dst += 4
    return width, height, bytes(rgba)


def encode_png_rgba(width: int, height: int, rgba: bytes | bytearray) -> bytes:
    """Encode non-interlaced RGBA PNG rows with the deterministic None filter."""
    if len(rgba) != width * height * 4:
        raise ValueError("RGBA buffer has the wrong length")
    raw = bytearray()
    stride = width * 4
    for y in range(height):
        raw.append(0)
        raw.extend(rgba[y * stride : (y + 1) * stride])

    def chunk(tag: bytes, payload: bytes) -> bytes:
        return (
            struct.pack(">I", len(payload))
            + tag
            + payload
            + struct.pack(">I", zlib.crc32(tag + payload) & 0xFFFFFFFF)
        )

    header = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return (
        PNG_SIGNATURE
        + chunk(b"IHDR", header)
        + chunk(b"IDAT", zlib.compress(raw, 9))
        + chunk(b"IEND", b"")
    )


class IntegralPlane:
    """Summed-area table for one RGBA component, supporting fractional boxes."""

    def __init__(self, width: int, height: int, rgba: bytes, channel: int):
        self.width = width
        self.height = height
        self.pitch = width + 1
        self.values = array.array("I", [0]) * ((width + 1) * (height + 1))
        for y in range(height):
            source = y * width * 4 + channel
            previous_row = y * self.pitch
            row = (y + 1) * self.pitch
            row_sum = 0
            for x in range(width):
                row_sum += rgba[source + x * 4]
                self.values[row + x + 1] = self.values[previous_row + x + 1] + row_sum

    def _at(self, x: float, y: float) -> float:
        x = max(0.0, min(float(self.width), x))
        y = max(0.0, min(float(self.height), y))
        ix, iy = int(x), int(y)
        dx, dy = x - ix, y - iy
        index = iy * self.pitch + ix
        total = float(self.values[index])
        if dx and ix < self.width:
            total += dx * (self.values[index + 1] - self.values[index])
        if dy and iy < self.height:
            below = index + self.pitch
            total += dy * (self.values[below] - self.values[index])
        if dx and dy and ix < self.width and iy < self.height:
            below = index + self.pitch
            pixel = (
                self.values[below + 1]
                - self.values[index + 1]
                - self.values[below]
                + self.values[index]
            )
            total += dx * dy * pixel
        return total

    def mean(self, x0: float, y0: float, x1: float, y1: float) -> int:
        area = (x1 - x0) * (y1 - y0)
        if area <= 0.0:
            return 0
        total = (
            self._at(x1, y1)
            - self._at(x0, y1)
            - self._at(x1, y0)
            + self._at(x0, y0)
        )
        return max(0, min(255, int(total / area + 0.5)))


def center_crop(width: int, height: int, target_width: int, target_height: int) -> tuple[float, float, float, float]:
    """Return a centered source-pixel crop matching the target aspect ratio."""
    target_aspect = target_width / target_height
    source_aspect = width / height
    if source_aspect > target_aspect:
        crop_width = height * target_aspect
        left = (width - crop_width) / 2.0
        return left, 0.0, left + crop_width, float(height)
    crop_height = width / target_aspect
    top = (height - crop_height) / 2.0
    return 0.0, top, float(width), top + crop_height


def remove_embedded_title(width: int, height: int, rgba: bytes) -> bytes:
    """Inpaint the original pale-gold title before adding the replacement logo.

    The approved 1920x1080 photo has a known title band. A color-keyed mask and a
    three-pixel dilation remove only its warm, bright lettering. Each short run
    is filled by horizontal interpolation from the untouched photo on either
    side, which keeps the surrounding low-contrast texture continuous at tile
    sizes without introducing a flat banner or duplicate lettering.
    """
    mask = bytearray(width * height)
    x0, x1 = max(0, 440), min(width, 1490)
    y0, y1 = max(0, 285), min(height, 505)
    for y in range(y0, y1):
        src = y * width * 4
        row = y * width
        for x in range(x0, x1):
            offset = src + x * 4
            r, g, b = rgba[offset], rgba[offset + 1], rgba[offset + 2]
            if r >= 100 and g >= 72 and r * 4 >= b * 5 and g * 20 >= b * 23:
                mask[row + x] = 1

    radius = 3
    horizontal = bytearray(width * height)
    for y in range(height):
        row = y * width
        x = 0
        while x < width:
            if not mask[row + x]:
                x += 1
                continue
            start = x
            while x < width and mask[row + x]:
                x += 1
            for xx in range(max(0, start - radius), min(width, x + radius)):
                horizontal[row + xx] = 1

    dilated = bytearray(width * height)
    for y in range(height):
        row = y * width
        for x in range(width):
            if horizontal[row + x]:
                for yy in range(max(0, y - radius), min(height, y + radius + 1)):
                    dilated[yy * width + x] = 1

    cleaned = bytearray(rgba)
    for y in range(height):
        row = y * width
        x = 0
        while x < width:
            if not dilated[row + x]:
                x += 1
                continue
            start = x
            while x < width and dilated[row + x]:
                x += 1
            end = x - 1
            left_x = max(0, start - 1)
            right_x = min(width - 1, end + 1)
            left = (row + left_x) * 4
            right = (row + right_x) * 4
            span = end - start + 2
            for xx in range(start, end + 1):
                t = (xx - start + 1) / span
                dst = (row + xx) * 4
                for channel in range(3):
                    a, b = rgba[left + channel], rgba[right + channel]
                    cleaned[dst + channel] = int(a * (1.0 - t) + b * t + 0.5)
                cleaned[dst + 3] = 255
    return bytes(cleaned)


def resize_photo(
    planes: tuple[IntegralPlane, IntegralPlane, IntegralPlane],
    target_width: int,
    target_height: int,
    crop: tuple[float, float, float, float],
) -> bytearray:
    """Area-resample a centered photo crop into an opaque RGBA buffer."""
    left, top, right, bottom = crop
    crop_width, crop_height = right - left, bottom - top
    output = bytearray(target_width * target_height * 4)
    for y in range(target_height):
        sy0 = top + y * crop_height / target_height
        sy1 = top + (y + 1) * crop_height / target_height
        for x in range(target_width):
            sx0 = left + x * crop_width / target_width
            sx1 = left + (x + 1) * crop_width / target_width
            dst = (y * target_width + x) * 4
            output[dst] = planes[0].mean(sx0, sy0, sx1, sy1)
            output[dst + 1] = planes[1].mean(sx0, sy0, sx1, sy1)
            output[dst + 2] = planes[2].mean(sx0, sy0, sx1, sy1)
            output[dst + 3] = 255
    return output


def resize_alpha(
    width: int,
    height: int,
    alpha_plane: IntegralPlane,
    target_width: int,
    target_height: int,
) -> bytearray:
    """Area-resample the logo's alpha channel without introducing a halo."""
    output = bytearray(target_width * target_height)
    for y in range(target_height):
        sy0 = y * height / target_height
        sy1 = (y + 1) * height / target_height
        for x in range(target_width):
            sx0 = x * width / target_width
            sx1 = (x + 1) * width / target_width
            output[y * target_width + x] = alpha_plane.mean(sx0, sy0, sx1, sy1)
    return output


def composite_wordmark(
    rgba: bytearray,
    target_width: int,
    target_height: int,
    crop: tuple[float, float, float, float],
    logo_width: int,
    logo_height: int,
    logo_alpha: IntegralPlane,
    color: tuple[int, int, int] = LOGO_COLOR,
) -> None:
    """Composite the replacement wordmark at the reviewed photo-logo position."""
    left, top, right, bottom = crop
    crop_width, crop_height = right - left, bottom - top
    scale = target_width / crop_width
    mark_width = max(1, int(PHOTO_LOGO_WIDTH * scale + 0.5))
    mark_height = max(1, int(logo_height * mark_width / logo_width + 0.5))
    center_x = (PHOTO_LOGO_CENTER[0] - left) * scale
    center_y = (PHOTO_LOGO_CENTER[1] - top) * target_height / crop_height
    mark_x = int(center_x - mark_width / 2.0 + 0.5)
    mark_y = int(center_y - mark_height / 2.0 + 0.5)
    alpha = resize_alpha(logo_width, logo_height, logo_alpha, mark_width, mark_height)

    for y in range(mark_height):
        dest_y = mark_y + y
        if dest_y < 0 or dest_y >= target_height:
            continue
        for x in range(mark_width):
            dest_x = mark_x + x
            if dest_x < 0 or dest_x >= target_width:
                continue
            a = alpha[y * mark_width + x]
            if not a:
                continue
            inv = 255 - a
            dst = (dest_y * target_width + dest_x) * 4
            rgba[dst] = (color[0] * a + rgba[dst] * inv + 127) // 255
            rgba[dst + 1] = (color[1] * a + rgba[dst + 1] * inv + 127) // 255
            rgba[dst + 2] = (color[2] * a + rgba[dst + 2] * inv + 127) // 255
            rgba[dst + 3] = 255


def make_photo_asset(
    photo_width: int,
    photo_height: int,
    photo_planes: tuple[IntegralPlane, IntegralPlane, IntegralPlane],
    logo_size: tuple[int, int],
    logo_alpha: IntegralPlane,
    width: int,
    height: int,
) -> bytes:
    crop = center_crop(photo_width, photo_height, width, height)
    pixels = resize_photo(photo_planes, width, height, crop)
    composite_wordmark(
        pixels,
        width,
        height,
        crop,
        logo_size[0],
        logo_size[1],
        logo_alpha,
    )
    return bytes(pixels)


def make_transparent_splash(
    width: int,
    height: int,
    logo_size: tuple[int, int],
    logo_alpha: IntegralPlane,
) -> bytes:
    """Place only the supplied warm-ivory logo on a fully transparent canvas."""
    source_width, source_height = logo_size
    mark_width = min(width, int(SPLASH_LOGO_WIDTH * width / 620.0 + 0.5))
    mark_height = max(1, int(source_height * mark_width / source_width + 0.5))
    alpha = resize_alpha(source_width, source_height, logo_alpha, mark_width, mark_height)
    left = (width - mark_width) // 2
    top = (height - mark_height) // 2
    pixels = bytearray(width * height * 4)
    for y in range(mark_height):
        for x in range(mark_width):
            a = alpha[y * mark_width + x]
            if not a:
                continue
            dst = ((top + y) * width + left + x) * 4
            pixels[dst : dst + 4] = bytes((LOGO_COLOR[0], LOGO_COLOR[1], LOGO_COLOR[2], a))
    return bytes(pixels)


def render_assets(
    photo_size: tuple[int, int, bytes], logo_size: tuple[int, int, bytes]
) -> dict[str, tuple[int, int, bytes]]:
    """Render all package assets as RGBA pixels, before PNG compression."""
    photo_width, photo_height, photo_rgba = photo_size
    logo_width, logo_height, logo_rgba = logo_size
    if (photo_width, photo_height) != (1920, 1080):
        raise ValueError("photo source must remain 1920x1080 to match the reviewed crop")
    if (logo_width, logo_height) != (2876, 547):
        raise ValueError("replacement wordmark source must remain 2876x547")

    photo_rgba = remove_embedded_title(photo_width, photo_height, photo_rgba)
    photo_planes = tuple(
        IntegralPlane(photo_width, photo_height, photo_rgba, channel)
        for channel in range(3)
    )
    logo_alpha = IntegralPlane(logo_width, logo_height, logo_rgba, 3)
    rendered: dict[str, tuple[int, int, bytes]] = {}
    for name, width, height, kind in IMAGES:
        if kind == "splash":
            pixels = make_transparent_splash(
                width, height, (logo_width, logo_height), logo_alpha
            )
        else:
            pixels = make_photo_asset(
                photo_width,
                photo_height,
                photo_planes,
                (logo_width, logo_height),
                logo_alpha,
                width,
                height,
            )
        rendered[name] = (width, height, pixels)
    return rendered


def check_assets() -> int:
    problems = []
    source_sizes: dict[Path, tuple[int, int]] = {
        PHOTO_PATH: (1920, 1080),
        LOGO_PATH: (2876, 547),
    }
    decoded_sources: dict[Path, tuple[int, int, bytes]] = {}
    for source, expected_size in source_sizes.items():
        if not source.is_file():
            problems.append(f"missing art source: {source.relative_to(ROOT)}")
            continue
        try:
            source_width, source_height, source_pixels = read_png_rgba(source)
        except (OSError, PngError) as exc:
            problems.append(str(exc))
            continue
        if (source_width, source_height) != expected_size:
            problems.append(
                f"{source.relative_to(ROOT)} is {source_width}x{source_height}, expected {expected_size[0]}x{expected_size[1]}"
            )
        decoded_sources[source] = (source_width, source_height, source_pixels)

    if PHOTO_PATH in decoded_sources:
        photo_alpha = decoded_sources[PHOTO_PATH][2][3::4]
        if any(a != 255 for a in photo_alpha):
            problems.append(f"{PHOTO_PATH.relative_to(ROOT)} should be an opaque photo")
    if LOGO_PATH in decoded_sources:
        logo_alpha = decoded_sources[LOGO_PATH][2][3::4]
        if not any(a == 0 for a in logo_alpha) or not any(a != 0 for a in logo_alpha):
            problems.append(f"{LOGO_PATH.relative_to(ROOT)} must contain both transparent and visible pixels")

    decoded_outputs: dict[str, tuple[int, int, bytes]] = {}
    for name, width, height, kind in IMAGES:
        path = ASSETS / name
        if not path.is_file():
            problems.append(f"missing package image: {path.relative_to(ROOT)}")
            continue
        try:
            actual_width, actual_height, pixels = read_png_rgba(path)
        except (OSError, PngError) as exc:
            problems.append(str(exc))
            continue
        if (actual_width, actual_height) != (width, height):
            problems.append(
                f"{path.relative_to(ROOT)} is {actual_width}x{actual_height}, expected {width}x{height}"
            )
        alphas = pixels[3::4]
        if kind == "splash":
            if not any(a == 0 for a in alphas) or not any(a != 0 for a in alphas):
                problems.append(f"{path.relative_to(ROOT)} must contain both transparent and visible pixels")
        elif any(a != 255 for a in alphas):
            problems.append(f"{path.relative_to(ROOT)} should be an opaque photo tile")
        decoded_outputs[name] = (actual_width, actual_height, pixels)

    if not problems:
        rendered = render_assets(decoded_sources[PHOTO_PATH], decoded_sources[LOGO_PATH])
        for name, expected in rendered.items():
            actual = decoded_outputs[name]
            if actual != expected:
                problems.append(
                    f"xbox/Assets/{name} does not match the deterministic source render"
                )

    if problems:
        for problem in problems:
            print(f"assets: FAIL: {problem}", file=sys.stderr)
        print("run: python3 tools/make-assets.py", file=sys.stderr)
        return 1
    print("assets: all 12 base/scale-200 images match the deterministic source render")
    return 0


def main(argv: list[str]) -> int:
    if "--check" in argv:
        return check_assets()
    unknown = [arg for arg in argv if arg.startswith("-")]
    if unknown:
        print("unknown option(s): " + ", ".join(unknown), file=sys.stderr)
        return 2

    for source in (PHOTO_PATH, LOGO_PATH):
        if not source.is_file():
            print(f"missing art source: {source.relative_to(ROOT)}", file=sys.stderr)
            return 1

    try:
        photo = read_png_rgba(PHOTO_PATH)
        logo = read_png_rgba(LOGO_PATH)
        rendered = render_assets(photo, logo)
    except (OSError, PngError, ValueError) as exc:
        print(f"assets: {exc}", file=sys.stderr)
        return 1

    ASSETS.mkdir(parents=True, exist_ok=True)
    for name, (width, height, pixels) in rendered.items():
        path = ASSETS / name
        path.write_bytes(encode_png_rgba(width, height, pixels))
        print(f"wrote {path.relative_to(ROOT)} ({width}x{height})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
