#!/usr/bin/env python3
"""Gera a figura IEEE fig14_elevation_cqi_mcs.{png,pdf} a partir da varredura 10°–90°.

Compatível com Python 3.11 (sem barra invertida dentro de f-strings).
Padrão visual IEEE consistente com plot_results_m7_m9.py e plot_results_m10.py.
"""

from __future__ import annotations

import argparse
import csv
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

# Paleta colorblind-safe Okabe-Ito adaptada (consistente com fig1..fig13)
C_BLUE = "#0072B2"
C_ORANGE = "#D55E00"
C_GREEN = "#009E73"
C_PURPLE = "#CC79A7"
C_CYAN = "#56B4E9"
C_GRAY = "#6B7280"


def _col(rows: list[dict[str, str]], key: str) -> np.ndarray:
    vals: list[float] = []
    for r in rows:
        raw = r.get(key, "")
        if raw in ("", None, "None", "null"):
            vals.append(np.nan)
        else:
            try:
                vals.append(float(raw))
            except ValueError:
                vals.append(np.nan)
    return np.array(vals, dtype=np.float64)


def _plot_with_err(
    ax: plt.Axes,
    x: np.ndarray,
    y: np.ndarray,
    yerr: np.ndarray,
    label: str,
    color: str,
    marker: str,
    linestyle: str = "-",
) -> None:
    mask = np.isfinite(y)
    if not np.any(mask):
        return
    e = np.where(np.isfinite(yerr[mask]), yerr[mask], 0.0)
    ax.errorbar(
        x[mask],
        y[mask],
        yerr=e,
        label=label,
        color=color,
        marker=marker,
        markersize=5.6,
        linewidth=1.9,
        linestyle=linestyle,
        capsize=3.0,
        elinewidth=1.0,
        alpha=0.95,
    )


def plot_elevation_sweep(
    csv_path: Path,
    out_dir: Path,
    out_stem: str = "fig14_elevation_cqi_mcs",
    title_profile: str | None = None,
) -> tuple[Path, Path]:
    with csv_path.open("r", encoding="utf-8", newline="") as f:
        rows = list(csv.DictReader(f))
    if not rows:
        raise ValueError(f"CSV vazio: {csv_path}")

    rows.sort(key=lambda r: float(r["elevation_deg"]))
    elev = _col(rows, "elevation_deg")
    rng_km = _col(rows, "slant_range_km")
    dl_sinr = _col(rows, "dl_sinr_db_mean")
    dl_sinr_s = _col(rows, "dl_sinr_db_std")
    ul_sinr = _col(rows, "ul_sinr_db_mean")
    ul_sinr_s = _col(rows, "ul_sinr_db_std")
    rsrp = _col(rows, "rsrp_dbm_mean")
    rsrp_s = _col(rows, "rsrp_dbm_std")
    ue_cqi = _col(rows, "ue_cqi_mean")
    ue_cqi_s = _col(rows, "ue_cqi_std")
    dl_mcs = _col(rows, "dl_mcs_mean")
    dl_mcs_s = _col(rows, "dl_mcs_std")
    ul_mcs = _col(rows, "ul_mcs_mean")
    ul_mcs_s = _col(rows, "ul_mcs_std")

    sources = sorted({r.get("mcs_source", "none") for r in rows if r.get("mcs_source")})
    mcs_tag = "ocudu_mac_real" if "ocudu_mac_real" in sources else (sources[0] if sources else "none")
    prof_label = title_profile if title_profile else csv_path.stem.replace("elev_sweep_", "")

    fig, (ax_a, ax_b) = plt.subplots(1, 2, figsize=(11.8, 4.45))
    fig.subplots_adjust(wspace=0.46)

    # Painel (a): DL/UL SINR (esq.), Slant Range km (dir. 1) e RSRP dBm (dir. 2 deslocado)
    _plot_with_err(ax_a, elev, dl_sinr, dl_sinr_s, "DL SINR (OAI UE, dB)", C_BLUE, "o")
    _plot_with_err(ax_a, elev, ul_sinr, ul_sinr_s, "UL SINR (OCUDU PUSCH, dB)", C_GREEN, "s")
    ax_a.set_xlabel("Elevation Angle (deg)")
    ax_a.set_ylabel("SINR (dB)", color=C_BLUE)
    ax_a.tick_params(axis="y", labelcolor=C_BLUE)
    ax_a.set_xlim(7, 93)
    ax_a.set_xticks(np.arange(10, 91, 10))
    ax_a.set_title("(a) Link Budget vs. Elevation Angle")

    ax_a_rng = ax_a.twinx()
    ax_a_rng.spines["top"].set_visible(False)
    ax_a_rng.spines["right"].set_visible(True)
    ax_a_rng.grid(False)
    ax_a_rng.plot(elev, rng_km, color=C_GRAY, linestyle="--", linewidth=1.7, marker="^", markersize=4.5, label="Slant Range (km)")
    ax_a_rng.set_ylabel("Slant Range (km)", color=C_GRAY)
    ax_a_rng.tick_params(axis="y", labelcolor=C_GRAY)

    ax_a_rsrp = ax_a.twinx()
    ax_a_rsrp.spines["top"].set_visible(False)
    ax_a_rsrp.spines["right"].set_position(("outward", 50))
    ax_a_rsrp.spines["right"].set_visible(True)
    ax_a_rsrp.grid(False)
    if np.any(np.isfinite(rsrp)):
        _plot_with_err(ax_a_rsrp, elev, rsrp, rsrp_s, "RSRP (OAI UE, dBm)", C_PURPLE, "D", linestyle=":")
    ax_a_rsrp.set_ylabel("RSRP (dBm)", color=C_PURPLE)
    ax_a_rsrp.tick_params(axis="y", labelcolor=C_PURPLE)

    h1, l1 = ax_a.get_legend_handles_labels()
    h2, l2 = ax_a_rng.get_legend_handles_labels()
    h3, l3 = ax_a_rsrp.get_legend_handles_labels()
    ax_a.legend(
        h1 + h2 + h3,
        l1 + l2 + l3,
        loc="upper center",
        bbox_to_anchor=(0.5, -0.17),
        ncol=2,
        fontsize=7.6,
        frameon=True,
        facecolor="white",
        framealpha=0.95,
    )

    # Painel (b): CQI (OAI UE) e DL/UL MCS reais (OCUDU gNB MAC) com barras ±1σ
    _plot_with_err(ax_b, elev, dl_mcs, dl_mcs_s, "DL MCS (OCUDU MAC)", C_BLUE, "o")
    _plot_with_err(ax_b, elev, ul_mcs, ul_mcs_s, "UL MCS (OCUDU MAC)", C_ORANGE, "s")
    _plot_with_err(ax_b, elev, ue_cqi, ue_cqi_s, "CQI (OAI UE)", C_GREEN, "^", linestyle="--")
    ax_b.set_xlabel("Elevation Angle (deg)")
    ax_b.set_ylabel("Index (CQI: 0-15 | MCS: 0-28)")
    ax_b.set_xlim(7, 93)
    ax_b.set_xticks(np.arange(10, 91, 10))
    ax_b.set_ylim(-0.5, 29.5)
    ax_b.set_title(f"(b) Link Adaptation: CQI & Real MCS ({mcs_tag})")
    ax_b.legend(loc="upper left", fontsize=7.8, frameon=True, facecolor="white", framealpha=0.90)

    fig.suptitle(
        f"LEO Elevation Sweep (10-90 deg, n256, 5 MHz, 7.68 Msps, profile={prof_label})",
        fontsize=11.0,
        fontweight="bold",
        y=1.02,
    )

    out_dir.mkdir(parents=True, exist_ok=True)
    png_path = out_dir / f"{out_stem}.png"
    pdf_path = out_dir / f"{out_stem}.pdf"
    fig.savefig(png_path, bbox_inches="tight", dpi=300)
    fig.savefig(pdf_path, bbox_inches="tight")
    plt.close(fig)
    return png_path, pdf_path


def main() -> int:
    ap = argparse.ArgumentParser(description="Plota fig14_elevation_cqi_mcs.{png,pdf} (IEEE).")
    ap.add_argument("--input", type=Path, default=None, help="CSV gerado por ran/elevation_metrics.py")
    ap.add_argument("--channel-profile", default="rural")
    ap.add_argument("--out-dir", type=Path, default=Path("docs/figures"))
    ap.add_argument("--out-stem", default="fig14_elevation_cqi_mcs")
    args = ap.parse_args()

    csv_path = args.input if args.input is not None else Path(f"logs/elev_sweep_{args.channel_profile}_5mhz.csv")
    if not csv_path.exists():
        raise FileNotFoundError(f"Arquivo CSV não encontrado: {csv_path}")
    png_p, pdf_p = plot_elevation_sweep(csv_path, args.out_dir, out_stem=args.out_stem, title_profile=args.channel_profile)
    print(f"[OK] Gerado: {png_p} e {pdf_p}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
