#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Draw the comparison charts from bench/run.sh results, in the style of rlsf's
README: violin plots of cost per free+allocate pair (one row per allocator,
one colour per size range), a code-size bar chart, and grouped bar charts for
cost per alignment, usable capacity and single-call tails. Plain SVG, no
dependencies.

Usage: plot.py DIR   (reads stress_{mixed,natural,align,capacity,tail}.json and
                      codesize.json from DIR; writes time_mixed.svg,
                      time_natural.svg, align.svg, capacity.svg, tail.svg,
                      size.svg, size_wasm.svg from codesize_wasm.json)
"""
import html
import json
import math
import os
import sys

FONT = "font-family='-apple-system, Segoe UI, Helvetica, Arial, sans-serif'"
INK = "#1d1d1f"
MUTED = "#6b6b70"
GRID = "#d4d4d8"
HIGHLIGHT = "memoman"
# One colour per size range (10), ordered small to large.
RANGE_COLORS = ["#d8433b", "#e3893a", "#c9a227", "#7fb03b", "#2fa37a",
                "#2a9fbf", "#3a6fd8", "#6c55d1", "#a64fc4", "#d2509a"]
DISPLAY = {"memoman": "memoman", "tlsf": "Conte TLSF", "rlsf": "rlsf", "o1heap": "o1heap",
           "umm": "umm_malloc", "dlmalloc": "dlmalloc"}


def esc(s):
    return html.escape(str(s), quote=True)


def nice_step(span, target_ticks=6):
    raw = span / target_ticks
    mag = 10 ** math.floor(math.log10(raw))
    for m in (1, 2, 2.5, 5, 10):
        if m * mag >= raw:
            return m * mag
    return 10 * mag


def quantile(sorted_vals, q):
    if not sorted_vals:
        return 0.0
    pos = q * (len(sorted_vals) - 1)
    i = int(pos)
    frac = pos - i
    if i + 1 < len(sorted_vals):
        return sorted_vals[i] * (1 - frac) + sorted_vals[i + 1] * frac
    return sorted_vals[i]


def kde(samples, lo, hi, points=96):
    """Gaussian KDE (Silverman bandwidth) evaluated on [lo, hi]."""
    n = len(samples)
    s = sorted(samples)
    mean = sum(s) / n
    sd = math.sqrt(sum((x - mean) ** 2 for x in s) / max(n - 1, 1))
    iqr = quantile(s, 0.75) - quantile(s, 0.25)
    spread = min(sd, iqr / 1.34) if iqr > 0 else sd
    bw = max(0.9 * spread * n ** -0.2, (hi - lo) / 400, 0.25)
    xs = [lo + (hi - lo) * i / (points - 1) for i in range(points)]
    # Bin the samples first so evaluation stays fast for thousands of samples.
    bins = {}
    for x in s:
        k = round(x / (bw / 4))
        bins[k] = bins.get(k, 0) + 1
    centers = [(k * bw / 4, c) for k, c in bins.items()]
    ys = []
    for x in xs:
        acc = 0.0
        for c, w in centers:
            z = (x - c) / bw
            if -4 < z < 4:
                acc += w * math.exp(-0.5 * z * z)
        ys.append(acc)
    return xs, ys


def violin_svg(data, title_note):
    allocs = data["allocators"]
    ranges = data["ranges"]
    # x range: cover every allocator's 99th percentile; longer tails are clipped.
    p99s = []
    for a in allocs:
        for r in a["ranges"]:
            if "samples" in r:
                p99s.append(quantile(sorted(r["samples"]), 0.99))
    xmax_raw = max(p99s) * 1.05
    step = nice_step(xmax_raw)
    xmax = math.ceil(xmax_raw / step) * step

    row_h, left, right, top = 46, 170, 30, 20
    width = 1100
    plot_w = width - left - right
    plot_h = row_h * len(allocs)
    legend_y = top + plot_h + 62
    height = legend_y + 70
    sx = lambda v: left + plot_w * max(0.0, min(v, xmax)) / xmax

    out = [f"<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 {width} {height}' width='{width}' height='{height}' {FONT}>",
           f"<rect width='{width}' height='{height}' fill='#ffffff'/>",
           f"<rect x='{left}' y='{top}' width='{plot_w}' height='{plot_h}' fill='none' stroke='{INK}' stroke-width='1'/>"]
    v = 0.0
    while v <= xmax + 1e-9:
        x = sx(v)
        out.append(f"<line x1='{x:.1f}' y1='{top}' x2='{x:.1f}' y2='{top + plot_h}' stroke='{GRID}' stroke-dasharray='2 4'/>")
        out.append(f"<text x='{x:.1f}' y='{top + plot_h + 18}' font-size='13' fill='{INK}' text-anchor='middle'>{v:g}</text>")
        v += step
    out.append(f"<text x='{left + plot_w / 2:.1f}' y='{top + plot_h + 40}' font-size='13' fill='{INK}' text-anchor='middle'>"
               f"TSC ticks per free + allocate pair ({data['tsc_hz'] / 1e9:.2f} GHz reference clock)</text>")

    for i, a in enumerate(allocs):
        cy = top + row_h * i + row_h / 2
        bold = " font-weight='700'" if a["name"] == HIGHLIGHT else ""
        mark = "" if a["honors_align"] or data.get("align") == "natural" else " *"
        out.append(f"<line x1='{left - 6}' y1='{cy:.1f}' x2='{left + plot_w}' y2='{cy:.1f}' stroke='{GRID}' stroke-dasharray='2 4'/>")
        out.append(f"<text x='{left - 12}' y='{cy + 5:.1f}' font-size='14' fill='{INK}' text-anchor='end'{bold}>{esc(a['name'] + mark)}</text>")
        for j, r in enumerate(a["ranges"]):
            if "samples" not in r:
                continue
            # Trim each violin to its 0.5-99.5 percentiles (outliers such as
            # interrupts would otherwise stretch a hairline to the axis end).
            ordered = sorted(r["samples"])
            lo = max(quantile(ordered, 0.005), 0.0)
            hi = min(quantile(ordered, 0.995), xmax)
            samples = [x for x in ordered if lo <= x <= hi]
            if hi - lo < 1e-6:
                hi = lo + 1
            xs, ys = kde(samples, lo, hi)
            peak = max(ys) or 1.0
            half = row_h * 0.42
            upper = [(sx(x), cy - half * y / peak) for x, y in zip(xs, ys)]
            lower = [(sx(x), cy + half * y / peak) for x, y in reversed(list(zip(xs, ys)))]
            pts = " ".join(f"{x:.1f},{y:.1f}" for x, y in upper + lower)
            color = RANGE_COLORS[j % len(RANGE_COLORS)]
            out.append(f"<polygon points='{pts}' fill='{color}' fill-opacity='0.42' stroke='{color}' stroke-opacity='0.8' stroke-width='0.6'/>")
            mx = sx(r["median"])
            out.append(f"<line x1='{mx:.1f}' y1='{cy - 5:.1f}' x2='{mx:.1f}' y2='{cy + 5:.1f}' stroke='{INK}' stroke-opacity='0.55' stroke-width='1'/>")

    # Legend: size ranges.
    lx = left
    out.append(f"<text x='{left - 12}' y='{legend_y + 4}' font-size='12' fill='{MUTED}' text-anchor='end'>request size (B)</text>")
    for j, (lo, hi) in enumerate(ranges):
        color = RANGE_COLORS[j % len(RANGE_COLORS)]
        out.append(f"<rect x='{lx}' y='{legend_y - 7}' width='12' height='12' fill='{color}' fill-opacity='0.6' stroke='{color}'/>")
        out.append(f"<text x='{lx + 17}' y='{legend_y + 4}' font-size='12' fill='{INK}'>{lo}–{hi}</text>")
        lx += 88
    notes = [f"{esc(data['cpu'])} · {data['arena_bytes'] // 1024} KiB arena, up to 256 live blocks · {esc(title_note)}"]
    if data.get("align") != "natural" and any(not a["honors_align"] for a in allocs):
        notes.append("* ignores the requested alignment (no aligned-allocation API), so it does less work")
    if any(a["name"].startswith("glibc") for a in allocs):
        notes.append("glibc malloc uses its own heap and thread cache, not the arena: a reference, not a like-for-like competitor")
    for k, n in enumerate(notes):
        out.append(f"<text x='{left}' y='{legend_y + 28 + 16 * k}' font-size='12' fill='{MUTED}'>{n}</text>")
    out.append("</svg>")
    return "\n".join(out), height


def size_svg(sizes):
    rows = sorted(sizes["allocators"], key=lambda a: a["code_bytes"])
    row_h, left, right, top = 40, 170, 90, 16
    width = 1100
    plot_w = width - left - right
    plot_h = row_h * len(rows)
    xmax_raw = max(a["code_bytes"] for a in rows) * 1.02
    step = nice_step(xmax_raw)
    xmax = math.ceil(xmax_raw / step) * step
    height = top + plot_h + 78
    sx = lambda v: left + plot_w * v / xmax
    out = [f"<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 {width} {height}' width='{width}' height='{height}' {FONT}>",
           f"<rect width='{width}' height='{height}' fill='#ffffff'/>",
           f"<line x1='{left}' y1='{top}' x2='{left}' y2='{top + plot_h}' stroke='{INK}'/>",
           f"<line x1='{left}' y1='{top + plot_h}' x2='{left + plot_w}' y2='{top + plot_h}' stroke='{INK}'/>"]
    v = 0.0
    while v <= xmax + 1e-9:
        x = sx(v)
        out.append(f"<line x1='{x:.1f}' y1='{top + plot_h}' x2='{x:.1f}' y2='{top + plot_h + 5}' stroke='{INK}'/>")
        out.append(f"<text x='{x:.1f}' y='{top + plot_h + 20}' font-size='13' fill='{INK}' text-anchor='middle'>{v:g}</text>")
        v += step
    out.append(f"<text x='{left + plot_w / 2:.1f}' y='{top + plot_h + 42}' font-size='13' fill='{INK}' text-anchor='middle'>"
               f"Code bytes linked for init + allocate + free</text>")
    for i, a in enumerate(rows):
        name = DISPLAY.get(a["key"], a["key"])
        y = top + row_h * i + 7
        is_us = a["key"] == HIGHLIGHT
        color = "#8a4b72" if is_us else "#a39282"
        bold = " font-weight='700'" if is_us else ""
        out.append(f"<rect x='{left}' y='{y}' width='{sx(a['code_bytes']) - left:.1f}' height='{row_h - 14}' fill='{color}'/>")
        out.append(f"<text x='{left - 12}' y='{y + (row_h - 14) / 2 + 5:.1f}' font-size='14' fill='{INK}' text-anchor='end'{bold}>{esc(name)}</text>")
        out.append(f"<text x='{sx(a['code_bytes']) + 8:.1f}' y='{y + (row_h - 14) / 2 + 5:.1f}' font-size='14' fill='{INK}'>{a['code_bytes']}</text>")
    out.append(f"<text x='{left}' y='{top + plot_h + 64}' font-size='12' fill='{MUTED}'>"
               f"{esc(sizes['arch'])}, {esc(sizes['compiler'])}, -O2, unused code removed by the linker (--gc-sections)"
               + ("; rlsf: release build, LTO" if any(a["key"] == "rlsf" for a in rows) else "")
               + ("; libc linked statically" if sizes["arch"] == "wasm32" else "") + "</text>")
    out.append("</svg>")
    return "\n".join(out)


def grouped_bars_svg(rows, series, colors, xlabel, notes, fmt="{:.0f}", xmax=None):
    """Horizontal grouped bars: rows = [(name, [value or None per series])]."""
    n = len(series)
    bar_h, gap = 11, 14
    row_h = bar_h * n + gap
    left, right, top = 170, 70, 16
    width = 1100
    plot_w = width - left - right
    plot_h = row_h * len(rows)
    if xmax is None:
        xmax_raw = max(v for _, vals in rows for v in vals if v is not None) * 1.04
        step = nice_step(xmax_raw)
        xmax = math.ceil(xmax_raw / step) * step
    else:
        step = nice_step(xmax)
    legend_y = top + plot_h + 64
    height = legend_y + 24 + 16 * len(notes) + 8
    sx = lambda v: left + plot_w * max(0.0, min(v, xmax)) / xmax
    out = [f"<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 {width} {height}' width='{width}' height='{height}' {FONT}>",
           f"<rect width='{width}' height='{height}' fill='#ffffff'/>"]
    v = 0.0
    while v <= xmax + 1e-9:
        x = sx(v)
        out.append(f"<line x1='{x:.1f}' y1='{top}' x2='{x:.1f}' y2='{top + plot_h}' stroke='{GRID}' stroke-dasharray='2 4'/>")
        out.append(f"<text x='{x:.1f}' y='{top + plot_h + 18}' font-size='13' fill='{INK}' text-anchor='middle'>{v:g}</text>")
        v += step
    out.append(f"<line x1='{left}' y1='{top}' x2='{left}' y2='{top + plot_h}' stroke='{INK}'/>")
    out.append(f"<line x1='{left}' y1='{top + plot_h}' x2='{left + plot_w}' y2='{top + plot_h}' stroke='{INK}'/>")
    out.append(f"<text x='{left + plot_w / 2:.1f}' y='{top + plot_h + 40}' font-size='13' fill='{INK}' text-anchor='middle'>{esc(xlabel)}</text>")
    for i, (name, vals) in enumerate(rows):
        y0 = top + row_h * i + gap / 2
        bold = " font-weight='700'" if name == HIGHLIGHT else ""
        out.append(f"<text x='{left - 12}' y='{y0 + bar_h * n / 2 + 5:.1f}' font-size='14' fill='{INK}' text-anchor='end'{bold}>{esc(name)}</text>")
        for j, val in enumerate(vals):
            if val is None:
                continue
            y = y0 + bar_h * j
            out.append(f"<rect x='{left}' y='{y:.1f}' width='{sx(val) - left:.1f}' height='{bar_h - 1}' fill='{colors[j]}'/>")
            label = fmt.format(val) + ("+" if val > xmax else "")
            out.append(f"<text x='{sx(val) + 5:.1f}' y='{y + bar_h - 2:.1f}' font-size='10' fill='{MUTED}'>{label}</text>")
    lx = left
    for j, name in enumerate(series):
        out.append(f"<rect x='{lx}' y='{legend_y - 9}' width='12' height='12' fill='{colors[j]}'/>")
        out.append(f"<text x='{lx + 17}' y='{legend_y + 2}' font-size='12' fill='{INK}'>{esc(name)}</text>")
        lx += 17 + 8 * len(name) + 24
    for k, note in enumerate(notes):
        out.append(f"<text x='{left}' y='{legend_y + 24 + 16 * k}' font-size='12' fill='{MUTED}'>{esc(note)}</text>")
    out.append("</svg>")
    return "\n".join(out)


def align_svg(data):
    aligns = data["aligns"]
    rows = []
    for a in data["allocators"]:
        mark = "" if a["honors_align"] else " *"
        rows.append((a["name"] + mark, [b["mean_median"] for b in a["by_align"]]))
    notes = [f"{data['cpu']} · mean over the 10 size ranges (1–255 B) of the median TSC ticks per free + allocate pair",
             "* ignores the requested alignment (no aligned-allocation API), so it does less work"]
    return grouped_bars_svg(rows, [f"{x} B aligned" for x in aligns], ["#7fb03b", "#2a9fbf", "#6c55d1"],
                            "TSC ticks per free + allocate pair (lower is better)", notes)


def capacity_svg(data):
    first = data["allocators"][0]["capacity"]
    series = [f"{c['min']}–{c['max']} B" for c in first]
    rows = [(a["name"], [None if c["init_failed"] else c["fill_pct"] for c in a["capacity"]]) for a in data["allocators"]]
    ctl = ", ".join(f"{a['name']} {a['control_bytes']}" for a in data["allocators"] if a["control_bytes"])
    notes = [f"Random sizes from each range allocated under a fixed total {data['arena_bytes'] // 1024} KiB budget "
             "until the first failure; bar = requested bytes / total budget",
             f"Control bytes (inside pool except rlsf's externally deducted control): {ctl}"]
    colors = ["#d8433b", "#e3893a", "#c9a227", "#2fa37a", "#3a6fd8", "#a64fc4"]
    return grouped_bars_svg(rows, series, colors, "% of total budget handed out before the first failure (higher is better)",
                            notes, fmt="{:.1f}", xmax=100)


def tail_svg(data):
    qs = [("p50", "p50"), ("p99", "p99"), ("p999", "p99.9"), ("p9999", "p99.99")]
    rows = [(a["name"], [a["tail"]["alloc"][k] for k, _ in qs]) for a in data["allocators"] if a.get("tail")]
    t = next(a["tail"] for a in data["allocators"] if a.get("tail"))
    notes = [f"{data['cpu']} · single allocate calls, 16–1023 B, random alignment 4–32 B, arena ~50% full; "
             f"{t['ops']:,} calls per allocator",
             f"Timer overhead ({data['timer_overhead']} ticks) subtracted; the TSC advances in steps of "
             f"{data['tsc_step']} ticks, so values are quantized. p99.99 is the slowest 200 calls: indicative only"]
    colors = ["#c7d7e8", "#7fa6cc", "#3a6fd8", "#1d3f8a"]
    return grouped_bars_svg(rows, [n for _, n in qs], colors, "TSC ticks per allocate call (lower is better)", notes)


def mean_median(ranges):
    return round(sum(r["median"] for r in ranges) / len(ranges), 1)


def timing(d):
    """Per allocator: mean of the range medians (plain, mixed, per alignment) and allocate tails, in ticks.
    Noisy on shared runners, so the dashboard compares memoman with rlsf from the same run."""
    out = {}
    def load(mode):
        path = os.path.join(d, f"stress_{mode}.json")
        if not os.path.exists(path):
            return []
        with open(path) as f:
            return json.load(f)["allocators"]
    for mode in ("natural", "mixed"):
        for a in load(mode):
            out.setdefault(a["name"], {})[mode] = mean_median(a["ranges"])
    for a in load("align"):
        for b in a["by_align"]:
            out.setdefault(a["name"], {})[f"align{b['align']}"] = mean_median(b["ranges"])
    for a in load("tail"):
        t = out.setdefault(a["name"], {})
        t["alloc_p99"], t["alloc_p999"] = a["tail"]["alloc"]["p99"], a["tail"]["alloc"]["p999"]
    return out


def bench_metrics(d):
    """Comparison metrics as one example-style JSON line for the dashboard. Everything but `timing` is
    deterministic per compiler (scripts/compare_results.py diffs it; it ignores `timing`)."""
    out = {"example": "bench", "memoman_flags": os.environ.get("MEMOMAN_CFLAGS", "")}
    path = os.path.join(d, "codesize.json")
    if os.path.exists(path):
        with open(path) as f:
            out["code_bytes"] = {DISPLAY.get(a["key"], a["key"]): a["code_bytes"] for a in json.load(f)["allocators"]}
    path = os.path.join(d, "codesize_wasm.json")
    if os.path.exists(path):
        with open(path) as f:
            out["code_bytes_wasm"] = {DISPLAY.get(a["key"], a["key"]): a["code_bytes"] for a in json.load(f)["allocators"]}
    path = os.path.join(d, "stress_capacity.json")
    if os.path.exists(path):
        with open(path) as f:
            cap = json.load(f)
        out["control_bytes"] = {a["name"]: a["control_bytes"] for a in cap["allocators"]}
        out["fill_pct"] = {a["name"]: {f"{c['min']}-{c['max']}": c["fill_pct"] for c in a["capacity"]}
                           for a in cap["allocators"]}
    out["timing"] = timing(d)
    return out


def main(argv):
    if len(argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    d = argv[1]
    notes = {"mixed": "random alignment 4/8/16/32 B (as in rlsf's benchmark)",
             "natural": "natural alignment only (plain malloc/free)"}
    for mode in ("mixed", "natural"):
        path = os.path.join(d, f"stress_{mode}.json")
        if not os.path.exists(path):
            continue
        with open(path) as f:
            data = json.load(f)
        svg, _ = violin_svg(data, notes[mode])
        with open(os.path.join(d, f"time_{mode}.svg"), "w") as f:
            f.write(svg + "\n")
    for mode, draw in (("align", align_svg), ("capacity", capacity_svg), ("tail", tail_svg)):
        path = os.path.join(d, f"stress_{mode}.json")
        if os.path.exists(path):
            with open(path) as f:
                svg = draw(json.load(f))
            with open(os.path.join(d, f"{mode}.svg"), "w") as f:
                f.write(svg + "\n")
    with open(os.path.join(d, "bench_metrics.json"), "w") as f:
        f.write(json.dumps(bench_metrics(d), separators=(",", ":")) + "\n")
    for src, dst in (("codesize.json", "size.svg"), ("codesize_wasm.json", "size_wasm.svg")):
        path = os.path.join(d, src)
        if os.path.exists(path):
            with open(path) as f:
                sizes = json.load(f)
            with open(os.path.join(d, dst), "w") as f:
                f.write(size_svg(sizes) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
