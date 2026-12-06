#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Generate light, dark, adaptive SVG and PNG benchmark charts from measured JSON data.

All percentages and percentage-point deltas are derived directly from exact byte
counts in `docs/assets/benchmark_studio.json` (no hand-typed percentages).

Usage:
    python tools/generate_chart.py
    python tools/generate_chart.py --check
"""

from __future__ import annotations

import argparse
import html
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DATA_PATH = ROOT / "docs" / "assets" / "benchmark_studio.json"
ASSETS_DIR = ROOT / "docs" / "assets"

LIGHT_PALETTE = {
    "bg": "#FFFFFF",
    "border": "#D0D7DE",
    "title": "#1F2328",
    "subtitle": "#59636E",
    "label": "#1F2328",
    "value": "#1F2328",
    "delta": "#59636E",
    "grid": "#EAEEF2",
    "axis": "#8C959F",
    "ref_line": "#64748B",
    "flac_line": "#9333EA",
    "groups": {
        "takx": "#2563EB",
        "tak_ours": "#0D9488",
        "tak_ref": "#64748B",
        "wavpack": "#D97706",
        "flac": "#9333EA",
    },
}

DARK_PALETTE = {
    "bg": "#0D1117",
    "border": "#30363D",
    "title": "#F0F6FC",
    "subtitle": "#9198A1",
    "label": "#E6EDF3",
    "value": "#F0F6FC",
    "delta": "#9198A1",
    "grid": "#21262D",
    "axis": "#6E7681",
    "ref_line": "#94A3B8",
    "flac_line": "#C084FC",
    "groups": {
        "takx": "#60A5FA",
        "tak_ours": "#2DD4BF",
        "tak_ref": "#94A3B8",
        "wavpack": "#FBBF24",
        "flac": "#C084FC",
    },
}

LEGEND_ITEMS = [
    ("takx", "TAK-X v2.1"),
    ("tak_ours", "TAKX (TAK 2.3.3 mode)"),
    ("tak_ref", "Reference TAK 2.3.3"),
    ("wavpack", "WavPack -hh (FFmpeg)"),
    ("flac", "FLAC -8 (FFmpeg)"),
]


def load_computed(data_path: Path) -> tuple[dict, list[dict], float, float]:
    data = json.loads(data_path.read_text(encoding="utf-8"))
    pcm_bytes = int(data["pcm_bytes"])
    rows = []
    ref_pct = None
    flac_pct = None
    for row in data["rows"]:
        b = int(row["bytes"])
        pct = 100.0 * b / pcm_bytes
        if row["codec"] == data["ref_tak_codec"]:
            ref_pct = pct
        if row["codec"] == data["flac_codec"]:
            flac_pct = pct
        rows.append({**row, "pct": pct})
    if ref_pct is None or flac_pct is None:
        raise ValueError("Reference TAK or FLAC row missing from benchmark JSON")
    for row in rows:
        row["vs_ref_pp"] = row["pct"] - ref_pct
        row["vs_flac_pp"] = row["pct"] - flac_pct
    return data, rows, ref_pct, flac_pct


def render_svg(data: dict, rows: list[dict], ref_pct: float, flac_pct: float, pal: dict) -> str:
    width = 920
    left_pad = 228
    right_pad = 200
    top_pad = 112
    row_h = 34
    bar_h = 20
    chart_h = len(rows) * row_h
    bottom_pad = 90
    height = top_pad + chart_h + bottom_pad

    x_min = 57.5
    x_max = 64.0
    plot_w = width - left_pad - right_pad

    def x_pos(val: float) -> float:
        return left_pad + (val - x_min) / (x_max - x_min) * plot_w

    esc = html.escape
    lines: list[str] = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" '
        f'viewBox="0 0 {width} {height}" role="img" '
        f'aria-label="{esc(data["title"])}">',
        "  <style>",
        "    text { font-family: -apple-system, BlinkMacSystemFont, 'Segoe UI', Helvetica, Arial, sans-serif; }",
        "    .title { font-size: 16px; font-weight: 700; }",
        "    .sub { font-size: 11.5px; }",
        "    .lbl { font-size: 12.5px; }",
        "    .lbl-bold { font-size: 12.5px; font-weight: 700; }",
        "    .val { font-size: 12px; font-weight: 600; }",
        "    .delta { font-size: 11px; }",
        "    .tick { font-size: 11px; }",
        "    .cap { font-size: 10.5px; }",
        "  </style>",
        f'  <rect x="0.5" y="0.5" width="{width - 1}" height="{height - 1}" rx="10" '
        f'fill="{pal["bg"]}" stroke="{pal["border"]}" />',
        f'  <text x="24" y="32" class="title" fill="{pal["title"]}">{esc(data["title"])}</text>',
        f'  <text x="24" y="51" class="sub" fill="{pal["subtitle"]}">'
        f'Zoomed x-axis (57.5% to 64.0% of PCM)  |  Exact ratios computed from measured byte totals</text>',
    ]

    # Legend row
    lx = 24
    ly = 72
    for grp, text in LEGEND_ITEMS:
        color = pal["groups"][grp]
        lines.append(f'  <rect x="{lx}" y="{ly - 9}" width="11" height="11" rx="2.5" fill="{color}" />')
        lines.append(f'  <text x="{lx + 16}" y="{ly}" class="cap" fill="{pal["subtitle"]}">{esc(text)}</text>')
        lx += 26 + len(text) * 6.3 + 12

    # Grid lines & x-axis ticks
    ticks = [58.0, 59.0, 60.0, 61.0, 62.0, 63.0, 64.0]
    y_top = top_pad - 6
    y_bot = top_pad + chart_h + 2
    for t in ticks:
        xp = x_pos(t)
        lines.append(
            f'  <line x1="{xp:.1f}" y1="{y_top}" x2="{xp:.1f}" y2="{y_bot}" '
            f'stroke="{pal["grid"]}" stroke-width="1" />'
        )
        lines.append(
            f'  <text x="{xp:.1f}" y="{y_bot + 16}" text-anchor="middle" class="tick" '
            f'fill="{pal["subtitle"]}">{t:.0f}%</text>'
        )

    # Axis baseline
    lines.append(
        f'  <line x1="{left_pad}" y1="{y_top}" x2="{left_pad}" y2="{y_bot}" '
        f'stroke="{pal["axis"]}" stroke-width="1" />'
    )
    lines.append(
        f'  <line x1="{left_pad}" y1="{y_bot}" x2="{left_pad + plot_w}" y2="{y_bot}" '
        f'stroke="{pal["axis"]}" stroke-width="1" />'
    )

    # Vertical reference guides (Ref TAK -p4m & FLAC -8)
    rx = x_pos(ref_pct)
    fx = x_pos(flac_pct)
    lines.append(
        f'  <line x1="{rx:.1f}" y1="{y_top}" x2="{rx:.1f}" y2="{y_bot}" '
        f'stroke="{pal["ref_line"]}" stroke-width="1.2" stroke-dasharray="4 3" />'
    )
    lines.append(
        f'  <text x="{rx:.1f}" y="{y_top - 4}" text-anchor="middle" class="cap" '
        f'fill="{pal["ref_line"]}">Ref TAK -p4m ({ref_pct:.2f}%)</text>'
    )
    lines.append(
        f'  <line x1="{fx:.1f}" y1="{y_top}" x2="{fx:.1f}" y2="{y_bot}" '
        f'stroke="{pal["flac_line"]}" stroke-width="1.2" stroke-dasharray="4 3" />'
    )
    lines.append(
        f'  <text x="{fx:.1f}" y="{y_top - 4}" text-anchor="middle" class="cap" '
        f'fill="{pal["flac_line"]}">FLAC -8 ({flac_pct:.2f}%)</text>'
    )

    # Bars & labels
    for idx, row in enumerate(rows):
        yc = top_pad + idx * row_h + row_h / 2.0
        yb = yc - bar_h / 2.0
        bw = max(2.0, x_pos(row["pct"]) - left_pad)
        color = pal["groups"][row["group"]]
        is_best = idx == 0
        lbl_cls = "lbl-bold" if is_best else "lbl"

        lines.append(
            f'  <text x="{left_pad - 10}" y="{yc + 4:.1f}" text-anchor="end" '
            f'class="{lbl_cls}" fill="{pal["label"]}">{esc(row["codec"])}</text>'
        )
        lines.append(
            f'  <rect x="{left_pad}" y="{yb:.1f}" width="{bw:.1f}" height="{bar_h}" rx="3.5" fill="{color}" />'
        )
        val_x = left_pad + plot_w + 14
        delta_str = f'{row["vs_flac_pp"]:+.2f} pp vs FLAC'
        if row["codec"] == data["flac_codec"]:
            delta_str = "baseline"
        lines.append(
            f'  <text x="{val_x:.1f}" y="{yc + 4:.1f}" class="val" fill="{pal["value"]}">'
            f'{row["pct"]:.2f}%</text>'
        )
        lines.append(
            f'  <text x="{val_x + 52:.1f}" y="{yc + 4:.1f}" class="delta" fill="{pal["delta"]}">'
            f'({esc(delta_str)})</text>'
        )

    # Caption footer
    cap_y1 = height - 42
    cap_y2 = height - 24
    lines.append(
        f'  <text x="24" y="{cap_y1}" class="cap" fill="{pal["subtitle"]}">'
        f'Corpus: {esc(data["corpus"])}</text>'
    )
    lines.append(
        f'  <text x="24" y="{cap_y2}" class="cap" fill="{pal["subtitle"]}">'
        f'Host &amp; tools: {esc(data["host"])}  |  {esc(data["tools"])}</text>'
    )
    lines.append("</svg>\n")
    return "\n".join(lines)


def render_png(data: dict, rows: list[dict], ref_pct: float, flac_pct: float, out_path: Path) -> bool:
    try:
        from PIL import Image, ImageDraw, ImageFont
    except ImportError:
        return False

    scale = 2
    width = 920 * scale
    left_pad = 228 * scale
    right_pad = 200 * scale
    top_pad = 112 * scale
    row_h = 34 * scale
    bar_h = 20 * scale
    chart_h = len(rows) * row_h
    bottom_pad = 90 * scale
    height = top_pad + chart_h + bottom_pad

    pal = LIGHT_PALETTE
    img = Image.new("RGB", (width, height), pal["bg"])
    draw = ImageDraw.Draw(img)

    def load_font(size: int, bold: bool = False):
        candidates = (
            [r"C:\Windows\Fonts\segoeuib.ttf", r"C:\Windows\Fonts\arialbd.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"]
            if bold
            else [r"C:\Windows\Fonts\segoeui.ttf", r"C:\Windows\Fonts\arial.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"]
        )
        for p in candidates:
            if Path(p).is_file():
                return ImageFont.truetype(p, size)
        return ImageFont.load_default()

    f_title = load_font(16 * scale, bold=True)
    f_sub = load_font(11 * scale)
    f_lbl = load_font(12 * scale)
    f_lbl_b = load_font(12 * scale, bold=True)
    f_val = load_font(12 * scale, bold=True)
    f_cap = load_font(10 * scale)

    draw.rounded_rectangle([1, 1, width - 2, height - 2], radius=10 * scale, outline=pal["border"], width=2)
    draw.text((24 * scale, 14 * scale), data["title"], fill=pal["title"], font=f_title)
    draw.text(
        (24 * scale, 38 * scale),
        "Zoomed x-axis (57.5% to 64.0% of PCM)  |  Exact ratios computed from measured byte totals",
        fill=pal["subtitle"],
        font=f_sub,
    )

    # Legend
    lx = 24 * scale
    ly = 62 * scale
    for grp, text in LEGEND_ITEMS:
        color = pal["groups"][grp]
        draw.rounded_rectangle([lx, ly, lx + 11 * scale, ly + 11 * scale], radius=4, fill=color)
        draw.text((lx + 16 * scale, ly - 2), text, fill=pal["subtitle"], font=f_cap)
        bbox = draw.textbbox((0, 0), text, font=f_cap)
        lx += (bbox[2] - bbox[0]) + 34 * scale

    x_min, x_max = 57.5, 64.0
    plot_w = width - left_pad - right_pad

    def x_pos(val: float) -> float:
        return left_pad + (val - x_min) / (x_max - x_min) * plot_w

    y_top = top_pad - 6 * scale
    y_bot = top_pad + chart_h + 2 * scale
    for t in (58.0, 59.0, 60.0, 61.0, 62.0, 63.0, 64.0):
        xp = int(round(x_pos(t)))
        draw.line([(xp, y_top), (xp, y_bot)], fill=pal["grid"], width=2)
        tlbl = f"{t:.0f}%"
        tw = draw.textbbox((0, 0), tlbl, font=f_cap)[2]
        draw.text((xp - tw // 2, y_bot + 6 * scale), tlbl, fill=pal["subtitle"], font=f_cap)

    draw.line([(left_pad, y_top), (left_pad, y_bot)], fill=pal["axis"], width=2)
    draw.line([(left_pad, y_bot), (left_pad + plot_w, y_bot)], fill=pal["axis"], width=2)

    # Dashed reference lines
    for xv, col, text in (
        (x_pos(ref_pct), pal["ref_line"], f"Ref TAK -p4m ({ref_pct:.2f}%)"),
        (x_pos(flac_pct), pal["flac_line"], f"FLAC -8 ({flac_pct:.2f}%)"),
    ):
        xi = int(round(xv))
        for yy in range(y_top, y_bot, 14):
            draw.line([(xi, yy), (xi, min(y_bot, yy + 8))], fill=col, width=2)
        tw = draw.textbbox((0, 0), text, font=f_cap)[2]
        draw.text((xi - tw // 2, y_top - 15 * scale), text, fill=col, font=f_cap)

    for idx, row in enumerate(rows):
        yc = top_pad + idx * row_h + row_h // 2
        yb = yc - bar_h // 2
        bw = max(4, int(round(x_pos(row["pct"]) - left_pad)))
        color = pal["groups"][row["group"]]
        lf = f_lbl_b if idx == 0 else f_lbl
        lb = draw.textbbox((0, 0), row["codec"], font=lf)
        lw = lb[2] - lb[0]
        lh = lb[3] - lb[1]
        draw.text((left_pad - 10 * scale - lw, yc - lh // 2 - 2), row["codec"], fill=pal["label"], font=lf)
        draw.rounded_rectangle([left_pad, yb, left_pad + bw, yb + bar_h], radius=6, fill=color)
        val_txt = f'{row["pct"]:.2f}%'
        delta_txt = "(baseline)" if row["codec"] == data["flac_codec"] else f'({row["vs_flac_pp"]:+.2f} pp vs FLAC)'
        vx = left_pad + plot_w + 14 * scale
        draw.text((vx, yc - lh // 2 - 2), val_txt, fill=pal["value"], font=f_val)
        draw.text((vx + 52 * scale, yc - lh // 2 - 1), delta_txt, fill=pal["delta"], font=f_cap)

    draw.text((24 * scale, height - 48 * scale), f'Corpus: {data["corpus"]}', fill=pal["subtitle"], font=f_cap)
    draw.text(
        (24 * scale, height - 28 * scale),
        f'Host & tools: {data["host"]}  |  {data["tools"]}',
        fill=pal["subtitle"],
        font=f_cap,
    )
    img.save(out_path, format="PNG", optimize=True)
    return True


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate TAKX Audio Codec benchmark charts.")
    parser.add_argument("--data", default=str(DATA_PATH), help="Path to benchmark JSON data.")
    parser.add_argument("--check", action="store_true", help="Verify SVG charts match JSON data without rewriting.")
    args = parser.parse_args()

    data, rows, ref_pct, flac_pct = load_computed(Path(args.data))
    light_svg = render_svg(data, rows, ref_pct, flac_pct, LIGHT_PALETTE)
    dark_svg = render_svg(data, rows, ref_pct, flac_pct, DARK_PALETTE)

    targets = [
        (ASSETS_DIR / "benchmark_chart_light.svg", light_svg),
        (ASSETS_DIR / "benchmark_chart_dark.svg", dark_svg),
        (ASSETS_DIR / "benchmark_chart.svg", light_svg),
    ]

    if args.check:
        mismatches = 0
        for p, expected in targets:
            if not p.is_file() or p.read_text(encoding="utf-8") != expected:
                print(f"OUT OF DATE: {p}")
                mismatches += 1
        if mismatches:
            print("Run `python tools/generate_chart.py` to regenerate charts.")
            return 1
        print(f"OK: {len(targets)} SVG benchmark charts match {Path(args.data).name}")
        return 0

    ASSETS_DIR.mkdir(parents=True, exist_ok=True)
    for p, content in targets:
        p.write_text(content, encoding="utf-8", newline="\n")
        print(f"Wrote {p.relative_to(ROOT)} ({len(content)} bytes)")

    png_path = ASSETS_DIR / "benchmark_chart.png"
    if render_png(data, rows, ref_pct, flac_pct, png_path):
        print(f"Wrote {png_path.relative_to(ROOT)} ({png_path.stat().st_size} bytes)")
    else:
        print("Pillow not installed; skipped PNG generation (SVG charts written).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
