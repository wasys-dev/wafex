#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

"""Verify rendered D3D9/D3D11 triangle pixels in a PNG or XWD image."""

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
        pos += length + 4  # skip CRC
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
    if width <= 0 or height <= 0:
        raise ValueError(f"invalid XWD dimensions {width}x{height}")
    if bytes_per_line < width * step:
        raise ValueError(f"invalid XWD bytes_per_line={bytes_per_line} for width={width} step={step}")
    if height > 0 and offset + (height - 1) * bytes_per_line + width * step > len(data):
        raise ValueError("truncated XWD pixel data")
    pixels = bytearray(width * height * 3)
    for y in range(height):
        row_off = offset + y * bytes_per_line
        dst_base = y * width * 3
        for x in range(width):
            p = row_off + x * step
            if byte_order == 0:  # LSBFirst: BGR(A)
                b, g, r = data[p], data[p + 1], data[p + 2]
            else:  # MSBFirst: (A)RGB
                off = 1 if step == 4 else 0
                r, g, b = data[p + off], data[p + off + 1], data[p + off + 2]
            pixels[dst_base + x * 3 : dst_base + x * 3 + 3] = bytes((r, g, b))
    return width, height, bytes(pixels)


def load_image_rgb(path: Path):
    data = path.read_bytes()
    if data[:8] == b"\x89PNG\r\n\x1a\n":
        return load_png_rgb(data)
    return load_xwd_rgb(data)


PROFILE_CLEAR_RGB: dict[str, tuple[int, int, int]] = {
    "d3d9-triangle": BG_COLOR,
    "d3d11-triangle": BG_COLOR,
}


def parse_clear_rgb(spec: str | None, profile: str) -> tuple[int, int, int]:
    if spec is None:
        return PROFILE_CLEAR_RGB[profile]
    parts = [p.strip() for p in spec.split(",")]
    if len(parts) != 3:
        raise ValueError(f"--clear-rgb must be R,G,B, got {spec!r}")
    vals = tuple(int(p) for p in parts)
    if any(v < 0 or v > 255 for v in vals):
        raise ValueError(f"--clear-rgb values must be in 0..255, got {spec!r}")
    return vals  # type: ignore[return-value]


def verify_triangle_pixels(
    width: int,
    height: int,
    rgb: bytes,
    bg_color: tuple[int, int, int] = BG_COLOR,
    profile: str = "d3d11-triangle",
):
    if width <= 0 or height <= 0 or len(rgb) < width * height * 3:
        return {
            "ok": False,
            "profile": profile,
            "clearRgb": list(bg_color),
            "width": width,
            "height": height,
            "nonBgCount": 0,
            "nonBgBBox": None,
            "centroid": None,
            "cornersOk": False,
            "corners": [],
            "centerOk": False,
            "center": None,
            "verticesOk": False,
            "vertices": [],
            "failureReasons": ["invalid-image-dimensions"],
        }

    def get_px(x: int, y: int):
        x = max(0, min(width - 1, x))
        y = max(0, min(height - 1, y))
        off = (y * width + x) * 3
        return rgb[off], rgb[off + 1], rgb[off + 2]

    def is_bg(px, tol=16):
        return all(abs(px[i] - bg_color[i]) <= tol for i in range(3))

    mx = min(4, max(0, (width - 1) // 2))
    my = min(4, max(0, (height - 1) // 2))
    corners_xy = ((mx, my), (width - 1 - mx, my), (mx, height - 1 - my), (width - 1 - mx, height - 1 - my))
    corners = [{"x": x, "y": y, "rgb": list(get_px(x, y)), "ok": is_bg(get_px(x, y))} for x, y in corners_xy]
    corners_ok = all(c["ok"] for c in corners)

    cx = 128 if width == 256 else int(width * 128 / 256)
    cy = 150 if height == 256 else int(height * 150 / 256)
    center_rgb = get_px(cx, cy)
    center_non_bg = max(abs(center_rgb[i] - bg_color[i]) for i in range(3)) > 20

    search_rad = max(24, int(24 * min(width, height) / 256))

    def check_vertex(vx: int, vy: int, channel_idx: int, name: str):
        sx = int(vx * width / 256) if width != 256 else vx
        sy = int(vy * height / 256) if height != 256 else vy
        best_px = None
        best_offset = None
        best_score = -999
        for dy in range(-search_rad, search_rad + 1):
            for dx in range(-search_rad, search_rad + 1):
                px = get_px(sx + dx, sy + dy)
                other_max = max(px[j] for j in range(3) if j != channel_idx)
                score = px[channel_idx] - other_max
                if px[channel_idx] >= 160 and score > 40 and score > best_score:
                    best_score = score
                    best_px = list(px)
                    best_offset = [dx, dy]
        return {
            "name": name,
            "ok": best_px is not None,
            "rgb": best_px,
            "target": [sx, sy],
            "targetRgb": list(get_px(sx, sy)),
            "searchRadius": search_rad,
            "bestOffset": best_offset,
        }

    v_top = check_vertex(128, 40, 0, "top_red")
    v_right = check_vertex(216, 216, 1, "right_green")
    v_left = check_vertex(40, 216, 2, "left_blue")
    vertices = [v_top, v_right, v_left]
    vertices_ok = all(v["ok"] for v in vertices)

    non_bg_count = 0
    sum_x = 0
    sum_y = 0
    min_x = width
    min_y = height
    max_x = -1
    max_y = -1
    bg_r, bg_g, bg_b = bg_color
    for y in range(height):
        row_off = y * width * 3
        for x in range(width):
            off = row_off + x * 3
            if (
                abs(rgb[off] - bg_r) > 20
                or abs(rgb[off + 1] - bg_g) > 20
                or abs(rgb[off + 2] - bg_b) > 20
            ):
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
    non_bg_bbox = [min_x, min_y, max_x, max_y] if non_bg_count > 0 else None
    centroid = [round(sum_x / non_bg_count, 1), round(sum_y / non_bg_count, 1)] if non_bg_count > 0 else None

    failure_reasons = []
    if not corners_ok:
        failure_reasons.append("corners-not-bg")
    if not center_non_bg:
        failure_reasons.append("center-is-bg")
    for v in vertices:
        if not v["ok"]:
            failure_reasons.append(f"missing-{v['name']}")

    ok = bool(corners_ok and center_non_bg and vertices_ok)
    return {
        "ok": ok,
        "profile": profile,
        "clearRgb": list(bg_color),
        "width": width,
        "height": height,
        "nonBgCount": non_bg_count,
        "nonBgBBox": non_bg_bbox,
        "centroid": centroid,
        "cornersOk": corners_ok,
        "corners": corners,
        "centerOk": center_non_bg,
        "center": {"x": cx, "y": cy, "rgb": list(center_rgb)},
        "verticesOk": vertices_ok,
        "vertices": vertices,
        "failureReasons": failure_reasons,
    }


def main():
    parser = argparse.ArgumentParser(description="Verify D3D9/D3D11 triangle screenshot pixels.")
    parser.add_argument("image", type=Path, help="Input PNG or XWD screenshot path.")
    parser.add_argument(
        "--profile",
        choices=("d3d9-triangle", "d3d11-triangle"),
        default="d3d11-triangle",
        help="Triangle profile (default: d3d11-triangle)",
    )
    parser.add_argument(
        "--clear-rgb",
        default=None,
        help="Optional clear background R,G,B override (default: 16,32,64)",
    )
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
        bg_color = parse_clear_rgb(args.clear_rgb, args.profile)
        width, height, rgb = load_image_rgb(args.image)
    except (OSError, ValueError, struct.error, zlib.error) as exc:
        print(f"verify-triangle-pixels: {exc}", file=sys.stderr)
        raise SystemExit(2)
    report = verify_triangle_pixels(width, height, rgb, bg_color=bg_color, profile=args.profile)
    exit_ok = bool(report["ok"])
    if args.expect_negative == "no-draw":
        neg_matched = bool(
            not report["ok"]
            and report["cornersOk"]
            and not report["centerOk"]
            and not report["verticesOk"]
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
