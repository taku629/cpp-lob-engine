#!/usr/bin/env python3
"""Generate crisp SVG benchmark charts from docs/benchmarks/results.json (zero dependencies)."""

import json
import math
import sys
from pathlib import Path


def make_grouped_bar_svg(title: str, subtitle: str, categories: list[str],
                         base_vals: list[float], pool_vals: list[float],
                         unit: str, out_path: Path, lower_is_better: bool = True) -> None:
    width, height = 820, 420
    margin_l, margin_r, margin_t, margin_b = 78, 30, 74, 82
    plot_w = width - margin_l - margin_r
    plot_h = height - margin_t - margin_b

    max_v = max(max(base_vals), max(pool_vals), 1.0) * 1.18
    # Nice rounded ceiling
    mag = 10 ** math.floor(math.log10(max_v))
    y_max = math.ceil(max_v / mag) * mag

    n = len(categories)
    group_w = plot_w / n
    bar_w = min(44.0, group_w * 0.30)
    gap = 8.0

    def y_px(v: float) -> float:
        return margin_t + plot_h * (1.0 - v / y_max)

    lines = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" viewBox="0 0 {width} {height}">',
        '<style>',
        '  text { font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif; fill: #1f2937; }',
        '  .title { font-size: 16px; font-weight: 700; }',
        '  .sub { font-size: 12px; fill: #4b5563; }',
        '  .axis { font-size: 11px; fill: #4b5563; }',
        '  .val { font-size: 11px; font-weight: 600; }',
        '  .cat { font-size: 12px; font-weight: 600; }',
        '</style>',
        f'<rect width="{width}" height="{height}" fill="#ffffff" rx="8"/>',
        f'<text x="{margin_l}" y="28" class="title">{title}</text>',
        f'<text x="{margin_l}" y="47" class="sub">{subtitle}</text>',
        # Legend
        f'<rect x="{width - 285}" y="18" width="12" height="12" fill="#94a3b8" rx="2"/>',
        f'<text x="{width - 268}" y="28" class="axis">BaselineBook (STL)</text>',
        f'<rect x="{width - 145}" y="18" width="12" height="12" fill="#2563eb" rx="2"/>',
        f'<text x="{width - 128}" y="28" class="axis">PoolBook (Zero-Alloc)</text>',
    ]

    # Grid lines
    for i in range(6):
        val = y_max * i / 5.0
        y = y_px(val)
        lines.append(f'<line x1="{margin_l}" y1="{y:.1f}" x2="{width - margin_r}" y2="{y:.1f}" stroke="#e5e7eb" stroke-width="1"/>')
        lbl = f'{val:.0f}' if y_max >= 10 else f'{val:.1f}'
        lines.append(f'<text x="{margin_l - 8}" y="{y + 4:.1f}" text-anchor="end" class="axis">{lbl}</text>')

    lines.append(f'<line x1="{margin_l}" y1="{margin_t + plot_h}" x2="{width - margin_r}" y2="{margin_t + plot_h}" stroke="#6b7280" stroke-width="1.5"/>')
    lines.append(f'<text x="20" y="{margin_t + plot_h / 2:.1f}" transform="rotate(-90 20 {margin_t + plot_h / 2:.1f})" text-anchor="middle" class="axis">{unit}</text>')

    for idx, cat in enumerate(categories):
        cx = margin_l + group_w * (idx + 0.5)
        bv, pv = base_vals[idx], pool_vals[idx]

        bx = cx - gap / 2 - bar_w
        by = y_px(bv)
        bh = margin_t + plot_h - by
        lines.append(f'<rect x="{bx:.1f}" y="{by:.1f}" width="{bar_w:.1f}" height="{max(bh, 1.0):.1f}" fill="#94a3b8" rx="3"/>')
        lines.append(f'<text x="{bx + bar_w / 2:.1f}" y="{by - 5:.1f}" text-anchor="middle" class="val" fill="#475569">{bv:.1f}</text>')

        px = cx + gap / 2
        py = y_px(pv)
        ph = margin_t + plot_h - py
        lines.append(f'<rect x="{px:.1f}" y="{py:.1f}" width="{bar_w:.1f}" height="{max(ph, 1.0):.1f}" fill="#2563eb" rx="3"/>')
        lines.append(f'<text x="{px + bar_w / 2:.1f}" y="{py - 5:.1f}" text-anchor="middle" class="val" fill="#1d4ed8">{pv:.1f}</text>')

        speedup = (bv / pv) if (lower_is_better and pv > 0) else (pv / bv if bv > 0 else 0)
        lines.append(f'<text x="{cx:.1f}" y="{margin_t + plot_h + 20}" text-anchor="middle" class="cat">{cat}</text>')
        lines.append(f'<text x="{cx:.1f}" y="{margin_t + plot_h + 38}" text-anchor="middle" class="sub">({speedup:.2f}x)</text>')

    lines.append('</svg>')
    out_path.write_text('\n'.join(lines), encoding='utf-8')


def main() -> None:
    if len(sys.argv) < 2:
        print("Usage: plot_benchmarks.py <results.json>")
        sys.exit(1)

    data = json.loads(Path(sys.argv[1]).read_text(encoding='utf-8'))
    out_dir = Path(sys.argv[1]).parent
    by_key = {(r["name"], r["engine"]): r for r in data["results"]}

    # 1. Depth scaling throughput chart
    depths = ["depth_500_per_side", "depth_5000_per_side", "depth_25000_per_side"]
    depth_labels = ["500 orders/side", "5,000 orders/side", "25,000 orders/side"]
    base_tput = [by_key[(d, "BaselineBook")]["throughput_mops"] for d in depths]
    pool_tput = [by_key[(d, "PoolBook")]["throughput_mops"] for d in depths]
    make_grouped_bar_svg(
        "Uninstrumented Throughput vs Book Depth (Higher is Better)",
        "400,000 realistic mixed L3 events (Add/Cancel/Modify/Match), -O3 -march=native",
        depth_labels,
        base_tput,
        pool_tput,
        "Throughput (M ops / sec)",
        out_dir / "throughput_vs_depth.svg",
        lower_is_better=False,
    )

    # 2. Mixed 1M latency percentiles chart
    m_base = by_key[("mixed_1m_depth2k", "BaselineBook")]
    m_pool = by_key[("mixed_1m_depth2k", "PoolBook")]
    pct_keys = ["p50_ns", "p90_ns", "p99_ns", "p999_ns"]
    pct_labels = ["p50", "p90", "p99", "p99.9"]
    make_grouped_bar_svg(
        "Per-Event Latency Percentiles — 1M Mixed L3 Workload (Lower is Better)",
        f"Includes steady_clock::now() overhead (~{data['clock_overhead_ns']:.1f} ns/call); depth = 2,000 orders/side",
        pct_labels,
        [m_base[k] for k in pct_keys],
        [m_pool[k] for k in pct_keys],
        "Latency (ns)",
        out_dir / "latency_percentiles.svg",
        lower_is_better=True,
    )
    print("Generated SVG charts in", out_dir)


if __name__ == "__main__":
    main()
