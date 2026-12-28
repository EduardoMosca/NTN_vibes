#!/usr/bin/env python3
"""Gera as 4 figuras IEEE (PNG 300 DPI + PDF vetorial) em docs/figures/.

Lê os logs reais de validação:
  - logs/m3a_ping.log
  - logs/m3_telemetry.csv / logs/m3_ping.log
  - logs/m4_telemetry.csv / logs/m4_ping.log
  - logs/bench_cpu_vs_opencl.csv (ou fallback via --bench-csv)
"""

from __future__ import annotations

import argparse
import csv
import math
import os
import re
from pathlib import Path

os.environ.setdefault("MPLCONFIGDIR", "/tmp/matplotlib_ntn5g")

import matplotlib as mpl
import matplotlib.pyplot as plt
import numpy as np

# Estilo IEEE limpo e legível
mpl.rcParams.update(
    {
        "font.family": "DejaVu Sans",
        "font.size": 9.5,
        "axes.titlesize": 10.5,
        "axes.titleweight": "bold",
        "axes.labelsize": 9.5,
        "legend.fontsize": 8.2,
        "xtick.labelsize": 8.5,
        "ytick.labelsize": 8.5,
        "axes.grid": True,
        "grid.alpha": 0.28,
        "grid.linestyle": "--",
        "grid.linewidth": 0.6,
        "axes.spines.top": False,
        "axes.spines.right": False,
        "savefig.dpi": 300,
        "pdf.fonttype": 42,
        "ps.fonttype": 42,
    }
)

# Paleta colorblind-safe (Okabe-Ito adaptada)
C_BLUE = "#0072B2"
C_ORANGE = "#D55E00"
C_GREEN = "#009E73"
C_PURPLE = "#CC79A7"
C_CYAN = "#56B4E9"
C_AMBER = "#E69F00"
C_DARK = "#2B2B2B"
C_GRAY = "#6B7280"

DL_FREQ_HZ = 2185.0e6


def fspl_db(slant_range_m: float, freq_hz: float = DL_FREQ_HZ) -> float:
    return 20.0 * math.log10(max(slant_range_m, 1.0)) + 20.0 * math.log10(freq_hz) - 147.55


def compute_safe_dl_weights(e1: float, r1_m: float, e2: float, r2_m: float, min_e: float = 20.0) -> tuple[float, float]:
    v1, v2 = e1 >= min_e, e2 >= min_e
    if not v1 and not v2:
        return 0.0, 0.0
    if v1 and not v2:
        return 1.0, 0.0
    if not v1 and v2:
        return 0.0, 1.0
    f1, f2 = fspl_db(r1_m), fspl_db(r2_m)
    m = min(f1, f2)
    a1, a2 = 10.0 ** (-(f1 - m) / 20.0), 10.0 ** (-(f2 - m) / 20.0)
    s = a1 + a2
    if s > 1.0:
        a1 /= s
        a2 /= s
    return a1, a2


def parse_ping_rtts(path: Path) -> list[float]:
    rtts: list[float] = []
    if not path.exists():
        return rtts
    for line in path.read_text(encoding="utf-8", errors="ignore").splitlines():
        m = re.search(r"(?:time|tempo)=([0-9.]+)\s*ms", line)
        if m:
            rtts.append(float(m.group(1)))
    return rtts


def read_csv_rows(path: Path) -> list[dict[str, float]]:
    rows: list[dict[str, float]] = []
    with path.open("r", encoding="utf-8", newline="") as f:
        for r in csv.DictReader(f):
            parsed: dict[str, float] = {}
            for k, v in r.items():
                try:
                    parsed[k] = float(v)
                except (TypeError, ValueError):
                    parsed[k] = float("nan")
            rows.append(parsed)
    return rows


def save_fig(fig: plt.Figure, out_dir: Path, stem: str) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    fig.savefig(out_dir / f"{stem}.png", bbox_inches="tight", dpi=300)
    fig.savefig(out_dir / f"{stem}.pdf", bbox_inches="tight")
    plt.close(fig)


def plot_fig1_rtt(log_dir: Path, out_dir: Path) -> None:
    m3a_rtts = parse_ping_rtts(log_dir / "m3a_ping.log")
    m3b_rtts = parse_ping_rtts(log_dir / "m3_ping.log")
    m4_rtts = parse_ping_rtts(log_dir / "m4_ping.log")

    labels = [
        "M1\nTerrestre\n(n=10)*",
        "M2\nLEO Estático\n(n=10)*",
        f"M3A\nLEO Dinâmico\nsem ISL (n={len(m3a_rtts)})",
        f"M3B\nLEO Dinâmico\nns-3 ISL (n={len(m3b_rtts)})",
        f"M4\nDual-Sat\nns-3 ISL (n={len(m4_rtts)})",
    ]
    means = [11.97, 17.243, float(np.mean(m3a_rtts)), float(np.mean(m3b_rtts)), float(np.mean(m4_rtts))]
    colors = [C_GRAY, C_CYAN, C_GREEN, C_BLUE, C_ORANGE]
    # Para M1/M2 temos apenas a média validada; para M3A/M3B/M4 usamos desvio-padrão e min-max reais.
    stds = [0.0, 0.0, float(np.std(m3a_rtts)), float(np.std(m3b_rtts)), float(np.std(m4_rtts))]
    mins = [np.nan, np.nan, float(np.min(m3a_rtts)), float(np.min(m3b_rtts)), float(np.min(m4_rtts))]
    maxs = [np.nan, np.nan, float(np.max(m3a_rtts)), float(np.max(m3b_rtts)), float(np.max(m4_rtts))]

    fig, ax = plt.subplots(figsize=(7.2, 4.1))
    x = np.arange(len(labels))
    bars = ax.bar(x, means, width=0.58, color=colors, edgecolor=C_DARK, linewidth=0.7, zorder=3)
    for idx in (0, 1):
        bars[idx].set_hatch("//")

    # Min-max whiskers + ±1 SD markers for M3A, M3B, M4
    for idx, rtts in [(2, m3a_rtts), (3, m3b_rtts), (4, m4_rtts)]:
        ax.plot([idx, idx], [mins[idx], maxs[idx]], color=C_DARK, linewidth=1.2, zorder=4)
        ax.plot([idx - 0.1, idx + 0.1], [mins[idx], mins[idx]], color=C_DARK, linewidth=1.2, zorder=4)
        ax.plot([idx - 0.1, idx + 0.1], [maxs[idx], maxs[idx]], color=C_DARK, linewidth=1.2, zorder=4)
        jitter = np.linspace(-0.14, 0.14, len(rtts))
        ax.scatter(
            idx + jitter, rtts, s=11, color="#111827", alpha=0.22, edgecolors="none", zorder=4,
            label="Amostras ICMP individuais" if idx == 2 else None,
        )

    # Labels
    for i, val in enumerate(means):
        if i in (0, 1):
            y_txt = val + 8.0
            txt = f"{val:.2f} ms"
        else:
            y_txt = maxs[i] + 10.0
            txt = f"μ={val:.1f} ms\n(σ={stds[i]:.1f})"
        ax.text(i, y_txt, txt, ha="center", va="bottom", fontsize=8.0, fontweight="bold", color=C_DARK)

    # Anotação +5.27 ms entre M1 e M2 (sem tocar no texto "17.24 ms")
    ax.annotate(
        "+5.27 ms\n(2×2.525 ms)",
        xy=(1.0, 39.0),
        xytext=(0.55, 84.0),
        ha="center",
        fontsize=7.6,
        color=C_BLUE,
        arrowprops=dict(arrowstyle="->", color=C_BLUE, lw=0.9),
    )

    ax.set_xticks(x)
    ax.set_xticklabels(labels)
    ax.set_ylabel("RTT Ponta a Ponta ICMP (ms)")
    ax.set_ylim(0, max(maxs[2:]) * 1.24)
    ax.set_title("Comparação de RTT nos Marcos M1–M4 (0% Perda de Pacotes em Todos)")

    # Legenda fora da área de dados
    from matplotlib.patches import Patch
    from matplotlib.lines import Line2D
    handles = [
        Patch(facecolor=C_GRAY, edgecolor=C_DARK, hatch="//", label="*Média validada (sem log bruto)"),
        Line2D([0], [0], color=C_DARK, lw=1.2, marker="_", markersize=8, label="Faixa mín–máx medida"),
        Line2D([0], [0], marker="o", color="w", markerfacecolor="#111827", alpha=0.45, markersize=5, label="Amostras ICMP individuais"),
    ]
    ax.legend(handles=handles, loc="upper center", bbox_to_anchor=(0.5, -0.22), ncol=3, frameon=False)
    save_fig(fig, out_dir, "fig1_rtt_comparison")


def plot_fig2_m3(log_dir: Path, out_dir: Path) -> None:
    rows = read_csv_rows(log_dir / "m3_telemetry.csv")
    t0 = rows[0]["timestamp"]
    t = np.array([r["timestamp"] - t0 for r in rows])
    elev = np.array([r["elevation_deg"] for r in rows])
    rng_km = np.array([r["slant_range_m"] / 1000.0 for r in rows])
    dop_khz = np.array([r["doppler_dl_hz"] / 1000.0 for r in rows])
    isl_ms = np.array([r["isl_delay_ms"] for r in rows])
    rtt_ms = np.array([r["rtt_ms"] for r in rows])

    fig, axes = plt.subplots(3, 1, figsize=(7.2, 7.1), sharex=True)

    # (a) Elevação e Slant Range
    ax = axes[0]
    l1 = ax.plot(t, elev, color=C_BLUE, lw=2.0, label="Elevação (°)")
    ax.set_ylabel("Elevação (°)", color=C_BLUE)
    ax.tick_params(axis="y", labelcolor=C_BLUE)
    ax.set_ylim(60, 93)
    ax2 = ax.twinx()
    ax2.spines["top"].set_visible(False)
    l2 = ax2.plot(t, rng_km, color=C_ORANGE, lw=1.8, ls="--", label="Slant range (km)")
    ax2.set_ylabel("Slant Range (km)", color=C_ORANGE)
    ax2.tick_params(axis="y", labelcolor=C_ORANGE)
    ax2.grid(False)
    ax.set_title("Passagem LEO Dinâmica — Marco 3B (OpenCL 3.0 + ns-3.43 3-hop ISL, 45/45 pings)")
    lines = l1 + l2
    ax.legend(lines, [ln.get_label() for ln in lines], loc="upper center", bbox_to_anchor=(0.5, 1.02), ncol=2, frameon=True, facecolor="white", edgecolor="#E5E7EB")

    # (b) Doppler DL
    ax = axes[1]
    ax.plot(t, dop_khz, color=C_GREEN, lw=2.0, label="Doppler DL (2185 MHz)")
    ax.axhline(0.0, color=C_GRAY, lw=0.9, ls=":")
    z_idx = int(np.argmin(np.abs(dop_khz)))
    ax.scatter([t[z_idx]], [dop_khz[z_idx]], color=C_ORANGE, s=36, zorder=5)
    ax.annotate(
        f"Zênite ≈ {elev[z_idx]:.1f}°\n(t={t[z_idx]:.0f} s)",
        xy=(t[z_idx], dop_khz[z_idx]),
        xytext=(t[z_idx] + 3.5, dop_khz[z_idx] + 5.0),
        fontsize=8.0,
        arrowprops=dict(arrowstyle="->", color=C_ORANGE, lw=0.9),
    )
    ax.set_ylabel("Doppler DL (kHz)")
    ax.legend(loc="upper right", frameon=True, facecolor="white", edgecolor="#E5E7EB")

    # (c) Atraso ISL e RTT
    ax = axes[2]
    l3 = ax.plot(t, rtt_ms, color=C_BLUE, lw=1.2, alpha=0.55, marker="o", ms=3.2, label="RTT medido (ms)")
    kernel = np.ones(5) / 5.0
    rtt_ma = np.convolve(rtt_ms, kernel, mode="same")
    # Corrige bordas com média parcial
    for k in range(2):
        rtt_ma[k] = float(np.mean(rtt_ms[: k + 3]))
        rtt_ma[-(k + 1)] = float(np.mean(rtt_ms[-(k + 3) :]))
    l4 = ax.plot(t, rtt_ma, color=C_DARK, lw=2.0, label="RTT média móvel (5 amostras)")
    ax.set_ylabel("RTT ICMP (ms)")
    ax.set_xlabel("Tempo na passagem (s)")
    ax3 = ax.twinx()
    ax3.spines["top"].set_visible(False)
    l5 = ax3.plot(t, isl_ms, color=C_ORANGE, lw=1.8, ls="-.", label="Atraso ISL one-way (ms)")
    ax3.set_ylabel("ISL one-way (ms)", color=C_ORANGE)
    ax3.tick_params(axis="y", labelcolor=C_ORANGE)
    ax3.set_ylim(0, max(isl_ms) * 1.45)
    ax3.grid(False)
    lines = l3 + l4 + l5
    ax.legend(lines, [ln.get_label() for ln in lines], loc="upper center", bbox_to_anchor=(0.5, -0.27), ncol=3, frameon=False)

    fig.tight_layout(h_pad=0.9)
    save_fig(fig, out_dir, "fig2_leo_pass_m3")


def plot_fig3_m4(log_dir: Path, out_dir: Path) -> None:
    rows = read_csv_rows(log_dir / "m4_telemetry.csv")
    t0 = rows[0]["timestamp"]
    t = np.array([r["timestamp"] - t0 for r in rows])
    e1 = np.array([r["sat1_elev_deg"] for r in rows])
    e2 = np.array([r["sat2_elev_deg"] for r in rows])
    r1 = np.array([r["sat1_range_m"] for r in rows])
    r2 = np.array([r["sat2_range_m"] for r in rows])
    isl_ms = np.array([r["isl_delay_ms"] for r in rows])
    rtt_ms = np.array([r["rtt_ms"] for r in rows])

    w_pairs = [compute_safe_dl_weights(a, b, c, d) for a, b, c, d in zip(e1, r1, e2, r2)]
    w1 = np.array([p[0] for p in w_pairs])
    w2 = np.array([p[1] for p in w_pairs])
    w_sum = w1 + w2

    cross_idx = int(np.argmin(np.abs(e1 - e2)))
    t_cross = t[cross_idx]

    fig, axes = plt.subplots(3, 1, figsize=(7.2, 7.2), sharex=True)

    # (a) Elevações
    ax = axes[0]
    ax.plot(t, e1, color=C_BLUE, lw=2.1, label="LEO-SAT-01 (PCI=1, descendo)")
    ax.plot(t, e2, color=C_ORANGE, lw=2.1, label="LEO-SAT-02 (PCI=2, subindo)")
    ax.axvline(t_cross, color=C_GRAY, lw=1.0, ls=":")
    ax.scatter([t_cross], [e1[cross_idx]], color=C_DARK, s=40, zorder=5)
    ax.annotate(
        f"Cruzamento ≈ {e1[cross_idx]:.1f}°\n(t={t_cross:.0f} s)",
        xy=(t_cross, e1[cross_idx]),
        xytext=(t_cross - 14.0, e1[cross_idx] + 12.0),
        fontsize=8.0,
        arrowprops=dict(arrowstyle="->", color=C_DARK, lw=0.9),
    )
    ax.set_ylabel("Elevação (°)")
    ax.set_title("Cruzamento Dual-Satélite — Marco 4 (ns-sat-1 + ns-sat-2 + XnAP via ISL, 60/60 pings)")
    ax.legend(loc="upper right", frameon=True, facecolor="white", edgecolor="#E5E7EB")

    # (b) Pesos DL w1 / w2 e invariante w1 + w2 <= 1.0
    ax = axes[1]
    ax.plot(t, w1, color=C_BLUE, lw=2.0, label="Peso DL w1 (LEO-SAT-01)")
    ax.plot(t, w2, color=C_ORANGE, lw=2.0, label="Peso DL w2 (LEO-SAT-02)")
    ax.plot(t, w_sum, color=C_GREEN, lw=1.4, ls="--", label="Soma w1 + w2 (limite FFT ≤ 1.0)")
    ax.axvline(t_cross, color=C_GRAY, lw=1.0, ls=":")
    ax.set_ylabel("Peso de Amplitude")
    ax.set_ylim(0.30, 1.08)
    ax.legend(loc="center right", frameon=True, facecolor="white", edgecolor="#E5E7EB")

    # (c) RTT ponta a ponta + ISL
    ax = axes[2]
    l1 = ax.plot(t, rtt_ms, color=C_BLUE, lw=1.2, alpha=0.55, marker="o", ms=3.0, label="RTT medido (ms, PCI ativo=1)")
    kernel = np.ones(5) / 5.0
    rtt_ma = np.convolve(rtt_ms, kernel, mode="same")
    for k in range(2):
        rtt_ma[k] = float(np.mean(rtt_ms[: k + 3]))
        rtt_ma[-(k + 1)] = float(np.mean(rtt_ms[-(k + 3) :]))
    l2 = ax.plot(t, rtt_ma, color=C_DARK, lw=2.0, label="RTT média móvel (5 amostras)")
    ax.axvline(t_cross, color=C_GRAY, lw=1.0, ls=":")
    ax.set_ylabel("RTT ICMP (ms)")
    ax.set_xlabel("Tempo na passagem (s)")
    ax2 = ax.twinx()
    ax2.spines["top"].set_visible(False)
    l3 = ax2.plot(t, isl_ms, color=C_ORANGE, lw=1.7, ls="-.", label="Atraso ISL one-way (ms)")
    ax2.set_ylabel("ISL one-way (ms)", color=C_ORANGE)
    ax2.tick_params(axis="y", labelcolor=C_ORANGE)
    ax2.set_ylim(0, max(isl_ms) * 1.45)
    ax2.grid(False)
    lines = l1 + l2 + l3
    ax.legend(lines, [ln.get_label() for ln in lines], loc="upper center", bbox_to_anchor=(0.5, -0.27), ncol=3, frameon=False)

    fig.tight_layout(h_pad=0.9)
    save_fig(fig, out_dir, "fig3_dualsat_crossover_m4")


def plot_fig4_bench(bench_csv: Path, out_dir: Path) -> None:
    rows = read_csv_rows(bench_csv)
    # Re-lê strings para mode/backend
    str_rows: list[dict[str, str]] = []
    with bench_csv.open("r", encoding="utf-8", newline="") as f:
        str_rows = list(csv.DictReader(f))

    modes = [("leo", "Single-Sat (leo)"), ("multi-leo", "Dual-Sat (multi-leo)")]
    fig, axes = plt.subplots(2, 2, figsize=(8.8, 5.9))

    for row_idx, (mode_key, mode_title) in enumerate(modes):
        sub = [r for r in str_rows if r["mode"] == mode_key]
        blocks = sorted({int(r["block_samples"]) for r in sub})
        x = np.arange(len(blocks))
        xlabels = [f"{b}\n({b/7680.0:.1f} ms)" for b in blocks]

        def pick(backend: str, field: str) -> np.ndarray:
            m = {int(r["block_samples"]): float(r[field]) for r in sub if r["backend"] == backend}
            return np.array([m[b] for b in blocks])

        cpu_msps = pick("cpu", "throughput_msps")
        gpu_msps = pick("opencl", "throughput_msps")
        cpu_lat = pick("cpu", "avg_us_per_1ms")
        gpu_lat = pick("opencl", "avg_us_per_1ms")
        cpu_p99 = pick("cpu", "p99_us") / np.array([b / 7680.0 for b in blocks])
        gpu_p99 = pick("opencl", "p99_us") / np.array([b / 7680.0 for b in blocks])
        speedup = pick("opencl", "speedup_vs_cpu")

        # Left column: Throughput (Msps)
        ax_t = axes[row_idx, 0]
        w = 0.36
        ax_t.bar(x - w / 2, cpu_msps, width=w, color=C_GRAY, edgecolor=C_DARK, lw=0.6, label="CPU (-O3 -march=native)", zorder=3)
        ax_t.bar(x + w / 2, gpu_msps, width=w, color=C_BLUE, edgecolor=C_DARK, lw=0.6, label="OpenCL 3.0 (Intel Arc UM)", zorder=3)
        ax_t.axhline(7.68, color=C_AMBER, lw=1.3, ls="--", label="Taxa real 5 MHz (7.68 Msps)", zorder=4)
        for i, sp in enumerate(speedup):
            ax_t.text(i + w / 2, gpu_msps[i] + max(gpu_msps) * 0.03, f"{sp:.1f}×", ha="center", va="bottom", fontsize=7.6, fontweight="bold", color=C_BLUE)
        ax_t.set_xticks(x)
        ax_t.set_xticklabels(xlabels)
        ax_t.set_ylabel("Throughput (Msps)")
        ax_t.set_ylim(0, max(gpu_msps) * 1.22)
        ax_t.set_title(f"{mode_title} — Throughput")
        if row_idx == 1:
            ax_t.set_xlabel("Tamanho do bloco (amostras cf32)")

        # Right column: Latência normalizada por subquadro de 1 ms (µs/1 ms)
        ax_l = axes[row_idx, 1]
        ax_l.bar(x - w / 2, cpu_lat, width=w, color=C_GRAY, edgecolor=C_DARK, lw=0.6, label="CPU média", zorder=3)
        ax_l.bar(x + w / 2, gpu_lat, width=w, color=C_GREEN, edgecolor=C_DARK, lw=0.6, label="OpenCL média", zorder=3)
        ax_l.scatter(x - w / 2, cpu_p99, color=C_DARK, marker="^", s=26, zorder=5, label="p99 normalizado")
        ax_l.scatter(x + w / 2, gpu_p99, color=C_DARK, marker="^", s=26, zorder=5)
        ax_l.axhline(1000.0, color=C_ORANGE, lw=1.2, ls="--", label="Prazo subquadro (1000 µs)", zorder=4)
        for i in range(len(blocks)):
            y_lbl = max(gpu_lat[i], gpu_p99[i]) + max(cpu_p99) * 0.035
            ax_l.text(i + w / 2, y_lbl, f"{gpu_lat[i]:.0f}", ha="center", va="bottom", fontsize=7.3, color=C_GREEN, fontweight="bold")
        ax_l.set_xticks(x)
        ax_l.set_xticklabels(xlabels)
        ax_l.set_ylabel("Tempo / subquadro 1 ms (µs)")
        ax_l.set_ylim(0, max(max(cpu_p99), 1100.0) * 1.18)
        ax_l.set_title(f"{mode_title} — Latência (µs/1 ms)")
        if row_idx == 1:
            ax_l.set_xlabel("Tamanho do bloco (amostras cf32)")

    # Legendas unificadas no rodapé
    h_t, l_t = axes[0, 0].get_legend_handles_labels()
    h_l, l_l = axes[0, 1].get_legend_handles_labels()
    fig.legend(
        h_t + h_l,
        l_t + l_l,
        loc="upper center",
        bbox_to_anchor=(0.5, 0.01),
        ncol=4,
        frameon=False,
        fontsize=8.0,
    )
    fig.suptitle("Benchmark Sintético Isolado: Farrow 4-taps + Doppler + FSPL + AWGN (σ=0.005)", fontweight="bold", y=1.01)
    fig.tight_layout(h_pad=1.3, w_pad=2.0)
    save_fig(fig, out_dir, "fig4_cpu_vs_opencl")


def parse_ping_series(path: Path) -> list[tuple[float, int, float]]:
    pts: list[tuple[float, int, float]] = []
    if not path.exists():
        return pts
    for line in path.read_text(encoding="utf-8", errors="ignore").splitlines():
        m = re.search(r"\[([0-9.]+)\].*icmp_seq=([0-9]+).*(?:time|tempo)=([0-9.]+)\s*ms", line)
        if m:
            pts.append((float(m.group(1)), int(m.group(2)), float(m.group(3))))
    return pts


def plot_fig5_m5(log_dir: Path, out_dir: Path) -> None:
    import json
    from matplotlib.gridspec import GridSpec

    rows = read_csv_rows(log_dir / "m5_handover_telemetry.csv")
    pings = parse_ping_series(log_dir / "m5_ping.log")
    if not rows or not pings:
        return

    # Timestamp exato do trigger_handover via WebSocket (ho_events.json do último run)
    ho_events_path = Path("/tmp/ntn5g/ho_events.json")
    if ho_events_path.exists():
        ev = json.loads(ho_events_path.read_text(encoding="utf-8"))
        t0 = float(ev["t_trigger"])
        t_ramp = float(ev["t_ramp_start"])
    else:
        idx_sw = next((i for i, r in enumerate(rows) if r["w2"] > 0.16), 0)
        t_ramp = rows[idx_sw]["timestamp"]
        t0 = t_ramp - 0.099

    # Série de pings relativa a t_trigger = 0 s
    tp = np.array([p[0] - t0 for p in pings])
    rtt_p = np.array([p[2] for p in pings])
    total_pings = 500
    n_rx = len(pings)

    # Maior gap (HIT real no plano de usuário)
    gaps = [(pings[i][0] - pings[i - 1][0]) * 1000.0 for i in range(1, len(pings))]
    hit_idx = int(np.argmax(gaps))
    hit_ms = gaps[hit_idx]
    hit_start = pings[hit_idx][0] - t0
    hit_end = pings[hit_idx + 1][0] - t0
    miss_start = pings[hit_idx][1] + 1
    miss_end = pings[hit_idx + 1][1] - 1

    # Quebra visual na linha de RTT exatamente durante a janela HIT
    tp_plot = np.insert(tp, hit_idx + 1, np.nan)
    rtt_plot = np.insert(rtt_p, hit_idx + 1, np.nan)

    # Série do CSV (elevação, SNR_DL, CQI, DL_MCS, PUSCH_SINR)
    tc = np.array([r["timestamp"] - t0 for r in rows])
    e1 = np.array([r["sat1_elev_deg"] for r in rows])
    e2 = np.array([r["sat2_elev_deg"] for r in rows])
    snr_dl = np.array([r.get("snr_dl_db", float("nan")) for r in rows])
    cqi = np.array([r.get("cqi", float("nan")) for r in rows])
    dl_mcs = np.array([r.get("dl_mcs", float("nan")) for r in rows])
    pusch_sinr = np.array([r.get("pusch_sinr", float("nan")) for r in rows])

    # Timestamps reais relativos a t_trigger (12:43:09.372151 UTC) em /tmp/ntn5g/gnb_m5_sat{1,2}.log
    t_prach_s = 0.2790       # 12:43:09.651201 UTC (gNB2 PRACH idx=15, ta=5.47 us, metric=9.5)
    t_rel_s = 0.3609         # 12:43:09.733042 UTC (gNB1 Rx XnAP UEContextRelease; +322.8 ms de HO Req)
    t_ramp_rel = t_ramp - t0 # +98.9 ms (início da rampa cosseno w1->w2 de 0.25 s)
    ramp_dur_s = 0.25

    fig = plt.figure(figsize=(9.2, 8.1))
    gs = GridSpec(3, 2, height_ratios=[1.25, 1.05, 1.12], width_ratios=[1.48, 1.08], hspace=0.44, wspace=0.62)

    ax_rtt = fig.add_subplot(gs[0, :])
    ax_orb = fig.add_subplot(gs[1, :], sharex=ax_rtt)
    ax_la = fig.add_subplot(gs[2, 0], sharex=ax_rtt)
    ax_hit = fig.add_subplot(gs[2, 1])

    # --- Painel (a): RTT ICMP 10 Hz (498/500) + HIT 802.1 ms + eventos limpos ---
    ax_rtt.axvspan(hit_start, hit_end, color=C_ORANGE, alpha=0.18, zorder=1,
                   label=f"HIT = {hit_ms:.1f} ms (seq {miss_start}–{miss_end} ausentes)")
    ax_rtt.plot(tp_plot, rtt_plot, color=C_BLUE, lw=0.95, alpha=0.82, marker="o", ms=2.0, zorder=3,
                label=f"RTT ICMP 10 Hz ({n_rx}/{total_pings}, 0 re-estab.)")

    ax_rtt.axvline(0.0, color=C_DARK, lw=1.15, ls="-", zorder=2)
    ax_rtt.axvline(t_prach_s, color=C_GREEN, lw=1.15, ls="--", zorder=2)
    ax_rtt.axvline(t_rel_s, color=C_PURPLE, lw=1.15, ls="-.", zorder=2)

    y_max_rtt = max(760.0, float(np.nanmax(rtt_p)) * 1.28)
    ax_rtt.set_ylim(0, y_max_rtt)
    ax_rtt.annotate("Trigger XnAP\n(0 ms)", xy=(0.0, 665), xytext=(-4.4, 650),
                    fontsize=7.5, color=C_DARK, fontweight="bold", ha="center", va="center",
                    arrowprops=dict(arrowstyle="->", color=C_DARK, lw=0.85))
    ax_rtt.annotate("PRACH PCI=2\n(+279 ms)", xy=(t_prach_s, 610), xytext=(6.6, 660),
                    fontsize=7.5, color=C_GREEN, fontweight="bold", ha="center", va="center",
                    arrowprops=dict(arrowstyle="->", color=C_GREEN, lw=0.85))
    ax_rtt.annotate("PathSwitchAck /\nUECtxtRel (Δ=322.8 ms)", xy=(t_rel_s, 470), xytext=(12.2, 520),
                    fontsize=7.4, color=C_PURPLE, fontweight="bold", ha="center", va="center",
                    arrowprops=dict(arrowstyle="->", color=C_PURPLE, lw=0.85))
    ax_rtt.text((hit_start + hit_end) / 2.0, 22.0, f"{hit_ms:.1f} ms", ha="center", va="bottom",
                fontsize=6.9, color="#9A3412", fontweight="bold",
                bbox=dict(boxstyle="round,pad=0.14", facecolor="white", alpha=0.92, edgecolor=C_ORANGE, lw=0.55))

    ax_rtt.set_ylabel("RTT ICMP (ms)")
    ax_rtt.set_title("Marco 5 — Handover XnAP sobre ISL com Canal 3GPP NTN-TDL-D Rural (OpenCL 3.0)")
    ax_rtt.legend(loc="upper right", frameon=True, facecolor="white", edgecolor="#E5E7EB", fontsize=7.6)
    ax_rtt.set_xlim(tp[0] - 0.6, tp[-1] + 0.6)

    # --- Painel (b): Trajetória orbital (SAT1/SAT2), SNR_DL ativo e transição w1->w2 (0.25 s) ---
    ax_orb.axvspan(t_ramp_rel, t_ramp_rel + ramp_dur_s, color=C_AMBER, alpha=0.28, zorder=1,
                   label="Rampa w1→w2 (0.25 s)")
    ax_orb.axvline(0.0, color=C_DARK, lw=1.0, ls="-", alpha=0.75, zorder=2)

    l1 = ax_orb.plot(tc, e1, color=C_BLUE, lw=1.9, label="Elev. SAT1 (°)")
    l2 = ax_orb.plot(tc, e2, color=C_ORANGE, lw=1.9, label="Elev. SAT2 (°)")
    ax_orb.set_ylabel("Elevação (°)", color=C_DARK)
    ax_orb.set_ylim(33.5, 69.5)

    ax_snr = ax_orb.twinx()
    ax_snr.spines["top"].set_visible(False)
    l3 = ax_snr.plot(tc, snr_dl, color=C_GREEN, lw=1.9, ls="-.", label="SNR DL ativo (dB)")
    ax_snr.set_ylabel("SNR DL (dB)", color=C_GREEN)
    ax_snr.tick_params(axis="y", labelcolor=C_GREEN)
    ax_snr.set_ylim(9.4, 13.55)
    ax_snr.grid(False)

    # Inset no canto superior direito (área totalmente livre!) detalhando a rampa cosseno w1 -> w2
    ax_in = ax_orb.inset_axes([0.74, 0.56, 0.22, 0.36])
    tr_grid = np.linspace(-0.08, 0.48, 200)
    u = np.clip((tr_grid - t_ramp_rel) / ramp_dur_s, 0.0, 1.0)
    alpha = 0.5 * (1.0 - np.cos(np.pi * u))
    w1_in = 0.85 * (1.0 - alpha) + 0.15 * alpha
    w2_in = 0.15 * (1.0 - alpha) + 0.85 * alpha
    ax_in.plot(tr_grid * 1000.0, w1_in, color=C_BLUE, lw=1.6, label="w1")
    ax_in.plot(tr_grid * 1000.0, w2_in, color=C_ORANGE, lw=1.6, label="w2")
    ax_in.axvline(0.0, color=C_DARK, lw=0.75, ls=":")
    ax_in.set_xlim(-80, 480)
    ax_in.set_ylim(0.02, 0.98)
    ax_in.set_yticks([0.15, 0.85])
    ax_in.set_xticks([0, 100, 350])
    ax_in.tick_params(labelsize=6.3, pad=1.5)
    ax_in.set_title("Pesos w1→w2 (ms)", fontsize=6.8, fontweight="bold", pad=2.5)
    ax_in.set_facecolor("#FFFFFF")
    ax_in.grid(True, alpha=0.3, lw=0.4)
    ax_in.spines["top"].set_visible(True)
    ax_in.spines["right"].set_visible(True)
    for sp in ax_in.spines.values():
        sp.set_linewidth(0.6)
        sp.set_color(C_GRAY)
    ax_in.text(28, 0.70, "w1", fontsize=6.1, color=C_BLUE, fontweight="bold")
    ax_in.text(28, 0.25, "w2", fontsize=6.1, color=C_ORANGE, fontweight="bold")

    # Anotação discreta do salto SNR no handover (SAT1 12.04 -> SAT2 12.85 -> 10.07 dB)
    ax_snr.annotate("SAT2: 12.85→10.07 dB", xy=(0.76, 12.85), xytext=(11.0, 13.08),
                    fontsize=7.1, color=C_GREEN, fontweight="bold", ha="left", va="center",
                    arrowprops=dict(arrowstyle="->", color=C_GREEN, lw=0.8))

    h_ramp, l_ramp = ax_orb.get_legend_handles_labels()
    lines_b = l1 + l2 + l3 + [h_ramp[0]]
    labels_b = [ln.get_label() for ln in (l1 + l2 + l3)] + [l_ramp[0]]
    ax_orb.legend(lines_b, labels_b, loc="lower center", bbox_to_anchor=(0.5, 1.02),
                  ncol=4, frameon=False, fontsize=7.6)

    # --- Painel (c, esq): Adaptação de enlace real (CQI 7-8, DL_MCS 3-5, PUSCH_SINR) ---
    la_l1 = ax_la.step(tc, cqi, where="post", color=C_BLUE, lw=1.9, label="CQI reportado (7–8)")
    la_l2 = ax_la.step(tc, dl_mcs, where="post", color=C_ORANGE, lw=1.8, label="DL MCS (3–5)")
    la_l3 = ax_la.axhline(15.0, color=C_GRAY, lw=1.0, ls=":", label="Legado limpo (CQI=15)")
    ax_la.axvline(0.0, color=C_DARK, lw=0.95, ls="-", alpha=0.7)
    ax_la.set_ylabel("CQI / DL MCS")
    ax_la.set_xlabel("Tempo relativo ao trigger_handover (s)")
    ax_la.set_ylim(1.5, 16.6)
    ax_la.set_yticks([3, 5, 7, 8, 12, 15])

    ax_ps = ax_la.twinx()
    ax_ps.spines["top"].set_visible(False)
    la_l4 = ax_ps.plot(tc, pusch_sinr, color=C_GREEN, lw=1.15, alpha=0.72, label="PUSCH SINR (dB)")
    ax_ps.set_ylabel("PUSCH SINR (dB)", color=C_GREEN)
    ax_ps.tick_params(axis="y", labelcolor=C_GREEN)
    ax_ps.set_ylim(-16.0, 17.5)
    ax_ps.grid(False)

    lines_c = la_l1 + la_l2 + la_l4 + [la_l3]
    ax_la.legend(lines_c, [ln.get_label() for ln in lines_c], loc="upper center",
                 bbox_to_anchor=(0.5, -0.26), ncol=2, frameon=False, fontsize=7.4)
    ax_la.set_title("Adaptação de Enlace (NTN-TDL-D Rural)", fontsize=9.4, fontweight="bold")

    # --- Painel (c, dir): Evolução comparativa do HIT no Marco 5 ---
    hit_labels = [
        "M5-v1\nBaseline",
        "M5-v2\nPós-fix",
        "M5-v3\nNTN-TDL-D",
    ]
    hit_sub = ["378/400, 1 re-est.", "399/400, 0 re-est.", "498/500, 0 re-est."]
    hit_vals = [2590.9, 747.2, hit_ms]
    hit_cols = [C_ORANGE, C_CYAN, C_GREEN]
    y_pos = np.array([2, 1, 0])
    ax_hit.barh(y_pos, hit_vals, color=hit_cols, edgecolor=C_DARK, lw=0.65, height=0.56, zorder=3)
    ax_hit.set_yticks(y_pos)
    ax_hit.set_yticklabels(hit_labels, fontsize=7.8, fontweight="bold")
    ax_hit.set_xlim(0, 3580)
    ax_hit.set_xlabel("Handover Interruption Time (ms)")
    ax_hit.set_title("Evolução do HIT (Marco 5)", fontsize=9.4, fontweight="bold")
    for y, val, sub in zip(y_pos, hit_vals, hit_sub):
        ax_hit.text(val + 55.0, y + 0.08, f"{val:.1f} ms", va="center", ha="left",
                    fontsize=7.6, fontweight="bold", color=C_DARK)
        ax_hit.text(val + 55.0, y - 0.16, sub, va="center", ha="left",
                    fontsize=6.4, color=C_GRAY)

    # Callout limpo na área direita livre sem cobrir nenhum valor!
    red_pct = (1.0 - hit_ms / 2590.9) * 100.0
    ax_hit.annotate(f"−{red_pct:.1f}% vs. v1\n(sem re-estab.)",
                    xy=(hit_ms + 1010, 0.08), xytext=(2780, 0.85),
                    fontsize=7.1, color=C_GREEN, fontweight="bold", ha="center", va="center",
                    bbox=dict(boxstyle="round,pad=0.22", facecolor="#ECFDF5", edgecolor=C_GREEN, lw=0.65),
                    arrowprops=dict(arrowstyle="->", color=C_GREEN, lw=0.85, connectionstyle="arc3,rad=-0.12"))

    plt.setp(ax_rtt.get_xticklabels(), visible=False)
    plt.setp(ax_orb.get_xticklabels(), visible=False)

    save_fig(fig, out_dir, "fig5_handover_m5")


def main() -> int:
    ap = argparse.ArgumentParser(description="Gera figuras IEEE (PNG 300 DPI + PDF) dos Marcos M1–M4.")
    ap.add_argument("--log-dir", type=Path, default=Path("logs"))
    ap.add_argument("--bench-csv", type=Path, default=None)
    ap.add_argument("--out-dir", type=Path, default=Path("docs/figures"))
    ap.add_argument("--only-fig5", action="store_true", help="Regenera apenas fig5_handover_m5")
    args = ap.parse_args()

    bench_csv = args.bench_csv
    if bench_csv is None:
        candidate = args.log_dir / "bench_cpu_vs_opencl.csv"
        bench_csv = candidate if candidate.exists() else Path("/tmp/bench_cpu_vs_opencl.csv")

    if not args.only_fig5:
        plot_fig1_rtt(args.log_dir, args.out_dir)
        plot_fig2_m3(args.log_dir, args.out_dir)
        plot_fig3_m4(args.log_dir, args.out_dir)
        plot_fig4_bench(bench_csv, args.out_dir)
    if (args.log_dir / "m5_handover_telemetry.csv").exists():
        plot_fig5_m5(args.log_dir, args.out_dir)

    print(f"Figuras geradas em {args.out_dir}:")
    for p in sorted(args.out_dir.iterdir()):
        print(f"  - {p.name} ({p.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
