#!/usr/bin/env python3
"""Gera as figuras IEEE fig12 e fig13 do Marco 10 (PNG 300 DPI + PDF vetorial).

Lê automaticamente de `logs/m10_*_summary.json` / `logs/m10_comparison.csv` /
`logs/m10_*_channel.log` quando presentes (ex.: no servidor `galactus`).
Quando os logs brutos não estão presentes localmente, utiliza o snapshot
consolidado e validado em `docs/RESULTS_M10.md` (commits `6d31a49` e `a4f896e`).
Use `--strict` para exigir a presença dos arquivos brutos em `logs/`.
"""

from __future__ import annotations

import argparse
import csv
import json
import math
import os
import re
from pathlib import Path
from typing import Any

os.environ.setdefault("MPLCONFIGDIR", "/tmp/matplotlib_ntn5g")

import matplotlib as mpl
import matplotlib.pyplot as plt
import numpy as np

# Estilo IEEE/ACM idêntico a scripts/plot_results_m7_m9.py (fig7..fig11)
mpl.rcParams.update(
    {
        "font.family": "DejaVu Sans",
        "font.size": 9.5,
        "axes.titlesize": 10.5,
        "axes.titleweight": "bold",
        "axes.labelsize": 9.5,
        "legend.fontsize": 8.0,
        "xtick.labelsize": 8.4,
        "ytick.labelsize": 8.4,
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

# Paleta colorblind-safe Okabe-Ito adaptada (consistente com fig1..fig11)
C_BLUE = "#0072B2"
C_ORANGE = "#D55E00"
C_GREEN = "#009E73"
C_PURPLE = "#CC79A7"
C_CYAN = "#56B4E9"
C_AMBER = "#E69F00"
C_DARK = "#2B2B2B"
C_GRAY = "#6B7280"

_RE_MSPS = re.compile(r"eff_msps=([0-9.]+)")
_RE_DL_US = re.compile(r"dl_loop_us\(avg/max\)=([0-9]+)/([0-9]+)")

# Snapshot validado em galactus (commits a4f896e / 6d31a49 — ver docs/RESULTS_M10.md)
_PROFILE_ORDER = ["rural", "suburban", "urban", "dense-urban"]
_PROFILE_LABELS = ["Rural\n(2/2 HO)", "Suburban\n(2/2 HO)", "Urban\n(2/2 HO)", "Dense-Urban\n(1/2 HO)"]

_DEFAULT_PROFILES_5MHZ: dict[str, dict[str, Any]] = {
    "rural": {
        "hops": "2/2",
        "rsrp_dbm": -32.8,
        "dl_sinr_db": 14.7,
        "ul_sinr_db": 13.4,
        "bler_pct": 7.9,
        "deliv_pct": 99.3,
        "rlf": 0,
        "dl_mbps": 2.25,
        "ul_mbps": 1.48,
        "sample_slip": 0,
    },
    "suburban": {
        "hops": "2/2",
        "rsrp_dbm": -33.8,
        "dl_sinr_db": 14.4,
        "ul_sinr_db": 12.1,
        "bler_pct": 10.1,
        "deliv_pct": 98.2,
        "rlf": 0,
        "dl_mbps": 2.31,
        "ul_mbps": 1.45,
        "sample_slip": 0,
    },
    "urban": {
        "hops": "2/2",
        "rsrp_dbm": -35.5,
        "dl_sinr_db": 13.6,
        "ul_sinr_db": 7.8,
        "bler_pct": 34.1,
        "deliv_pct": 37.6,
        "rlf": 1,
        "dl_mbps": 1.96,
        "ul_mbps": 1.42,
        "sample_slip": 0,
    },
    "dense-urban": {
        "hops": "1/2",
        "rsrp_dbm": None,
        "dl_sinr_db": 16.2,
        "ul_sinr_db": 0.5,
        "bler_pct": None,
        "deliv_pct": 36.7,
        "rlf": 2,
        "dl_mbps": 1.86,
        "ul_mbps": 0.66,
        "sample_slip": 0,
    },
}

_DEFAULT_WIDEBAND_RURAL: list[dict[str, Any]] = [
    {
        "bw_mhz": 5,
        "label": "5 MHz\n(25 PRB)",
        "nominal_msps": 7.68,
        "eff_lo": 7.54,
        "eff_hi": 7.82,
        "eff_mid": 7.68,
        "rt_label": "1.00×",
        "dl_mbps": 2.25,
        "ul_mbps": 1.48,
        "bler_pct": 7.9,
        "hops": "2/2",
        "dl_loop_avg_us": None,
    },
    {
        "bw_mhz": 10,
        "label": "10 MHz\n(52 PRB)",
        "nominal_msps": 15.36,
        "eff_lo": 15.29,
        "eff_hi": 15.29,
        "eff_mid": 15.29,
        "rt_label": "0.995×",
        "dl_mbps": 3.61,
        "ul_mbps": 4.56,
        "bler_pct": 5.55,
        "hops": "2/2",
        "dl_loop_avg_us": None,
    },
    {
        "bw_mhz": 20,
        "label": "20 MHz\n(106 PRB)",
        "nominal_msps": 30.72,
        "eff_lo": 20.5,
        "eff_hi": 28.5,
        "eff_mid": 24.5,
        "rt_label": "0.69–0.92×",
        "dl_mbps": None,
        "ul_mbps": None,
        "bler_pct": None,
        "hops": "1/2",
        "dl_loop_avg_us": 188,
    },
]


def save_fig(fig: plt.Figure, out_dir: Path, stem: str) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    fig.savefig(out_dir / f"{stem}.png", bbox_inches="tight", dpi=300)
    fig.savefig(out_dir / f"{stem}.pdf", bbox_inches="tight")
    plt.close(fig)


def _opt_float(val: Any) -> float | None:
    if val in (None, "", "None", "null"):
        return None
    try:
        v = float(val)
        return v if math.isfinite(v) else None
    except (TypeError, ValueError):
        return None


def load_profiles_5mhz(log_dir: Path, strict: bool) -> tuple[list[dict[str, Any]], str]:
    found = 0
    rows: list[dict[str, Any]] = []
    for prof in _PROFILE_ORDER:
        p_json = log_dir / f"m10_{prof}_5mhz_summary.json"
        if p_json.exists():
            doc = json.loads(p_json.read_text(encoding="utf-8"))
            found += 1
            base = _DEFAULT_PROFILES_5MHZ[prof]
            rows.append(
                {
                    "profile": prof,
                    "hops": str(doc.get("hops_confirmed", base["hops"])),
                    "rsrp_dbm": _opt_float(doc.get("avg_rsrp_dbm")),
                    "dl_sinr_db": _opt_float(doc.get("avg_sinr_db")),
                    "ul_sinr_db": _opt_float(doc.get("avg_ul_sinr_db")),
                    "bler_pct": _opt_float(doc.get("bler_pct")),
                    "deliv_pct": _opt_float(doc.get("ping_delivery_pct")),
                    "rlf": int(doc.get("rlf_reestablishments", base["rlf"]) or 0),
                    "dl_mbps": _opt_float(doc.get("iperf_dl_mbps")),
                    "ul_mbps": _opt_float(doc.get("iperf_ul_mbps")),
                    "sample_slip": int(doc.get("sample_slip", 0) or 0),
                }
            )
        else:
            if strict:
                raise FileNotFoundError(f"Arquivo obrigatório ausente em --strict: {p_json}")
            item = dict(_DEFAULT_PROFILES_5MHZ[prof])
            item["profile"] = prof
            rows.append(item)

    if found == len(_PROFILE_ORDER):
        return rows, "logs/m10_*_5mhz_summary.json"
    if found > 0:
        return rows, f"híbrido ({found}/4 JSONs + docs/RESULTS_M10.md)"
    return rows, "docs/RESULTS_M10.md (snapshot validado galactus a4f896e)"


def load_wideband_rural(log_dir: Path, strict: bool) -> tuple[list[dict[str, Any]], str]:
    found = 0
    rows: list[dict[str, Any]] = []
    for base in _DEFAULT_WIDEBAND_RURAL:
        bw = int(base["bw_mhz"])
        p_json = log_dir / f"m10_rural_{bw}mhz_summary.json"
        p_ch = log_dir / f"m10_rural_{bw}mhz_channel.log"
        item = dict(base)
        if p_json.exists():
            doc = json.loads(p_json.read_text(encoding="utf-8"))
            found += 1
            item["dl_mbps"] = _opt_float(doc.get("iperf_dl_mbps"))
            item["ul_mbps"] = _opt_float(doc.get("iperf_ul_mbps"))
            item["bler_pct"] = _opt_float(doc.get("bler_pct"))
            item["hops"] = str(doc.get("hops_confirmed", base["hops"]))
            eff = _opt_float(doc.get("eff_msps"))
            if eff is not None and eff > 0.0 and bw != 20:
                item["eff_mid"] = eff
                item["eff_lo"] = eff
                item["eff_hi"] = eff
                ratio = eff / item["nominal_msps"]
                item["rt_label"] = f"{ratio:.3f}×" if ratio < 0.999 else "1.00×"
        elif strict:
            raise FileNotFoundError(f"Arquivo obrigatório ausente em --strict: {p_json}")

        if p_ch.exists():
            txt = p_ch.read_text(encoding="utf-8", errors="ignore")
            msps_vals = [float(x) for x in _RE_MSPS.findall(txt) if float(x) > 1.0]
            if msps_vals and bw in (5, 20):
                item["eff_lo"] = min(msps_vals)
                item["eff_hi"] = max(msps_vals)
                item["eff_mid"] = float(np.median(msps_vals))
            dl_vals = [int(a) for a, _ in _RE_DL_US.findall(txt) if int(a) > 0]
            if dl_vals:
                item["dl_loop_avg_us"] = int(round(float(np.mean(dl_vals))))
        rows.append(item)

    if found == len(_DEFAULT_WIDEBAND_RURAL):
        return rows, "logs/m10_rural_*mhz_summary.json"
    if found > 0:
        return rows, f"híbrido ({found}/3 JSONs + docs/RESULTS_M10.md)"
    return rows, "docs/RESULTS_M10.md (snapshot validado galactus a4f896e / 6d31a49)"


def plot_fig12_tr38811(rows: list[dict[str, Any]], out_dir: Path) -> None:
    x = np.arange(len(rows))
    labels = [
        "Rural\n(2/2 HO)" if r["profile"] == "rural"
        else "Suburban\n(2/2 HO)" if r["profile"] == "suburban"
        else "Urban\n(2/2 HO)" if r["profile"] == "urban"
        else "Dense-Urban\n(1/2 HO)"
        for r in rows
    ]

    ul_sinr = np.array([r["ul_sinr_db"] if r["ul_sinr_db"] is not None else np.nan for r in rows], dtype=float)
    bler = [r["bler_pct"] for r in rows]
    deliv = np.array([r["deliv_pct"] if r["deliv_pct"] is not None else np.nan for r in rows], dtype=float)
    dl_mbps = np.array([r["dl_mbps"] if r["dl_mbps"] is not None else 0.0 for r in rows], dtype=float)
    ul_mbps = np.array([r["ul_mbps"] if r["ul_mbps"] is not None else 0.0 for r in rows], dtype=float)
    rlfs = np.array([int(r["rlf"]) for r in rows], dtype=int)

    fig, (ax_a, ax_b) = plt.subplots(1, 2, figsize=(11.2, 4.35))
    fig.subplots_adjust(wspace=0.38)

    # Painel (a): UL SINR (eixo esq.) + BLER% e Ping Delivery% (eixo dir., barras agrupadas)
    w = 0.30
    ax_a2 = ax_a.twinx()
    ax_a2.spines["top"].set_visible(False)
    ax_a2.spines["right"].set_visible(True)
    ax_a2.grid(False)

    bler_vals = np.array([v if v is not None else 0.0 for v in bler], dtype=float)
    b_bler = ax_a2.bar(x - w / 2, bler_vals, width=w, color=C_ORANGE, alpha=0.80, edgecolor=C_DARK, linewidth=0.5, label="BLER PUSCH (%)")
    b_deliv = ax_a2.bar(x + w / 2, deliv, width=w, color=C_GREEN, alpha=0.80, edgecolor=C_DARK, linewidth=0.5, label="Ping Delivery (%)")
    for i, v in enumerate(bler):
        if v is None:
            b_bler[i].set_alpha(0.0)
            b_bler[i].set_edgecolor("none")
            ax_a2.text(x[i] - w / 2, 3.0, "N/R", ha="center", va="bottom", fontsize=7.0, color=C_GRAY, style="italic")
        else:
            ax_a2.text(x[i] - w / 2, v + 1.8, f"{v:.1f}%", ha="center", va="bottom", fontsize=7.2, color=C_ORANGE, fontweight="bold")
    for i, v in enumerate(deliv):
        if np.isfinite(v):
            ax_a2.text(x[i] + w / 2, v + 1.8, f"{v:.1f}%", ha="center", va="bottom", fontsize=7.2, color="#00664B", fontweight="bold")

    l_sinr = ax_a.plot(x, ul_sinr, color=C_BLUE, marker="o", markersize=6.5, linewidth=2.2, zorder=5, label="UL SINR (dB)")
    for i, v in enumerate(ul_sinr):
        if np.isfinite(v):
            if i == 0:
                offset_xy = (0, 10)
                va = "bottom"
            elif i == 3:
                offset_xy = (0, 10)
                va = "bottom"
            else:
                offset_xy = (0, 9)
                va = "bottom"
            ax_a.annotate(
                f"{v:.1f} dB",
                (x[i], v),
                textcoords="offset points",
                xytext=offset_xy,
                ha="center",
                va=va,
                fontsize=7.3,
                color=C_BLUE,
                fontweight="bold",
                zorder=7,
                bbox={"boxstyle": "round,pad=0.14", "facecolor": "white", "alpha": 0.90, "edgecolor": "none"},
            )

    ax_a.set_zorder(ax_a2.get_zorder() + 1)
    ax_a.patch.set_visible(False)
    ax_a.set_xticks(x)
    ax_a.set_xticklabels(labels)
    ax_a.set_ylabel("UL SINR (dB)", color=C_BLUE)
    ax_a.tick_params(axis="y", labelcolor=C_BLUE)
    ax_a.set_ylim(-1.5, 17.5)
    ax_a2.set_ylabel("BLER / Ping Delivery (%)")
    ax_a2.set_ylim(0, 118)
    ax_a.set_title("(a) Link Quality & Delivery (5 MHz, sample_slip = 0)")
    h1, lab1 = ax_a.get_legend_handles_labels()
    h2, lab2 = ax_a2.get_legend_handles_labels()
    ax_a.legend(h1 + h2, lab1 + lab2, loc="upper right", frameon=True, facecolor="white", framealpha=0.90)

    # Painel (b): Throughput TCP DL/UL (Mbps) + contagem de RLFs
    ax_b2 = ax_b.twinx()
    ax_b2.spines["top"].set_visible(False)
    ax_b2.spines["right"].set_visible(True)
    ax_b2.grid(False)

    w_tp = 0.31
    b_dl = ax_b.bar(x - w_tp / 2, dl_mbps, width=w_tp, color=C_BLUE, alpha=0.86, edgecolor=C_DARK, linewidth=0.5, label="TCP DL (Mbps)")
    b_ul = ax_b.bar(x + w_tp / 2, ul_mbps, width=w_tp, color=C_CYAN, alpha=0.90, edgecolor=C_DARK, linewidth=0.5, label="TCP UL (Mbps)")
    for i in range(len(rows)):
        ax_b.text(
            x[i] - w_tp / 2, dl_mbps[i] + 0.06, f"{dl_mbps[i]:.2f}",
            ha="center", va="bottom", fontsize=7.2, color=C_BLUE, fontweight="bold", zorder=6,
            bbox={"boxstyle": "round,pad=0.10", "facecolor": "white", "alpha": 0.85, "edgecolor": "none"},
        )
        ax_b.text(
            x[i] + w_tp / 2, ul_mbps[i] + 0.06, f"{ul_mbps[i]:.2f}",
            ha="center", va="bottom", fontsize=7.2, color="#1D5F8A", fontweight="bold", zorder=6,
            bbox={"boxstyle": "round,pad=0.10", "facecolor": "white", "alpha": 0.85, "edgecolor": "none"},
        )

    ax_b2.plot(x, rlfs, color=C_ORANGE, marker="D", markersize=6.8, linestyle="--", linewidth=1.9, zorder=4, label="RLF / re-estab.")
    for i, r in enumerate(rlfs):
        ax_b2.annotate(
            f"{r}", (x[i], r), textcoords="offset points", xytext=(0, 8),
            ha="center", fontsize=7.8, color=C_ORANGE, fontweight="bold", zorder=7,
            bbox={"boxstyle": "round,pad=0.10", "facecolor": "white", "alpha": 0.85, "edgecolor": "none"},
        )

    ax_b.set_xticks(x)
    ax_b.set_xticklabels(labels)
    ax_b.set_ylabel("TCP Throughput (Mbps)")
    ax_b.set_ylim(0, 3.05)
    ax_b2.set_ylabel("RLF / RRC re-establishments", color=C_ORANGE)
    ax_b2.tick_params(axis="y", labelcolor=C_ORANGE)
    ax_b2.set_ylim(-0.25, 2.85)
    ax_b2.set_yticks([0, 1, 2])
    ax_b.set_title("(b) Post-Attach TCP Throughput & RLF Count")
    hb1, lb1 = ax_b.get_legend_handles_labels()
    hb2, lb2 = ax_b2.get_legend_handles_labels()
    ax_b.legend(hb1 + hb2, lb1 + lb2, loc="upper left", frameon=True, facecolor="white", framealpha=0.90)

    fig.suptitle(
        "Marco 10 — 3GPP TR 38.811 Channel Profile Impact (n256, 5 MHz, Walker N=5, M=1, OpenCL Blackwell)",
        fontsize=11.2,
        fontweight="bold",
        y=1.02,
    )
    save_fig(fig, out_dir, "fig12_m10_tr38811_profiles")


def plot_fig13_wideband(rows: list[dict[str, Any]], out_dir: Path) -> None:
    fig, (ax_a, ax_b) = plt.subplots(1, 2, figsize=(11.2, 4.35))
    fig.subplots_adjust(wspace=0.38)

    # Painel (a): 5 vs 10 MHz (rural, 2/2 HO completos) — Throughput DL/UL e BLER%
    complete = [r for r in rows if r["dl_mbps"] is not None and r["ul_mbps"] is not None]
    xc = np.arange(len(complete))
    lc = [f"{r['bw_mhz']} MHz\n({r['hops']} HO, 0 RLF)" for r in complete]
    dl = np.array([float(r["dl_mbps"]) for r in complete], dtype=float)
    ul = np.array([float(r["ul_mbps"]) for r in complete], dtype=float)
    bl = np.array([float(r["bler_pct"]) if r["bler_pct"] is not None else np.nan for r in complete], dtype=float)

    ax_a2 = ax_a.twinx()
    ax_a2.spines["top"].set_visible(False)
    ax_a2.spines["right"].set_visible(True)
    ax_a2.grid(False)

    w = 0.28
    ax_a.bar(xc - w / 2, dl, width=w, color=C_BLUE, alpha=0.88, edgecolor=C_DARK, linewidth=0.5, label="TCP DL (Mbps)")
    ax_a.bar(xc + w / 2, ul, width=w, color=C_GREEN, alpha=0.86, edgecolor=C_DARK, linewidth=0.5, label="TCP UL (Mbps)")
    for i in range(len(complete)):
        ax_a.text(xc[i] - w / 2, dl[i] + 0.12, f"{dl[i]:.2f}", ha="center", va="bottom", fontsize=7.8, color=C_BLUE, fontweight="bold")
        ax_a.text(xc[i] + w / 2, ul[i] + 0.12, f"{ul[i]:.2f}", ha="center", va="bottom", fontsize=7.8, color="#00664B", fontweight="bold")

    ax_a2.plot(xc, bl, color=C_ORANGE, marker="s", markersize=6.8, linewidth=2.0, linestyle="--", label="BLER PUSCH (%)")
    for i, v in enumerate(bl):
        if np.isfinite(v):
            ax_a2.annotate(f"{v:.2f}%", (xc[i], v), textcoords="offset points", xytext=(0, 8),
                           ha="center", fontsize=7.6, color=C_ORANGE, fontweight="bold",
                           bbox={"boxstyle": "round,pad=0.14", "facecolor": "white", "alpha": 0.85, "edgecolor": "none"})

    if len(complete) >= 2:
        ax_a.annotate(
            "10 MHz vs 5 MHz:\n1.6× DL | 2.9× UL*\n(*4.56/1.48 = 3.08×)",
            xy=(1 + w / 2, ul[1]),
            xytext=(0.98, 5.45),
            ha="center",
            va="bottom",
            fontsize=7.2,
            color=C_DARK,
            bbox={"boxstyle": "round,pad=0.25", "facecolor": "#F3F4F6", "edgecolor": C_GRAY, "linewidth": 0.6},
        )

    ax_a.set_xticks(xc)
    ax_a.set_xticklabels(lc)
    ax_a.set_xlim(-0.55, max(len(complete) - 0.40, 1.55))
    ax_a.set_ylabel("TCP Throughput (Mbps)")
    ax_a.set_ylim(0, 6.75)
    ax_a2.set_ylabel("BLER PUSCH (%)", color=C_ORANGE)
    ax_a2.tick_params(axis="y", labelcolor=C_ORANGE)
    bl_max = float(np.nanmax(bl)) if np.any(np.isfinite(bl)) else 10.0
    ax_a2.set_ylim(0, max(12.5, bl_max * 1.28))
    ax_a.set_title("(a) Rural Wideband Throughput & BLER (5 vs. 10 MHz)")
    h1, l1 = ax_a.get_legend_handles_labels()
    h2, l2 = ax_a2.get_legend_handles_labels()
    ax_a.legend(h1 + h2, l1 + l2, loc="upper left", frameon=True, facecolor="white", framealpha=0.90)

    # Painel (b): eff_msps vs nominal (7.68 / 15.36 / 30.72 Msps) + latência GPU Blackwell
    xb = np.arange(len(rows))
    lb = [r["label"] for r in rows]
    nom = np.array([float(r["nominal_msps"]) for r in rows], dtype=float)
    eff_mid = np.array([float(r["eff_mid"]) for r in rows], dtype=float)
    eff_lo = np.array([float(r["eff_lo"]) for r in rows], dtype=float)
    eff_hi = np.array([float(r["eff_hi"]) for r in rows], dtype=float)
    yerr = np.vstack([np.maximum(eff_mid - eff_lo, 0.0), np.maximum(eff_hi - eff_mid, 0.0)])

    wb = 0.34
    ax_b.bar(xb - wb / 2, nom, width=wb, color="#D1D5DB", edgecolor=C_DARK, linewidth=0.6, label="Nominal srate (Msps)")
    eff_colors = [C_GREEN, C_GREEN, C_AMBER]
    ax_b.bar(xb + wb / 2, eff_mid, width=wb, yerr=yerr, capsize=4, color=eff_colors[: len(rows)],
             alpha=0.88, edgecolor=C_DARK, linewidth=0.5, error_kw={"ecolor": C_DARK, "elinewidth": 1.2},
             label="Effective rate eff_msps (range)")

    for i, r in enumerate(rows):
        top_y = max(nom[i], eff_hi[i]) + 0.9
        ax_b.text(xb[i] - wb / 2, nom[i] + 0.55, f"{nom[i]:.2f}", ha="center", va="bottom", fontsize=7.2, color=C_GRAY)
        ax_b.text(xb[i] + wb / 2, eff_hi[i] + 0.55, r["rt_label"], ha="center", va="bottom", fontsize=7.5,
                  color="#92400E" if r["bw_mhz"] == 20 else "#00664B", fontweight="bold")
        if r["bw_mhz"] == 20:
            gpu_us = r.get("dl_loop_avg_us") or 188
            ax_b.annotate(
                f"GPU OpenCL: {gpu_us} µs avg (< 1 ms budget)\nCPU softmodem: 20.5–28.5 Msps\n(1/2 HO; ~31% timer drift)",
                xy=(xb[i] + wb / 2 - 0.04, eff_mid[i]),
                xytext=(0.62, 23.2),
                ha="center",
                va="center",
                fontsize=7.0,
                color=C_DARK,
                arrowprops={"arrowstyle": "->", "color": C_GRAY, "lw": 1.0, "connectionstyle": "arc3,rad=0.12"},
                bbox={"boxstyle": "round,pad=0.28", "facecolor": "#FEF3C7", "edgecolor": C_AMBER, "linewidth": 0.75},
            )

    ax_b.set_xticks(xb)
    ax_b.set_xticklabels(lb)
    ax_b.set_ylabel("Sample Rate (Msps)")
    ax_b.set_ylim(0, 38.0)
    ax_b.set_title("(b) Real-Time Rate Scaling & Softmodem Ceiling")
    ax_b.legend(loc="upper left", frameon=True, facecolor="white", framealpha=0.90)

    fig.suptitle(
        "Marco 10 — Wideband Scaling on Band n256 (Rural, Walker N=5, M=1, OpenCL Blackwell)",
        fontsize=11.2,
        fontweight="bold",
        y=1.02,
    )
    save_fig(fig, out_dir, "fig13_m10_wideband_scaling")


def main() -> int:
    ap = argparse.ArgumentParser(description="Gera fig12 e fig13 (IEEE) para o Marco 10.")
    ap.add_argument("--log-dir", type=Path, default=Path("logs"))
    ap.add_argument("--out-dir", type=Path, default=Path("docs/figures"))
    ap.add_argument("--strict", action="store_true", help="Falha se logs/m10_*_summary.json estiverem ausentes.")
    args = ap.parse_args()

    prof_rows, prof_src = load_profiles_5mhz(args.log_dir, args.strict)
    wb_rows, wb_src = load_wideband_rural(args.log_dir, args.strict)

    plot_fig12_tr38811(prof_rows, args.out_dir)
    print(f"[OK] fig12_m10_tr38811_profiles.{{png,pdf}}  (fonte: {prof_src})")

    plot_fig13_wideband(wb_rows, args.out_dir)
    print(f"[OK] fig13_m10_wideband_scaling.{{png,pdf}}  (fonte: {wb_src})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
