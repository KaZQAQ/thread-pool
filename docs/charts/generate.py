#!/usr/bin/env python3
"""Generate the benchmark charts (SVG, no external dependencies).

Data comes from the measurements documented in README.md (same runs).
Run from anywhere:  python3 docs/charts/generate.py
"""
from __future__ import annotations

import math
from pathlib import Path

OUT = Path(__file__).resolve().parent

W, H = 760, 420
ML, MR, MT, MB = 72, 28, 48, 64
PW = W - ML - MR
PH = H - MT - MB

COLORS = {
    "tp": "#2563eb",
    "ws": "#dc2626",
    "neutral": "#6b7280",
    "grid": "#e5e7eb",
    "axis": "#374151",
    "text": "#111827",
    "muted": "#6b7280",
}


def esc(s: str) -> str:
    return (s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;"))


def nice_ticks(maxv: float, target: int = 5):
    if maxv <= 0:
        return [0.0, 1.0]
    raw = maxv / target
    mag = 10 ** math.floor(math.log10(raw))
    step = mag
    for m in (1, 2, 2.5, 5, 10):
        step = m * mag
        if maxv / step <= target:
            break
    ticks = []
    v = 0.0
    while v <= maxv + step * 1e-9:
        ticks.append(round(v, 10))
        v += step
    if ticks[-1] < maxv - step * 1e-9:
        ticks.append(ticks[-1] + step)
    return ticks


def svg_open(title: str) -> list[str]:
    return [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" '
        f'viewBox="0 0 {W} {H}" font-family="Segoe UI, Helvetica, Arial, sans-serif">',
        f'<rect width="{W}" height="{H}" fill="#ffffff"/>',
        f'<text x="{W/2:.0f}" y="26" text-anchor="middle" font-size="16" '
        f'font-weight="600" fill="{COLORS["text"]}">{esc(title)}</text>',
    ]


def line_chart(path, title, subtitle, xlabels, series, ylabel, y_fmt="{:.0f}",
               y_max=None, legend_pos="top-right", annotations=None):
    """series: list of (name, color, values)"""
    all_vals = [v for _, _, vals in series for v in vals]
    top = y_max if y_max is not None else max(all_vals) * 1.15
    ticks = nice_ticks(top)
    ymax = ticks[-1]

    def xp(i):
        return ML + (PW * i / (len(xlabels) - 1) if len(xlabels) > 1 else PW / 2)

    def yp(v):
        return MT + PH - (v / ymax) * PH if ymax > 0 else MT + PH

    out = svg_open(title)
    out.append(f'<text x="{W/2:.0f}" y="42" text-anchor="middle" font-size="11" '
               f'fill="{COLORS["muted"]}">{esc(subtitle)}</text>')

    for t in ticks:
        y = yp(t)
        out.append(f'<line x1="{ML}" y1="{y:.1f}" x2="{ML+PW}" y2="{y:.1f}" '
                   f'stroke="{COLORS["grid"]}" stroke-width="1"/>')
        out.append(f'<text x="{ML-8}" y="{y+4:.1f}" text-anchor="end" font-size="11" '
                   f'fill="{COLORS["muted"]}">{esc(y_fmt.format(t))}</text>')

    out.append(f'<line x1="{ML}" y1="{MT+PH}" x2="{ML+PW}" y2="{MT+PH}" '
               f'stroke="{COLORS["axis"]}" stroke-width="1.2"/>')
    out.append(f'<line x1="{ML}" y1="{MT}" x2="{ML}" y2="{MT+PH}" '
               f'stroke="{COLORS["axis"]}" stroke-width="1.2"/>')

    for i, lab in enumerate(xlabels):
        out.append(f'<text x="{xp(i):.1f}" y="{MT+PH+20}" text-anchor="middle" '
                   f'font-size="11" fill="{COLORS["muted"]}">{esc(str(lab))}</text>')

    out.append(f'<text x="18" y="{MT+PH/2:.0f}" text-anchor="middle" font-size="12" '
               f'fill="{COLORS["text"]}" transform="rotate(-90 18 {MT+PH/2:.0f})">'
               f'{esc(ylabel)}</text>')

    for name, color, vals in series:
        pts = " ".join(f"{xp(i):.1f},{yp(v):.1f}" for i, v in enumerate(vals))
        out.append(f'<polyline points="{pts}" fill="none" stroke="{color}" '
                   f'stroke-width="2.2" stroke-linejoin="round" stroke-linecap="round"/>')
        for i, v in enumerate(vals):
            out.append(f'<circle cx="{xp(i):.1f}" cy="{yp(v):.1f}" r="4" fill="{color}"/>')

    if annotations:
        for (si, xi, text, dx, dy) in annotations:
            name, color, vals = series[si]
            out.append(f'<text x="{xp(xi)+dx:.1f}" y="{yp(vals[xi])+dy:.1f}" '
                       f'font-size="10" fill="{color}">{esc(text)}</text>')

    # legend
    lx = ML + PW - 150 if legend_pos.endswith("right") else ML + 12
    ly = MT + 10 if legend_pos.startswith("top") else MT + PH - 10 - 20 * len(series)
    for k, (name, color, _) in enumerate(series):
        yy = ly + k * 20
        out.append(f'<rect x="{lx}" y="{yy-9}" width="12" height="12" rx="2" fill="{color}"/>')
        out.append(f'<text x="{lx+18}" y="{yy+1}" font-size="11" '
                   f'fill="{COLORS["text"]}">{esc(name)}</text>')

    out.append("</svg>")
    path.write_text("\n".join(out) + "\n", encoding="utf-8")
    print("wrote", path)


def scatter_chart(path, title, subtitle, xlabel, ylabel, points, x_max=None, y_max=None):
    """points: list of (x, y, label)"""
    xtop = x_max if x_max is not None else max(p[0] for p in points) * 1.15
    ytop = y_max if y_max is not None else max(p[1] for p in points) * 1.15
    xticks = nice_ticks(xtop)
    yticks = nice_ticks(ytop)
    xmax, ymax = xticks[-1], yticks[-1]

    def xp(v):
        return ML + v / xmax * PW if xmax > 0 else ML

    def yp(v):
        return MT + PH - v / ymax * PH if ymax > 0 else MT + PH

    out = svg_open(title)
    out.append(f'<text x="{W/2:.0f}" y="42" text-anchor="middle" font-size="11" '
               f'fill="{COLORS["muted"]}">{esc(subtitle)}</text>')

    for t in xticks:
        x = xp(t)
        out.append(f'<line x1="{x:.1f}" y1="{MT}" x2="{x:.1f}" y2="{MT+PH}" '
                   f'stroke="{COLORS["grid"]}" stroke-width="1"/>')
        out.append(f'<text x="{x:.1f}" y="{MT+PH+20}" text-anchor="middle" font-size="11" '
                   f'fill="{COLORS["muted"]}">{t:g}</text>')
    for t in yticks:
        y = yp(t)
        out.append(f'<line x1="{ML}" y1="{y:.1f}" x2="{ML+PW}" y2="{y:.1f}" '
                   f'stroke="{COLORS["grid"]}" stroke-width="1"/>')
        out.append(f'<text x="{ML-8}" y="{y+4:.1f}" text-anchor="end" font-size="11" '
                   f'fill="{COLORS["muted"]}">{t:g}</text>')

    out.append(f'<line x1="{ML}" y1="{MT+PH}" x2="{ML+PW}" y2="{MT+PH}" '
               f'stroke="{COLORS["axis"]}" stroke-width="1.2"/>')
    out.append(f'<line x1="{ML}" y1="{MT}" x2="{ML}" y2="{MT+PH}" '
               f'stroke="{COLORS["axis"]}" stroke-width="1.2"/>')

    out.append(f'<text x="{ML+PW/2:.0f}" y="{H-16}" text-anchor="middle" font-size="12" '
               f'fill="{COLORS["text"]}">{esc(xlabel)}</text>')
    out.append(f'<text x="18" y="{MT+PH/2:.0f}" text-anchor="middle" font-size="12" '
               f'fill="{COLORS["text"]}" transform="rotate(-90 18 {MT+PH/2:.0f})">'
               f'{esc(ylabel)}</text>')

    for i, (x, y, lab) in enumerate(points):
        color = COLORS["tp"] if i < len(points) - 1 else COLORS["ws"]
        out.append(f'<circle cx="{xp(x):.1f}" cy="{yp(y):.1f}" r="5" fill="{color}" '
                   f'fill-opacity="0.85"/>')
        # label placement: alternate above / below to reduce collisions
        dy = -10 if i % 2 == 0 else 16
        anchor = "middle"
        out.append(f'<text x="{xp(x):.1f}" y="{yp(y)+dy:.1f}" text-anchor="{anchor}" '
                   f'font-size="10" fill="{COLORS["text"]}">{esc(lab)}</text>')

    out.append("</svg>")
    path.write_text("\n".join(out) + "\n", encoding="utf-8")
    print("wrote", path)


def main():
    # 1) 线程池并行加速比（同一进程内对比，串行基线 23.86 ms）
    threads = [1, 2, 4, 8, 16]
    tp = [23.86 / 23.39, 23.86 / 11.72, 23.86 / 6.00, 23.86 / 3.37, 23.86 / 3.08]
    ws = [23.86 / 22.67, 23.86 / 12.03, 23.86 / 6.07, 23.86 / 3.49, 23.86 / 3.13]
    line_chart(
        OUT / "pool_scaling.svg",
        "Thread pool speedup vs threads (uniform workload, 64 tasks x 0.3 ms)",
        "Serial baseline 23.86 ms; same-process comparison on i9-13900HX / WSL2",
        [str(t) for t in threads],
        [("ThreadPool", COLORS["tp"], [round(v, 2) for v in tp]),
         ("WorkStealingPool", COLORS["ws"], [round(v, 2) for v in ws])],
        "speedup (x)", y_fmt="{:.1f}x", y_max=8.0,
        annotations=[(0, 4, "7.75x", 0, -10), (1, 4, "7.62x", 0, 16)],
    )

    # 2) 多生产者提交耗时（越低越好）
    producers = [1, 2, 4, 8]
    line_chart(
        OUT / "pool_producers.svg",
        "Multi-producer submit time (8 workers, 500 empty tasks per producer)",
        "Lower is better; ThreadPool serializes on one global queue lock",
        [str(p) for p in producers],
        [("ThreadPool", COLORS["tp"], [7.23, 12.18, 26.19, 50.49]),
         ("WorkStealingPool", COLORS["ws"], [5.91, 7.70, 4.07, 4.38])],
        "elapsed (ms)", y_fmt="{:.0f} ms", y_max=55,
        annotations=[(1, 3, "4.38 ms", 54, 4), (0, 3, "50.49 ms", -58, 4)],
    )

    # 3) 推理服务：QPS vs p99 延迟（进程内，64 客户端）
    points = [
        (15.06, 7304, "batch=1"),
        (5.99, 26205, "batch=8"),
        (4.59, 37255, "batch=16"),
        (3.19, 52319, "batch=32"),
        (2.65, 57387, "batch=64"),
        (1.86, 70650, "batch=64, 2ms"),
    ]
    scatter_chart(
        OUT / "serving_qps_p99.svg",
        "Dynamic batching: QPS vs p99 latency (64 clients, in-process)",
        "RTX 4060 Laptop / CUDA 12.0; higher QPS and lower latency is better",
        "p99 latency (ms)", "QPS", points, x_max=17, y_max=80000,
    )

    # 4) 批窗口的延迟税（8 客户端）
    delays = [0, 0.5, 1, 2, 5, 10]
    p50 = [0.289, 0.878, 1.389, 2.440, 5.857, 11.006]
    line_chart(
        OUT / "serving_window.svg",
        "Batch window is a latency tax when concurrency is low (8 clients)",
        "max_batch=64 is never reached with 8 clients; p50 grows ~1 ms per 1 ms of window",
        [f"{d:g}" for d in delays],
        [("p50 latency (ms)", COLORS["ws"], p50)],
        "p50 latency (ms)", y_fmt="{:.0f} ms", y_max=12,
        legend_pos="top-left",
    )


if __name__ == "__main__":
    main()
