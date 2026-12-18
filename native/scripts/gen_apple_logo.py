#!/usr/bin/env python3
"""Rasterize the canonical Apple logo Bézier paths into an RLE alpha mask header and preview PNG."""

from pathlib import Path
import re
import struct
import zlib

BODY_PATH = (
    "M 788.1 340.9 c -5.8 4.5 -108.2 62.2 -108.2 190.5 "
    "c 0 148.4 130.3 200.9 134.2 202.2 "
    "c -0.6 3.2 -20.7 71.9 -68.7 141.9 "
    "c -42.8 61.6 -87.5 123.1 -155.5 123.1 "
    "s -85.5 -39.5 -164 -39.5 "
    "c -76.5 0 -103.7 40.8 -165.9 40.8 "
    "s -105.6 -57.8 -155.5 -127.4 "
    "c -58.3 -81.7 -105.3 -208.3 -105.3 -328.9 "
    "c 0 -193.1 125.6 -295.4 249.1 -295.4 "
    "c 65.7 0 120.4 43.1 161.6 43.1 "
    "c 39.2 0 100.4 -45.7 175.1 -45.7 "
    "c 28.3 0 130.1 2.6 198.1 99.3 z"
)

LEAF_PATH = (
    "M 554.1 159.4 c 31.1 -36.9 53.1 -88.1 53.1 -139.3 "
    "c 0 -7.1 -0.6 -14.3 -1.9 -20.1 "
    "c -50.6 1.9 -110.8 33.7 -147.1 75.8 "
    "c -28.5 32.4 -55.1 83.6 -55.1 135.5 "
    "c 0 7.8 1.3 15.6 1.9 18.1 "
    "c 3.2 0.6 8.4 1.3 13.6 1.3 "
    "c 45.4 0 102.5 -30.4 135.5 -71.3 z"
)

LOGO_W = 220
LOGO_H = 270
MARGIN = 4
STEPS_PER_CUBIC = 48
SS = 4  # 4x4 supersampling

HEADER_OUT = Path(r"D:\iosport\native\src\apple_logo_mask.h")
PREVIEW_OUT = Path(
    r"C:\Users\caotu\.gemini\antigravity\brain\03099373-1f3a-450b-a75b-58a11ef8a0d7\scratch\apple_boot_preview.png"
)


def parse_svg_path(d: str) -> list[tuple[float, float]]:
    tokens = re.findall(r"[A-Za-z]|[-+]?(?:\d*\.\d+|\d+)(?:[eE][-+]?\d+)?", d)
    pts: list[tuple[float, float]] = []
    idx = 0
    cmd = ""
    cx = cy = 0.0
    sx = sy = 0.0
    prev_cp2: tuple[float, float] | None = None

    def next_f() -> float:
        nonlocal idx
        val = float(tokens[idx])
        idx += 1
        return val

    def eval_cubic(p0, p1, p2, p3):
        for s in range(1, STEPS_PER_CUBIC + 1):
            t = s / STEPS_PER_CUBIC
            mt = 1.0 - t
            x = (mt**3) * p0[0] + 3 * (mt**2) * t * p1[0] + 3 * mt * (t**2) * p2[0] + (t**3) * p3[0]
            y = (mt**3) * p0[1] + 3 * (mt**2) * t * p1[1] + 3 * mt * (t**2) * p2[1] + (t**3) * p3[1]
            pts.append((x, y))

    while idx < len(tokens):
        tok = tokens[idx]
        if tok.isalpha():
            cmd = tok
            idx += 1
            if cmd in ("Z", "z"):
                if pts and (abs(cx - sx) > 1e-6 or abs(cy - sy) > 1e-6):
                    pts.append((sx, sy))
                cx, cy = sx, sy
                prev_cp2 = None
            continue

        if cmd == "M":
            cx, cy = next_f(), next_f()
            sx, sy = cx, cy
            pts.append((cx, cy))
            prev_cp2 = None
            cmd = "L"
        elif cmd == "m":
            cx += next_f()
            cy += next_f()
            sx, sy = cx, cy
            pts.append((cx, cy))
            prev_cp2 = None
            cmd = "l"
        elif cmd == "c":
            x1 = cx + next_f()
            y1 = cy + next_f()
            x2 = cx + next_f()
            y2 = cy + next_f()
            x3 = cx + next_f()
            y3 = cy + next_f()
            eval_cubic((cx, cy), (x1, y1), (x2, y2), (x3, y3))
            prev_cp2 = (x2, y2)
            cx, cy = x3, y3
        elif cmd == "s":
            if prev_cp2 is not None:
                x1 = 2.0 * cx - prev_cp2[0]
                y1 = 2.0 * cy - prev_cp2[1]
            else:
                x1, y1 = cx, cy
            x2 = cx + next_f()
            y2 = cy + next_f()
            x3 = cx + next_f()
            y3 = cy + next_f()
            eval_cubic((cx, cy), (x1, y1), (x2, y2), (x3, y3))
            prev_cp2 = (x2, y2)
            cx, cy = x3, y3
        else:
            raise ValueError(f"Unsupported SVG command: {cmd}")

    return pts


def rasterize_polygons(polys: list[list[tuple[float, float]]]) -> bytearray:
    min_x = min(x for poly in polys for x, _ in poly)
    max_x = max(x for poly in polys for x, _ in poly)
    min_y = min(y for poly in polys for _, y in poly)
    max_y = max(y for poly in polys for _, y in poly)

    src_w = max_x - min_x
    src_h = max_y - min_y
    avail_w = LOGO_W - 2 * MARGIN
    avail_h = LOGO_H - 2 * MARGIN
    scale = min(avail_w / src_w, avail_h / src_h)
    off_x = (LOGO_W - src_w * scale) * 0.5 - min_x * scale
    off_y = (LOGO_H - src_h * scale) * 0.5 - min_y * scale

    scaled = [[(x * scale + off_x, y * scale + off_y) for x, y in poly] for poly in polys]
    edges: list[tuple[float, float, float, float]] = []
    for poly in scaled:
        n = len(poly)
        for i in range(n):
            x0, y0 = poly[i]
            x1, y1 = poly[(i + 1) % n]
            if y0 != y1:
                edges.append((x0, y0, x1, y1))

    mask = bytearray(LOGO_W * LOGO_H)
    inv_ss2 = 255.0 / (SS * SS)

    for py in range(LOGO_H):
        row_hits = [0] * LOGO_W
        for sy in range(SS):
            y = py + (sy + 0.5) / SS
            xs: list[float] = []
            for x0, y0, x1, y1 in edges:
                if (y0 <= y < y1) or (y1 <= y < y0):
                    x = x0 + (y - y0) * (x1 - x0) / (y1 - y0)
                    xs.append(x)
            xs.sort()
            for i in range(0, len(xs) - 1, 2):
                xl = xs[i]
                xr = xs[i + 1]
                px_start = max(0, int(xl))
                px_end = min(LOGO_W - 1, int(xr))
                for px in range(px_start, px_end + 1):
                    for sx in range(SS):
                        sample_x = px + (sx + 0.5) / SS
                        if xl <= sample_x < xr:
                            row_hits[px] += 1
        base = py * LOGO_W
        for px in range(LOGO_W):
            v = int(round(row_hits[px] * inv_ss2))
            if v > 255:
                v = 255
            mask[base + px] = v

    return mask


def rle_encode(data: bytes) -> list[int]:
    rle: list[int] = []
    i = 0
    n = len(data)
    while i < n:
        val = data[i]
        run = 1
        while i + run < n and data[i + run] == val and run < 255:
            run += 1
        rle.append(run)
        rle.append(val)
        i += run
    return rle


def rle_decode(rle: list[int], expected_len: int) -> bytearray:
    out = bytearray()
    for i in range(0, len(rle), 2):
        out.extend([rle[i + 1]] * rle[i])
    assert len(out) == expected_len
    return out


def write_header(rle: list[int]) -> None:
    lines = [
        "#pragma once",
        "#include <cstddef>",
        "#include <cstdint>",
        "",
        f"static constexpr uint32_t kAppleLogoW = {LOGO_W};",
        f"static constexpr uint32_t kAppleLogoH = {LOGO_H};",
        f"static constexpr size_t kAppleLogoRleSize = {len(rle)};",
        "static const uint8_t kAppleLogoRle[] = {",
    ]
    for i in range(0, len(rle), 16):
        chunk = ", ".join(str(x) for x in rle[i : i + 16])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append("")
    HEADER_OUT.parent.mkdir(parents=True, exist_ok=True)
    HEADER_OUT.write_text("\n".join(lines), encoding="utf-8")


def write_png(path: Path, w: int, h: int, rgb: bytearray) -> None:
    def chunk(tag: bytes, payload: bytes) -> bytes:
        return (
            struct.pack(">I", len(payload))
            + tag
            + payload
            + struct.pack(">I", zlib.crc32(tag + payload) & 0xFFFFFFFF)
        )

    raw = bytearray()
    stride = w * 3
    for y in range(h):
        raw.append(0)
        raw.extend(rgb[y * stride : (y + 1) * stride])
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(raw), 6)) + chunk(b"IEND", b"")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(png)


def render_preview(mask: bytes) -> None:
    # 1:2 scaled preview of 1200x2670 -> 600x1335
    pw, ph = 600, 1335
    rgb = bytearray(pw * ph * 3)  # pure black #000000

    # Place 1:2 downscaled Apple logo centered
    lw, lh = LOGO_W // 2, LOGO_H // 2
    ox = (pw - lw) // 2
    oy = (ph - lh) // 2
    for dy in range(lh):
        for dx in range(lw):
            a = (
                mask[(dy * 2) * LOGO_W + (dx * 2)]
                + mask[(dy * 2) * LOGO_W + (dx * 2 + 1)]
                + mask[(dy * 2 + 1) * LOGO_W + (dx * 2)]
                + mask[(dy * 2 + 1) * LOGO_W + (dx * 2 + 1)]
            ) // 4
            p = ((oy + dy) * pw + (ox + dx)) * 3
            rgb[p] = rgb[p + 1] = rgb[p + 2] = a

    # Sleek rounded white progress bar at 55% below logo (scaled 1:2 from 540x10 at +170)
    bar_w, bar_h = 270, 5
    bx0 = (pw - bar_w) // 2
    by0 = oy + lh + 85
    rad = bar_h * 0.5
    fill_x = bar_w * 0.55
    for dy in range(-1, bar_h + 2):
        for dx in range(-1, bar_w + 2):
            py = by0 + dy
            px = bx0 + dx
            if py < 0 or py >= ph or px < 0 or px >= pw:
                continue
            cx = min(max(dx + 0.5, rad), bar_w - rad)
            cy = rad
            dist = ((dx + 0.5 - cx) ** 2 + (dy + 0.5 - cy) ** 2) ** 0.5 - rad
            if dist < 0.75:
                cov = max(0.0, min(1.0, 0.5 - dist))
                val = 255 if (dx + 0.5) <= fill_x else 51
                c = int(round(val * cov))
                p = (py * pw + px) * 3
                rgb[p] = rgb[p + 1] = rgb[p + 2] = c

    write_png(PREVIEW_OUT, pw, ph, rgb)


def main() -> None:
    polys = [parse_svg_path(BODY_PATH), parse_svg_path(LEAF_PATH)]
    mask = rasterize_polygons(polys)
    rle = rle_encode(mask)
    decoded = rle_decode(rle, len(mask))
    assert decoded == mask
    write_header(rle)
    render_preview(mask)
    print(f"Wrote {HEADER_OUT} ({len(rle)} RLE bytes for {LOGO_W}x{LOGO_H} mask)")
    print(f"Wrote {PREVIEW_OUT}")


if __name__ == "__main__":
    main()
