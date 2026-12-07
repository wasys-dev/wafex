#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

"""Verify rendered D3D11 3D textured cube pixels in a PNG or XWD image."""

import argparse
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
import zlib


BG_COLOR = (16, 32, 64)


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def load_png_rgb(data: bytes):
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("invalid PNG signature")
    pos = 8
    width = height = 0
    bit_depth = color_type = 0
    palette = None
    idat = bytearray()
    while pos + 8 <= len(data):
        length, ctype = struct.unpack(">I4s", data[pos : pos + 8])
        pos += 8
        if pos + length + 4 > len(data):
            raise ValueError("truncated PNG chunk")
        chunk = data[pos : pos + length]
        pos += length + 4
        if ctype == b"IHDR":
            if len(chunk) != 13:
                raise ValueError("invalid PNG IHDR length")
            width, height, bit_depth, color_type, comp, filt, interlace = struct.unpack(">IIBBBBB", chunk)
            if bit_depth != 8 or comp != 0 or filt != 0 or interlace != 0:
                raise ValueError(f"unsupported PNG format: depth={bit_depth} interlace={interlace}")
        elif ctype == b"PLTE":
            if len(chunk) == 0 or len(chunk) % 3 != 0:
                raise ValueError("invalid PNG PLTE chunk length")
            palette = [tuple(chunk[i : i + 3]) for i in range(0, len(chunk), 3)]
        elif ctype == b"IDAT":
            idat.extend(chunk)
        elif ctype == b"IEND":
            break

    bpp_map = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}
    if color_type not in bpp_map or width <= 0 or height <= 0:
        raise ValueError(f"unsupported PNG color_type={color_type} {width}x{height}")
    if color_type == 3 and not palette:
        raise ValueError("missing PNG palette")
    bpp = bpp_map[color_type]
    raw = zlib.decompress(bytes(idat))
    stride = width * bpp
    if len(raw) < height * (1 + stride):
        raise ValueError("truncated PNG pixel data")
    pixels = bytearray(width * height * 3)
    prev_row = bytearray(stride)

    src_pos = 0
    for y in range(height):
        ftype = raw[src_pos]
        src_pos += 1
        row = bytearray(raw[src_pos : src_pos + stride])
        src_pos += stride
        if ftype == 1:
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif ftype == 2:
            for i in range(stride):
                row[i] = (row[i] + prev_row[i]) & 0xFF
        elif ftype == 3:
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + ((left + prev_row[i]) >> 1)) & 0xFF
        elif ftype == 4:
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                up = prev_row[i]
                up_left = prev_row[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + _paeth(left, up, up_left)) & 0xFF
        elif ftype != 0:
            raise ValueError(f"unsupported PNG filter {ftype}")

        dst_base = y * width * 3
        if color_type == 2:
            pixels[dst_base : dst_base + width * 3] = row
        elif color_type == 6:
            for x in range(width):
                pixels[dst_base + x * 3 : dst_base + x * 3 + 3] = row[x * 4 : x * 4 + 3]
        elif color_type == 0:
            for x in range(width):
                v = row[x]
                pixels[dst_base + x * 3 : dst_base + x * 3 + 3] = bytes((v, v, v))
        elif color_type == 4:
            for x in range(width):
                v = row[x * 2]
                pixels[dst_base + x * 3 : dst_base + x * 3 + 3] = bytes((v, v, v))
        elif color_type == 3 and palette:
            plen = len(palette)
            for x in range(width):
                idx = row[x]
                if idx >= plen:
                    raise ValueError(f"PNG palette index out of range: {idx} >= {plen}")
                r, g, b = palette[idx]
                pixels[dst_base + x * 3 : dst_base + x * 3 + 3] = bytes((r, g, b))
        prev_row = row

    return width, height, bytes(pixels)


def load_xwd_rgb(data: bytes):
    if len(data) < 100:
        raise ValueError("truncated XWD header")
    header_size, file_version = struct.unpack(">II", data[:8])
    if file_version != 7 or header_size < 100:
        raise ValueError(f"unsupported XWD version={file_version} header={header_size}")
    fields = struct.unpack(">25I", data[:100])
    width = fields[4]
    height = fields[5]
    byte_order = fields[7]
    bpp = fields[11]
    bytes_per_line = fields[12]
    ncolors = fields[19]
    offset = header_size + ncolors * 12
    step = bpp // 8
    if bpp not in (24, 32):
        raise ValueError(f"unsupported XWD bpp={bpp}")
    if (
        width <= 0
        or height <= 0
        or bytes_per_line < width * step
        or offset + (height - 1) * bytes_per_line + width * step > len(data)
    ):
        raise ValueError("truncated or invalid XWD pixel data")
    pixels = bytearray(width * height * 3)
    for y in range(height):
        row_off = offset + y * bytes_per_line
        dst_base = y * width * 3
        for x in range(width):
            p = row_off + x * step
            if byte_order == 0:
                b, g, r = data[p], data[p + 1], data[p + 2]
            else:
                off = 1 if step == 4 else 0
                r, g, b = data[p + off], data[p + off + 1], data[p + off + 2]
            pixels[dst_base + x * 3 : dst_base + x * 3 + 3] = bytes((r, g, b))
    return width, height, bytes(pixels)


def load_image_rgb(path: Path):
    data = path.read_bytes()
    if data[:8] == b"\x89PNG\r\n\x1a\n":
        return load_png_rgb(data)
    return load_xwd_rgb(data)


def parse_clear_rgb(spec: str | None) -> tuple[int, int, int]:
    if spec is None:
        return BG_COLOR
    parts = [p.strip() for p in spec.split(",")]
    if len(parts) != 3:
        raise ValueError(f"--clear-rgb must be R,G,B, got {spec!r}")
    vals = tuple(int(p) for p in parts)
    if any(v < 0 or v > 255 for v in vals):
        raise ValueError(f"--clear-rgb values must be in 0..255, got {spec!r}")
    return vals  # type: ignore[return-value]


def _classify_cube_color(r: int, g: int, b: int) -> str | None:
    # Allow alpha-blended (0.7) + directional-lit (0.75) BCn/scene faces (~120+)
    # while keeping dominance margins strict enough to exclude gray/background.
    if r >= 115 and g >= 115 and (min(r, g) - b) >= 55:
        return "yellow"
    if r >= 115 and (r - max(g, b)) >= 45:
        return "red"
    if g >= 115 and (g - max(r, b)) >= 45:
        return "green"
    if b >= 115 and (b - max(r, g)) >= 45:
        return "blue"
    return None


def verify_cube_pixels(
    width: int,
    height: int,
    rgb: bytes,
    bg_color: tuple[int, int, int] = BG_COLOR,
    profile: str = "d3d11-cube",
):
    if width < 16 or height < 16 or len(rgb) < width * height * 3:
        return {
            "ok": False,
            "profile": profile,
            "clearRgb": list(bg_color),
            "width": width,
            "height": height,
            "nonBgCount": 0,
            "minNonBgCount": 6000,
            "nonBgBBox": None,
            "centroid": None,
            "cornersOk": False,
            "corners": [],
            "centerOk": False,
            "center": None,
            "colorsOk": False,
            "presentColors": [],
            "colorCounts": {"red": 0, "green": 0, "blue": 0, "yellow": 0},
            "failureReasons": ["invalid-image-dimensions"],
        }

    def get_px(x: int, y: int):
        x = max(0, min(width - 1, x))
        y = max(0, min(height - 1, y))
        off = (y * width + x) * 3
        return rgb[off], rgb[off + 1], rgb[off + 2]

    def is_bg(px, tol=16):
        return all(abs(px[i] - bg_color[i]) <= tol for i in range(3))

    corners_xy = ((4, 4), (width - 5, 4), (4, height - 5), (width - 5, height - 5))
    corners = [{"x": x, "y": y, "rgb": list(get_px(x, y)), "ok": is_bg(get_px(x, y))} for x, y in corners_xy]
    corners_ok = all(c["ok"] for c in corners)

    cx = width // 2
    cy = height // 2
    center_rgb = get_px(cx, cy)
    center_non_bg = False
    for dy in range(-2, 3):
        for dx in range(-2, 3):
            px = get_px(cx + dx, cy + dy)
            if max(abs(px[i] - bg_color[i]) for i in range(3)) > 20:
                center_non_bg = True
                break
        if center_non_bg:
            break

    non_bg_count = 0
    sum_x = 0
    sum_y = 0
    min_x = width
    min_y = height
    max_x = -1
    max_y = -1
    bg_r, bg_g, bg_b = bg_color
    color_counts = {"red": 0, "green": 0, "blue": 0, "yellow": 0}

    for y in range(height):
        row_off = y * width * 3
        for x in range(width):
            off = row_off + x * 3
            r, g, b = rgb[off], rgb[off + 1], rgb[off + 2]
            if abs(r - bg_r) > 20 or abs(g - bg_g) > 20 or abs(b - bg_b) > 20:
                non_bg_count += 1
                sum_x += x
                sum_y += y
                if x < min_x:
                    min_x = x
                if y < min_y:
                    min_y = y
                if x > max_x:
                    max_x = x
                if y > max_y:
                    max_y = y
                cname = _classify_cube_color(r, g, b)
                if cname is not None:
                    color_counts[cname] += 1

    non_bg_bbox = [min_x, min_y, max_x, max_y] if non_bg_count > 0 else None
    centroid = [round(sum_x / non_bg_count, 1), round(sum_y / non_bg_count, 1)] if non_bg_count > 0 else None

    min_non_bg = max(1, int(6000 * (width * height) / (256 * 256)))
    min_color_px = max(10, int(25 * (width * height) / (256 * 256)))
    present_colors = [name for name in ("red", "green", "blue", "yellow") if color_counts[name] >= min_color_px]
    silhouette_ok = non_bg_count >= min_non_bg
    colors_ok = len(present_colors) >= 3

    failure_reasons = []
    if not corners_ok:
        failure_reasons.append("corners-not-bg")
    if not center_non_bg:
        failure_reasons.append("center-is-bg")
    if not silhouette_ok:
        failure_reasons.append("insufficient-non-bg-pixels")
    if not colors_ok:
        failure_reasons.append("insufficient-cube-colors")

    ok = bool(corners_ok and center_non_bg and silhouette_ok and colors_ok)
    return {
        "ok": ok,
        "profile": profile,
        "clearRgb": list(bg_color),
        "width": width,
        "height": height,
        "nonBgCount": non_bg_count,
        "minNonBgCount": min_non_bg,
        "nonBgBBox": non_bg_bbox,
        "centroid": centroid,
        "cornersOk": corners_ok,
        "corners": corners,
        "centerOk": center_non_bg,
        "center": {"x": cx, "y": cy, "rgb": list(center_rgb)},
        "colorsOk": colors_ok,
        "presentColors": present_colors,
        "colorCounts": color_counts,
        "failureReasons": failure_reasons,
    }


def main():
    parser = argparse.ArgumentParser(description="Verify D3D11 3D textured cube screenshot pixels.")
    parser.add_argument("image", type=Path, help="Input PNG or XWD screenshot path.")
    parser.add_argument("--clear-rgb", default=None, help="Optional clear background R,G,B override (default: 16,32,64)")
    parser.add_argument(
        "--expect-negative",
        choices=("no-draw",),
        default=None,
        help="Expect a clear-only no-draw screenshot (exit 0 when cornersOk and nonBgCount==0)",
    )
    parser.add_argument("--json-out", type=Path, help="Optional JSON report path.")
    args = parser.parse_args()

    try:
        if args.json_out is not None:
            if args.json_out.exists() and args.json_out.is_dir():
                raise ValueError(f"--json-out points to a directory: {args.json_out}")
            if args.json_out.resolve() == args.image.resolve():
                raise ValueError("--json-out must not point to the input image")
        bg_color = parse_clear_rgb(args.clear_rgb)
        width, height, rgb = load_image_rgb(args.image)
    except (OSError, ValueError, struct.error, zlib.error) as exc:
        print(f"verify-cube-pixels: {exc}", file=sys.stderr)
        raise SystemExit(2)

    report = verify_cube_pixels(width, height, rgb, bg_color=bg_color)
    exit_ok = bool(report["ok"])
    if args.expect_negative == "no-draw":
        neg_matched = bool(
            not report["ok"]
            and report["cornersOk"]
            and not report["centerOk"]
            and report["nonBgCount"] == 0
        )
        report["expectNegative"] = "no-draw"
        report["negativeMatched"] = neg_matched
        exit_ok = neg_matched

    if args.json_out:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        payload = json.dumps(report, indent=2) + "\n"
        fd, tmp_name = tempfile.mkstemp(prefix=f".{args.json_out.name}.tmp.", dir=str(args.json_out.parent))
        tmp_path = Path(tmp_name)
        try:
            with os.fdopen(fd, "w", encoding="utf-8") as fh:
                fh.write(payload)
            os.replace(tmp_path, args.json_out)
        except BaseException:
            tmp_path.unlink(missing_ok=True)
            raise
    print(json.dumps(report))
    raise SystemExit(0 if exit_ok else 1)


if __name__ == "__main__":
    main()
