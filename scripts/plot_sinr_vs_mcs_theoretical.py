#!/usr/bin/env python3
"""Gera a figura IEEE fig15_sinr_vs_mcs_theoretical.{png,pdf}.

Compara os 17 pontos reais de `logs/elev_sweep_rural_5mhz.csv` (galactus,
`--static-delay`, `ocudu_mac_real`) contra:
  - 3GPP TS 38.214 Table 5.1.3.1-2 (qam256, índices 0..27 — confirmada em
    `ocudu/lib/ran/pdsch/pdsch_mcs.cpp`, `scripts/validate_elevation_cqi_mcs.sh`
    e `configs/ocudu/gnb_ntn_leo_m6_sat1.yml`).
  - Limite ideal de Shannon: log2(1 + SINR)
  - 3GPP TR 36.942 Attenuated Shannon (alpha = 0.6, SISO)
  - Envelope com margem de fading/OLLA de -3 dB (NTN-TDL-D + alvo 10% BLER).

Compatível com Python 3.11 (sem barra invertida dentro de f-strings).
"""

from __future__ import annotations

import argparse
import csv
import math
import os
from pathlib import Path

os.environ.setdefault("MPLCONFIGDIR", "/tmp/matplotlib_ntn5g")

import matplotlib as mpl
import matplotlib.pyplot as plt
import numpy as np

mpl.rcParams.update(
    {
        "font.family": "DejaVu Sans",
        "font.size": 9.5,
        "axes.titlesize": 10.5,
        "axes.titleweight": "bold",
        "axes.labelsize": 9.5,
        "legend.fontsize": 7.6,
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

# Paleta colorblind-safe Okabe-Ito (consistente com fig1..fig14)
C_BLUE = "#0072B2"
C_ORANGE = "#D55E00"
C_GREEN = "#009E73"
C_DARK = "#2B2B2B"
C_GRAY = "#6B7280"

# 3GPP TS 38.214 Table 5.1.3.1-2 (mcs-Table = qam256, indices 0..27)
# Verificada em ocudu/lib/ran/pdsch/pdsch_mcs.cpp:27-38: (Q_m, target_code_rate_x1024)
TS38214_TABLE2: tuple[tuple[int, float], ...] = (
    (2, 120.0),   # MCS 0  (QPSK)
    (2, 193.0),   # MCS 1
    (2, 308.0),   # MCS 2
    (2, 449.0),   # MCS 3
    (2, 602.0),   # MCS 4
    (4, 378.0),   # MCS 5  (16QAM)
    (4, 434.0),   # MCS 6
    (4, 490.0),   # MCS 7
    (4, 553.0),   # MCS 8
    (4, 616.0),   # MCS 9
    (4, 658.0),   # MCS 10
    (6, 466.0),   # MCS 11 (64QAM)
    (6, 517.0),   # MCS 12
    (6, 567.0),   # MCS 13
    (6, 616.0),   # MCS 14
    (6, 666.0),   # MCS 15
    (6, 719.0),   # MCS 16
    (6, 772.0),   # MCS 17
    (6, 822.0),   # MCS 18
    (6, 873.0),   # MCS 19
    (8, 682.5),   # MCS 20 (256QAM)
    (8, 711.0),   # MCS 21
    (8, 754.0),   # MCS 22
    (8, 797.0),   # MCS 23
    (8, 841.0),   # MCS 24
    (8, 885.0),   # MCS 25
    (8, 916.5),   # MCS 26
    (8, 948.0),   # MCS 27
)

TABLE2_SE = np.array([qm * (r / 1024.0) for qm, r in TS38214_TABLE2], dtype=np.float64)
TABLE2_IDX = np.arange(len(TS38214_TABLE2), dtype=np.float64)


def shannon_se(sinr_db: np.ndarray, alpha: float = 1.0, margin_db: float = 0.0) -> np.ndarray:
    lin = np.power(10.0, (sinr_db + margin_db) / 10.0)
    return alpha * np.log2(1.0 + lin)


def se_to_mcs_table2(se_vals: np.ndarray) -> np.ndarray:
    """Mapeia eficiência espectral contínua para o maior índice MCS suportado (step) em Table 2."""
    out = np.zeros_like(se_vals, dtype=np.float64)
    for k, se in enumerate(se_vals):
        idx = int(np.searchsorted(TABLE2_SE, se, side="right")) - 1
        out[k] = float(max(0, min(len(TABLE2_SE) - 1, idx)))
    return out


def mcs_to_se_table2(mcs_vals: np.ndarray) -> np.ndarray:
    """Converte índice MCS médio (real contínuo) para SE exata via interpolação linear na Table 2."""
    return np.interp(mcs_vals, TABLE2_IDX, TABLE2_SE)


def _col(rows: list[dict[str, str]], key: str) -> np.ndarray:
    out: list[float] = []
    for r in rows:
        raw = r.get(key, "")
        try:
            out.append(float(raw) if raw not in ("", None, "None", "null") else math.nan)
        except ValueError:
            out.append(math.nan)
    return np.array(out, dtype=np.float64)


def plot_fig15(csv_path: Path, out_dir: Path, out_stem: str = "fig15_sinr_vs_mcs_theoretical") -> tuple[Path, Path]:
    with csv_path.open("r", encoding="utf-8", newline="") as f:
        rows = list(csv.DictReader(f))
    if not rows:
        raise ValueError(f"CSV vazio: {csv_path}")

    rows.sort(key=lambda r: float(r["elevation_deg"]))
    elev = _col(rows, "elevation_deg")
    dl_sinr = _col(rows, "dl_sinr_db_mean")
    dl_sinr_s = _col(rows, "dl_sinr_db_std")
    ul_sinr = _col(rows, "ul_sinr_db_mean")
    ul_sinr_s = _col(rows, "ul_sinr_db_std")
    dl_mcs = _col(rows, "dl_mcs_mean")
    dl_mcs_s = _col(rows, "dl_mcs_std")
    ul_mcs = _col(rows, "ul_mcs_mean")
    ul_mcs_s = _col(rows, "ul_mcs_std")

    dl_se = mcs_to_se_table2(dl_mcs)
    dl_se_lo = np.maximum(dl_se - mcs_to_se_table2(np.clip(dl_mcs - dl_mcs_s, 0.0, 27.0)), 0.0)
    dl_se_hi = np.maximum(mcs_to_se_table2(np.clip(dl_mcs + dl_mcs_s, 0.0, 27.0)) - dl_se, 0.0)

    ul_se = mcs_to_se_table2(ul_mcs)
    ul_se_lo = np.maximum(ul_se - mcs_to_se_table2(np.clip(ul_mcs - ul_mcs_s, 0.0, 27.0)), 0.0)
    ul_se_hi = np.maximum(mcs_to_se_table2(np.clip(ul_mcs + ul_mcs_s, 0.0, 27.0)) - ul_se, 0.0)

    sinr_grid = np.linspace(3.0, 22.0, 600)
    se_shannon = shannon_se(sinr_grid, alpha=1.0, margin_db=0.0)
    se_tr36942 = shannon_se(sinr_grid, alpha=0.6, margin_db=0.0)
    se_tr36942_m3 = shannon_se(sinr_grid, alpha=0.6, margin_db=-3.0)

    mcs_tr36942 = se_to_mcs_table2(se_tr36942)
    mcs_tr36942_m3 = se_to_mcs_table2(se_tr36942_m3)

    fig, (ax_a, ax_b) = plt.subplots(1, 2, figsize=(11.8, 4.65))
    fig.subplots_adjust(wspace=0.28)

    # -----------------------------------------------------------------------
    # Painel (a): SINR (dB) vs. MCS Index (TS 38.214 Table 5.1.3.1-2, qam256)
    # -----------------------------------------------------------------------
    mod_bands = [
        (-0.5, 4.5, "#E0F2FE", "QPSK (0–4)", 2.0),
        (4.5, 10.5, "#DCFCE7", "16QAM (5–10)", 7.5),
        (10.5, 19.5, "#FEF3C7", "64QAM (11–19)", 18.0),
        (19.5, 27.5, "#FCE7F3", "256QAM (20–27)", 23.5),
    ]
    for y0, y1, color, lbl, ly in mod_bands:
        ax_a.axhspan(y0, y1, color=color, alpha=0.38, zorder=0)
        ax_a.text(21.65, ly, lbl, ha="right", va="center", fontsize=6.9, color="#374151", fontweight="bold")

    ax_a.fill_between(sinr_grid, mcs_tr36942_m3, mcs_tr36942, color=C_GRAY, alpha=0.18, zorder=1, label="Margin band (0 to −3 dB)")
    ax_a.step(sinr_grid, mcs_tr36942, where="post", color=C_DARK, linewidth=1.8, zorder=2, label="TR 36.942 (α=0.6, 0 dB)")
    ax_a.step(sinr_grid, mcs_tr36942_m3, where="post", color=C_GRAY, linewidth=1.5, linestyle="--", zorder=2, label="TR 36.942 (α=0.6, −3 dB OLLA/fading)")

    ax_a.errorbar(
        ul_sinr, ul_mcs, xerr=ul_sinr_s, yerr=ul_mcs_s,
        fmt="s", color=C_ORANGE, markersize=5.6, capsize=2.8, elinewidth=0.9,
        markeredgecolor=C_DARK, markeredgewidth=0.4, zorder=5,
        label="UL Measured (OCUDU PUSCH vs. UL MCS)",
    )
    ax_a.errorbar(
        dl_sinr, dl_mcs, xerr=dl_sinr_s, yerr=dl_mcs_s,
        fmt="o", color=C_BLUE, markersize=5.6, capsize=2.8, elinewidth=0.9,
        markeredgecolor=C_DARK, markeredgewidth=0.4, zorder=5,
        label="DL Measured (OAI SSB SINR vs. DL MCS)",
    )

    # Anotações limpas de ângulos-chave (10°, 40°, 90°)
    annot_cfg = [
        (10.0, "ul", (-2, 16), "10°"),
        (40.0, "ul", (-14, 15), "40°"),
        (90.0, "ul", (-14, 16), "90°"),
        (10.0, "dl", (12, -13), "10°"),
        (40.0, "dl", (14, -14), "40°"),
        (90.0, "dl", (14, -15), "90°"),
    ]
    for target_el, kind, xyoff, txt in annot_cfg:
        matches = np.where(np.isclose(elev, target_el))[0]
        if matches.size == 0:
            continue
        i = int(matches[0])
        px = float(ul_sinr[i] if kind == "ul" else dl_sinr[i])
        py = float(ul_mcs[i] if kind == "ul" else dl_mcs[i])
        col = C_ORANGE if kind == "ul" else C_BLUE
        ax_a.annotate(
            txt,
            (px, py),
            textcoords="offset points",
            xytext=xyoff,
            ha="center",
            va="center",
            fontsize=7.2,
            fontweight="bold",
            color=col,
            arrowprops={"arrowstyle": "->", "color": col, "lw": 0.75, "alpha": 0.85},
            bbox={"boxstyle": "round,pad=0.14", "facecolor": "white", "alpha": 0.86, "edgecolor": "none"},
            zorder=7,
        )

    ax_a.set_xlim(3.5, 22.0)
    ax_a.set_ylim(-0.5, 27.5)
    ax_a.set_yticks([0, 4, 5, 10, 11, 15, 19, 20, 24, 27])
    ax_a.set_xlabel("SINR (dB)")
    ax_a.set_ylabel("MCS Index (TS 38.214 Table 5.1.3.1-2)")
    ax_a.set_title("(a) SINR vs. MCS Index (256QAM Table 2)")
    ax_a.legend(loc="upper left", fontsize=7.0, frameon=True, facecolor="white", framealpha=0.93)

    # -----------------------------------------------------------------------
    # Painel (b): Spectral Efficiency (bits/s/Hz) vs. SINR (dB)
    # -----------------------------------------------------------------------
    ax_b.plot(sinr_grid, se_shannon, color=C_GREEN, linewidth=1.8, linestyle=":", zorder=2, label="Ideal Shannon: log2(1 + SINR)")
    ax_b.fill_between(sinr_grid, se_tr36942_m3, se_tr36942, color=C_GRAY, alpha=0.18, zorder=1, label="Margin band (0 to −3 dB)")
    ax_b.plot(sinr_grid, se_tr36942, color=C_DARK, linewidth=1.9, zorder=3, label="TR 36.942 (α=0.6, 0 dB)")
    ax_b.plot(sinr_grid, se_tr36942_m3, color=C_GRAY, linewidth=1.6, linestyle="--", zorder=3, label="TR 36.942 (α=0.6, −3 dB OLLA/fading)")

    ax_b.errorbar(
        ul_sinr, ul_se, xerr=ul_sinr_s, yerr=np.vstack([ul_se_lo, ul_se_hi]),
        fmt="s", color=C_ORANGE, markersize=5.6, capsize=2.8, elinewidth=0.9,
        markeredgecolor=C_DARK, markeredgewidth=0.4, zorder=5,
        label="UL Measured (SE from Table 2)",
    )
    ax_b.errorbar(
        dl_sinr, dl_se, xerr=dl_sinr_s, yerr=np.vstack([dl_se_lo, dl_se_hi]),
        fmt="o", color=C_BLUE, markersize=5.6, capsize=2.8, elinewidth=0.9,
        markeredgecolor=C_DARK, markeredgewidth=0.4, zorder=5,
        label="DL Measured (SE from Table 2)",
    )

    for target_el, kind, xyoff, txt in [
        (10.0, "ul", (-10, 18), "10°"),
        (90.0, "ul", (-10, 18), "90°"),
        (10.0, "dl", (12, -13), "10°"),
        (90.0, "dl", (10, -16), "90°"),
    ]:
        matches = np.where(np.isclose(elev, target_el))[0]
        if matches.size == 0:
            continue
        i = int(matches[0])
        px = float(ul_sinr[i] if kind == "ul" else dl_sinr[i])
        py = float(ul_se[i] if kind == "ul" else dl_se[i])
        col = C_ORANGE if kind == "ul" else C_BLUE
        ax_b.annotate(
            txt,
            (px, py),
            textcoords="offset points",
            xytext=xyoff,
            ha="center",
            va="center",
            fontsize=7.2,
            fontweight="bold",
            color=col,
            arrowprops={"arrowstyle": "->", "color": col, "lw": 0.75, "alpha": 0.85},
            bbox={"boxstyle": "round,pad=0.14", "facecolor": "white", "alpha": 0.86, "edgecolor": "none"},
            zorder=7,
        )

    ax_b.set_xlim(3.5, 22.0)
    ax_b.set_ylim(0.0, 7.6)
    ax_b.set_xlabel("SINR (dB)")
    ax_b.set_ylabel("Spectral Efficiency (bits/s/Hz)")
    ax_b.set_title("(b) Spectral Efficiency vs. Theoretical Limits")
    ax_b.legend(loc="upper left", fontsize=7.0, frameon=True, facecolor="white", framealpha=0.93)

    fig.suptitle(
        "Theoretical Link-Adaptation Validation — OCUDU Real MAC (mcs_table=qam256, TS 38.214 Table 5.1.3.1-2) vs. TR 36.942",
        fontsize=10.6,
        fontweight="bold",
        y=1.01,
    )

    out_dir.mkdir(parents=True, exist_ok=True)
    png_path = out_dir / f"{out_stem}.png"
    pdf_path = out_dir / f"{out_stem}.pdf"
    fig.savefig(png_path, bbox_inches="tight", dpi=300)
    fig.savefig(pdf_path, bbox_inches="tight")
    plt.close(fig)
    return png_path, pdf_path


def main() -> int:
    ap = argparse.ArgumentParser(description="Plota fig15_sinr_vs_mcs_theoretical.{png,pdf} (IEEE).")
    ap.add_argument("--input", type=Path, default=Path("logs/elev_sweep_rural_5mhz.csv"))
    ap.add_argument("--out-dir", type=Path, default=Path("docs/figures"))
    ap.add_argument("--out-stem", default="fig15_sinr_vs_mcs_theoretical")
    args = ap.parse_args()

    if not args.input.exists():
        raise FileNotFoundError(f"Arquivo CSV não encontrado: {args.input}")
    png_p, pdf_p = plot_fig15(args.input, args.out_dir, out_stem=args.out_stem)
    print(f"[OK] Gerado: {png_p} e {pdf_p}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
