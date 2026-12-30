#!/usr/bin/env python3
"""Gera as figuras IEEE/ACM fig7..fig11 (PNG 300 DPI + PDF vetorial) em docs/figures/.

Lê 100% dos dados diretamente dos logs reais em `logs/` (sem inventar métricas):
  - fig7:  logs/m7_walker_ping.log, logs/m7_tle_ping.log, logs/m7_{walker,tle}_telemetry.csv
           (+ opcional logs/m7_{walker,tle}_ho_events.json)
  - fig8:  logs/m8_{walker,tle}_ues.json, logs/m8_{walker,tle}_ue{1,2,3}_ping.log,
           logs/m8_{walker,tle}_ho_events.json
           (painel (a) também aceita geometria determinística de ran/ue_gen.py se ues.json faltar)
  - fig9:  logs/m9_comparison.csv, logs/m9_{baseline,a3,t1,d1}_summary.json
  - fig10: logs/m9_{baseline,a3,t1,d1}_ho_events.json, logs/m9_{baseline,a3,t1,d1}_hops.csv
  - fig11: logs/bench_cpu_vs_opencl_docker.csv

Quando executado em um ambiente onde os logs do servidor `galactus` não estão presentes,
nenhum dado sintético é inventado: cada figura ausente é reportada e ignorada de forma limpa.
Use `--strict` para falhar com código != 0 caso qualquer log obrigatório esteja ausente.
"""

from __future__ import annotations

import argparse
import csv
import json
import math
import os
import re
import sys
from pathlib import Path
from typing import Any

os.environ.setdefault("MPLCONFIGDIR", "/tmp/matplotlib_ntn5g")

import matplotlib as mpl
import matplotlib.pyplot as plt
import numpy as np

# Estilo IEEE/ACM consistente com scripts/plot_results.py (fig1..fig6)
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

# Paleta colorblind-safe (Okabe-Ito adaptada — mesma de fig1..fig6)
C_BLUE = "#0072B2"
C_ORANGE = "#D55E00"
C_GREEN = "#009E73"
C_PURPLE = "#CC79A7"
C_CYAN = "#56B4E9"
C_AMBER = "#E69F00"
C_DARK = "#2B2B2B"
C_GRAY = "#6B7280"

_RE_PING_D = re.compile(
    r"(?:\[([0-9.]+)\]\s+)?.*?icmp_seq=([0-9]+).*?(?:time|tempo)=([0-9.]+)\s*ms"
)


def save_fig(fig: plt.Figure, out_dir: Path, stem: str) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    fig.savefig(out_dir / f"{stem}.png", bbox_inches="tight", dpi=300)
    fig.savefig(out_dir / f"{stem}.pdf", bbox_inches="tight")
    plt.close(fig)


def parse_ping_series(path: Path) -> tuple[np.ndarray, np.ndarray, np.ndarray, int]:
    """Lê ping -D (-i 0.1) retornando (t_rel_s, seqs, rtts_ms, tx_est)."""
    if not path.exists():
        return np.array([]), np.array([]), np.array([]), 0
    ts_list: list[float] = []
    seq_list: list[int] = []
    rtt_list: list[float] = []
    tx_est = 0
    text = path.read_text(encoding="utf-8", errors="ignore")
    for line in text.splitlines():
        m_sum = re.search(r"([0-9]+)\s+packets transmitted", line)
        if m_sum:
            tx_est = int(m_sum.group(1))
            continue
        m = _RE_PING_D.search(line)
        if not m:
            continue
        ts = float(m.group(1)) if m.group(1) else float(m.group(2)) * 0.1
        seq = int(m.group(2))
        rtt = float(m.group(3))
        ts_list.append(ts)
        seq_list.append(seq)
        rtt_list.append(rtt)
    if not ts_list:
        return np.array([]), np.array([]), np.array([]), tx_est
    ts_arr = np.array(ts_list, dtype=np.float64)
    t_rel = ts_arr - ts_arr[0]
    seq_arr = np.array(seq_list, dtype=np.int64)
    rtt_arr = np.array(rtt_list, dtype=np.float64)
    if tx_est == 0:
        tx_est = int(seq_arr[-1])
    return t_rel, seq_arr, rtt_arr, tx_est


def detect_ho_gaps(t_rel: np.ndarray, rtts: np.ndarray, gap_thresh_s: float = 0.25) -> list[tuple[float, float, float]]:
    """Detecta maiores gaps inter-ping (t_prev, t_curr, gap_ms) para destacar HO #1 e HO #2."""
    gaps: list[tuple[float, float, float]] = []
    if t_rel.size < 2:
        return gaps
    for i in range(1, t_rel.size):
        dt_s = float(t_rel[i] - t_rel[i - 1])
        if dt_s >= gap_thresh_s:
            gaps.append((float(t_rel[i - 1]), float(t_rel[i]), dt_s * 1000.0))
    gaps.sort(key=lambda x: x[2], reverse=True)
    top2 = sorted(gaps[:2], key=lambda x: x[0])
    return top2


def read_csv_dicts(path: Path) -> list[dict[str, str]]:
    if not path.exists():
        return []
    with path.open("r", encoding="utf-8", newline="") as f:
        return list(csv.DictReader(f))


def _safe_float(val: Any) -> float:
    try:
        return float(val)
    except (TypeError, ValueError):
        return float("nan")


# ---------------------------------------------------------------------------
# Figura 7 — Marco 7: Constelação N=5 (Walker vs. TLE/SGP4, 2 relays ISL)
# ---------------------------------------------------------------------------
def plot_fig7_m7(log_dir: Path, out_dir: Path) -> tuple[bool, str]:
    w_ping = log_dir / "m7_walker_ping.log"
    t_ping = log_dir / "m7_tle_ping.log"
    w_tel = log_dir / "m7_walker_telemetry.csv"
    t_tel = log_dir / "m7_tle_telemetry.csv"

    if not w_ping.exists() and not t_ping.exists():
        return False, "Ausentes: logs/m7_walker_ping.log e logs/m7_tle_ping.log"

    series = [
        ("Walker-Delta (N=5, 2 relays ISL)", w_ping, w_tel, C_BLUE),
        ("TLE / SGP4 (N=5, 2 relays ISL)", t_ping, t_tel, C_ORANGE),
    ]
    available = [s for s in series if s[1].exists()]
    fig, axes = plt.subplots(len(available), 1, figsize=(8.2, 3.15 * len(available)), sharex=True)
    if len(available) == 1:
        axes = [axes]

    fig.suptitle(
        "Marco 7 — Constelação LEO N=5 (Walker-Delta vs. TLE/SGP4) sobre ISL Multi-Hop ns-3.43",
        fontsize=11.0,
        fontweight="bold",
        y=0.99,
    )

    for ax, (title, p_path, tel_path, color) in zip(axes, available):
        t_rel, seqs, rtts, tx_est = parse_ping_series(p_path)
        if t_rel.size == 0:
            ax.text(0.5, 0.5, f"Sem amostras válidas em {p_path.name}", ha="center", va="center", transform=ax.transAxes)
            continue
        deliv_pct = (rtts.size / max(tx_est, 1)) * 100.0
        rtt_med = float(np.median(rtts))
        rtt_mean = float(np.mean(rtts))

        ax.plot(t_rel, rtts, color=color, lw=1.05, alpha=0.88, label=f"RTT ICMP 10 Hz (μ={rtt_mean:.1f} ms, med={rtt_med:.1f} ms)")
        gaps = detect_ho_gaps(t_rel, rtts, gap_thresh_s=0.35)
        y_top = float(np.nanpercentile(rtts, 99.5)) * 1.28 + 30.0
        ax.set_ylim(max(0.0, float(np.min(rtts)) - 15.0), max(y_top, 260.0))

        for h_idx, (t0, t1, hit_ms) in enumerate(gaps, start=1):
            ax.axvspan(t0, t1, color=C_AMBER if h_idx == 1 else C_GREEN, alpha=0.22, zorder=1)
            ax.axvline(t0, color=C_DARK, lw=0.8, ls="--", alpha=0.7)
            lbl = f"HO #{h_idx}\n({('SAT1→2' if h_idx == 1 else 'SAT2→3')})\nHIT={hit_ms:.1f} ms"
            y_pos = ax.get_ylim()[1] * 0.94
            ax.text(
                (t0 + t1) / 2.0,
                y_pos,
                lbl,
                ha="center",
                va="top",
                fontsize=7.6,
                fontweight="bold",
                color=C_DARK,
                bbox={"boxstyle": "round,pad=0.2", "facecolor": "white", "edgecolor": C_GRAY, "alpha": 0.88},
            )

        # Sobrepõe latência ISL (eixo secundário) se CSV de telemetria existir
        if tel_path.exists():
            rows = read_csv_dicts(tel_path)
            t_orb = np.array([_safe_float(r.get("t_pass_s")) for r in rows], dtype=np.float64)
            isl_ms = np.array([_safe_float(r.get("isl_delay_ms")) for r in rows], dtype=np.float64)
            valid = np.isfinite(t_orb) & np.isfinite(isl_ms) & (isl_ms > 0.0)
            if np.any(valid):
                ax2 = ax.twinx()
                ax2.spines["top"].set_visible(False)
                ax2.plot(t_orb[valid], isl_ms[valid], color=C_PURPLE, lw=1.35, ls="-.", alpha=0.85, label="ISL one-way (ms)")
                ax2.set_ylabel("ISL one-way (ms)", color=C_PURPLE)
                ax2.tick_params(axis="y", labelcolor=C_PURPLE)
                ax2.grid(False)
                l1, lb1 = ax.get_legend_handles_labels()
                l2, lb2 = ax2.get_legend_handles_labels()
                ax.legend(l1 + l2, lb1 + lb2, loc="upper right", frameon=True, facecolor="white", framealpha=0.9)
            else:
                ax.legend(loc="upper right", frameon=True, facecolor="white", framealpha=0.9)
        else:
            ax.legend(loc="upper right", frameon=True, facecolor="white", framealpha=0.9)

        ax.set_ylabel("RTT ICMP (ms)")
        ax.set_title(f"{title} — Entrega: {rtts.size}/{tx_est} ({deliv_pct:.2f}%)", fontsize=9.8, fontweight="bold")

    axes[-1].set_xlabel("Tempo na janela de ping (s)")
    fig.tight_layout(rect=[0, 0, 1, 0.965])
    save_fig(fig, out_dir, "fig7_m7_constellation_walker_vs_tle")
    return True, "fig7_m7_constellation_walker_vs_tle.{png,pdf}"


# ---------------------------------------------------------------------------
# Figura 8 — Marco 8: Multi-UE 3D Geográfico (N=5 x M=3, R=5 km)
# ---------------------------------------------------------------------------
def _load_or_generate_ues_doc(log_dir: Path) -> tuple[dict[str, Any] | None, str]:
    for cand in (log_dir / "m8_walker_ues.json", log_dir / "m8_tle_ues.json", Path("configs/generated/ues.json")):
        if cand.exists():
            return json.loads(cand.read_text(encoding="utf-8")), str(cand)
    # Fallback determinístico usando o gerador real do repositório (sem alterar configs/generated/)
    ran_dir = Path(__file__).resolve().parent.parent / "ran"
    if str(ran_dir) not in sys.path:
        sys.path.insert(0, str(ran_dir))
    try:
        import ue_gen  # type: ignore
        import tempfile

        with tempfile.TemporaryDirectory() as td:
            doc = ue_gen.generate_ues(
                num_ues=3,
                center_lat_deg=-21.1775,
                center_lon_deg=-47.8103,
                radius_km=5.0,
                alt_m=546.0,
                alt_std_m=0.0,
                seed=42,
                ipc_dir="/tmp/ntn5g",
                out_dir=Path(td),
            )
            return doc, "ran/ue_gen.py (seed=42, R=5 km)"
    except Exception:
        return None, ""


def plot_fig8_m8(log_dir: Path, out_dir: Path) -> tuple[bool, str]:
    ues_doc, ues_src = _load_or_generate_ues_doc(log_dir)
    if ues_doc is None:
        return False, "Ausente: logs/m8_*_ues.json e falha ao importar ran/ue_gen.py"

    has_walker = any((log_dir / f"m8_walker_ue{u}_ping.log").exists() for u in (1, 2, 3))
    has_tle = any((log_dir / f"m8_tle_ue{u}_ping.log").exists() for u in (1, 2, 3))

    fig, (ax_geo, ax_rtt) = plt.subplots(1, 2, figsize=(9.4, 4.35), gridspec_kw={"width_ratios": [1.0, 1.28]})
    fig.suptitle(
        "Marco 8 — Multi-UE 3D Geográfico (N=5 × M=3, R=5 km, Ribeirão Preto-SP)",
        fontsize=11.0,
        fontweight="bold",
        y=0.99,
    )

    # Painel (a): distribuição espacial ENU (m -> km) + círculo de referência R=5 km
    center_circle = plt.Circle((0.0, 0.0), 5.0, fill=False, edgecolor=C_GRAY, linestyle="--", linewidth=1.1, label="Raio R = 5 km")
    sigma_circle = plt.Circle((0.0, 0.0), 2.5, fill=False, edgecolor=C_CYAN, linestyle=":", linewidth=1.0, label="σ = R/2 = 2.5 km")
    ax_geo.add_patch(center_circle)
    ax_geo.add_patch(sigma_circle)
    ax_geo.scatter([0.0], [0.0], marker="+", s=90, color=C_DARK, linewidths=1.5, zorder=4, label="Centro (-21.1775°, -47.8103°)")

    ue_colors = {1: C_BLUE, 2: C_ORANGE, 3: C_GREEN}
    for ue in ues_doc.get("ues", []):
        u = int(ue["ue_idx"])
        e_km = float(ue["enu_m"][0]) / 1000.0
        n_km = float(ue["enu_m"][1]) / 1000.0
        d_km = math.hypot(e_km, n_km)
        col = ue_colors.get(u, C_PURPLE)
        ax_geo.plot([0.0, e_km], [0.0, n_km], color=col, lw=0.9, ls="-.", alpha=0.65, zorder=2)
        ax_geo.scatter([e_km], [n_km], s=110, color=col, edgecolor=C_DARK, linewidth=0.9, zorder=5)
        dx = 0.25 if e_km >= 0 else -0.25
        ha = "left" if e_km >= 0 else "right"
        dy = 0.35 if n_km >= 0 else -0.45
        ax_geo.text(
            e_km + dx,
            n_km + dy,
            f"UE{u}\n({d_km:.2f} km)\nalt={float(ue['alt_m']):.1f} m",
            fontsize=7.6,
            fontweight="bold",
            color=col,
            ha=ha,
            va="center",
            bbox={"boxstyle": "round,pad=0.18", "facecolor": "white", "edgecolor": col, "alpha": 0.88},
        )

    ax_geo.set_xlim(-6.8, 6.8)
    ax_geo.set_ylim(-5.8, 5.8)
    ax_geo.set_aspect("equal", adjustable="box")
    ax_geo.set_xlabel("Leste — E (km)")
    ax_geo.set_ylabel("Norte — N (km)")
    ax_geo.set_title("(a) Geometria ENU 2D/3D (TR 38.821: +1,5 m)", fontsize=9.8, fontweight="bold")
    ax_geo.legend(loc="upper right", fontsize=7.2, frameon=True, facecolor="white", framealpha=0.9)

    # Painel (b): boxplot RTT / HIT por UE em Walker vs TLE (dados reais)
    if has_walker or has_tle:
        positions: list[float] = []
        data: list[np.ndarray] = []
        colors: list[str] = []
        xlabels: list[str] = []
        pos = 1.0
        hit_notes: list[str] = []

        for u in (1, 2, 3):
            for mode_key, mode_lbl, col in [("walker", "Walker", C_BLUE), ("tle", "TLE", C_ORANGE)]:
                p_log = log_dir / f"m8_{mode_key}_ue{u}_ping.log"
                if not p_log.exists():
                    continue
                t_rel, _seqs, rtts, tx_est = parse_ping_series(p_log)
                if rtts.size == 0:
                    continue
                positions.append(pos)
                data.append(rtts)
                colors.append(col)
                xlabels.append(f"UE{u}\n{mode_lbl}\n({rtts.size}/{tx_est})")
                gaps = detect_ho_gaps(t_rel, rtts, gap_thresh_s=0.35)
                if gaps:
                    hit_str = "/".join(f"{g[2]:.0f}" for g in gaps)
                    hit_notes.append(f"UE{u} {mode_lbl}: {hit_str} ms")
                pos += 1.0
            pos += 0.45

        bp = ax_rtt.boxplot(
            data,
            positions=positions,
            widths=0.68,
            patch_artist=True,
            showfliers=True,
            flierprops={"marker": ".", "markersize": 3.0, "alpha": 0.45},
            medianprops={"color": C_DARK, "linewidth": 1.4},
        )
        for patch, col in zip(bp["boxes"], colors):
            patch.set_facecolor(col)
            patch.set_alpha(0.72)
            patch.set_edgecolor(C_DARK)

        ax_rtt.set_xticks(positions)
        ax_rtt.set_xticklabels(xlabels, fontsize=7.6)
        ax_rtt.set_ylabel("RTT ICMP 10 Hz (ms)")
        ax_rtt.set_title("(b) Distribuição de RTT por UE (Walker vs. TLE)", fontsize=9.8, fontweight="bold")
        if hit_notes:
            ax_rtt.text(
                0.02,
                0.97,
                "HITs detectados (ms):\n" + "\n".join(hit_notes[:6]),
                transform=ax_rtt.transAxes,
                ha="left",
                va="top",
                fontsize=7.0,
                bbox={"boxstyle": "round,pad=0.25", "facecolor": "white", "edgecolor": C_GRAY, "alpha": 0.9},
            )
    else:
        ax_rtt.axis("off")
        ax_rtt.text(
            0.5,
            0.5,
            "Painel (b) aguardando logs reais do servidor galactus:\n"
            "  logs/m8_walker_ue{1,2,3}_ping.log\n"
            "  logs/m8_tle_ue{1,2,3}_ping.log\n\n"
            f"Geometria do painel (a) gerada de:\n  {ues_src}\n\n"
            "Execute após copiar os logs:\n"
            "  python3 scripts/plot_results_m7_m9.py",
            ha="center",
            va="center",
            fontsize=8.4,
            color=C_DARK,
            bbox={"boxstyle": "round,pad=0.45", "facecolor": "#F9FAFB", "edgecolor": C_GRAY},
        )

    fig.tight_layout(rect=[0, 0, 1, 0.955])
    save_fig(fig, out_dir, "fig8_m8_multi_ue_3d_geometry")
    suffix = "" if (has_walker or has_tle) else " (somente painel (a); logs M8 ausentes localmente)"
    return True, f"fig8_m8_multi_ue_3d_geometry.{{png,pdf}}{suffix}"


# ---------------------------------------------------------------------------
# Figura 9 — Marco 9: Comparação dos 4 Modos (baseline | a3 | t1 | d1)
# ---------------------------------------------------------------------------
def plot_fig9_m9_comparison(log_dir: Path, out_dir: Path) -> tuple[bool, str]:
    comp_csv = log_dir / "m9_comparison.csv"
    rows: list[dict[str, Any]] = []
    order = ["baseline", "a3", "t1", "d1"]

    if comp_csv.exists():
        raw_rows = read_csv_dicts(comp_csv)
        by_mode = {str(r.get("ho_mode", "")).strip(): r for r in raw_rows}
        for m in order:
            if m in by_mode:
                rows.append(by_mode[m])
    else:
        for m in order:
            p = log_dir / f"m9_{m}_summary.json"
            if p.exists():
                rows.append(json.loads(p.read_text(encoding="utf-8")))

    if not rows:
        return False, "Ausentes: logs/m9_comparison.csv e logs/m9_*_summary.json"

    modes = [str(r.get("ho_mode", "?")) for r in rows]
    x = np.arange(len(modes))

    xnap = np.array([_safe_float(r.get("xnap_prep_ms")) for r in rows])
    ngap = np.array([_safe_float(r.get("ngap_path_switch_ms")) for r in rows])
    cp_lat = np.array([_safe_float(r.get("cp_ho_latency_ms")) for r in rows])
    hit = np.array([_safe_float(r.get("hit_ms")) for r in rows])
    deliv = np.array([_safe_float(r.get("ping_delivery_pct")) for r in rows])
    elev = np.array([_safe_float(r.get("avg_trigger_elev_deg")) for r in rows])

    fig, (ax_lat, ax_del) = plt.subplots(1, 2, figsize=(9.6, 4.15), gridspec_kw={"width_ratios": [1.35, 1.0]})
    fig.suptitle(
        "Marco 9 — Comparação dos Gatilhos de Mobilidade NTN 3GPP TS 38.331",
        fontsize=11.0,
        fontweight="bold",
        y=0.99,
    )

    w = 0.20
    metrics = [
        ("XnAP Prep", xnap, C_CYAN),
        ("NGAP PathSwitch", ngap, C_GREEN),
        ("CP Latency", cp_lat, C_BLUE),
        ("HIT (User Plane)", hit, C_ORANGE),
    ]
    for i, (lbl, vals, col) in enumerate(metrics):
        bars = ax_lat.bar(x + (i - 1.5) * w, np.nan_to_num(vals, nan=0.0), width=w, color=col, edgecolor=C_DARK, lw=0.6, label=lbl, zorder=3)
        for b, v in zip(bars, vals):
            if np.isfinite(v):
                ax_lat.text(
                    b.get_x() + b.get_width() / 2.0,
                    b.get_height() + 12.0,
                    f"{v:.0f}",
                    ha="center",
                    va="bottom",
                    fontsize=6.8,
                    color=C_DARK,
                    rotation=90,
                )

    ax_lat.set_xticks(x)
    ax_lat.set_xticklabels([m.upper() for m in modes], fontweight="bold")
    ax_lat.set_ylabel("Latência (ms)")
    ax_lat.set_title("(a) Latências de Plano de Controle e HIT", fontsize=9.8, fontweight="bold")
    max_y = np.nanmax(np.concatenate([xnap, ngap, cp_lat, hit])) if np.any(np.isfinite(hit)) else 500.0
    ax_lat.set_ylim(0.0, float(max_y) * 1.28)
    ax_lat.legend(loc="upper left", fontsize=7.6, frameon=True, facecolor="white", framealpha=0.9)

    # Painel (b): DELIV% (barras) + ELEV° média no disparo (eixo secundário)
    bars_d = ax_del.bar(x, np.nan_to_num(deliv, nan=0.0), width=0.52, color=C_GREEN, alpha=0.80, edgecolor=C_DARK, lw=0.7, label="Entrega ICMP (%)", zorder=3)
    for b, v, r in zip(bars_d, deliv, rows):
        hops_lbl = str(r.get("hops_confirmed", ""))
        if not hops_lbl and "hops_total" in r:
            hops_lbl = f"{r.get('hops_confirmed', 0)}/{r.get('hops_total', 0)}"
        if np.isfinite(v):
            ax_del.text(
                b.get_x() + b.get_width() / 2.0,
                max(b.get_height() - 5.5, 2.0),
                f"{v:.2f}%\n{hops_lbl}",
                ha="center",
                va="top",
                fontsize=7.1,
                fontweight="bold",
                color="white",
            )
    ax_del.set_xticks(x)
    ax_del.set_xticklabels([m.upper() for m in modes], fontweight="bold")
    ax_del.set_ylabel("Entrega ICMP (%)", color=C_GREEN)
    ax_del.set_ylim(0.0, 108.0)
    ax_del.set_title("(b) Entrega de Pacotes e Elevação no Disparo", fontsize=9.8, fontweight="bold")

    ax_el = ax_del.twinx()
    ax_el.spines["top"].set_visible(False)
    valid_e = np.isfinite(elev)
    if np.any(valid_e):
        ax_el.plot(x[valid_e], elev[valid_e], color=C_PURPLE, marker="D", markersize=6.5, lw=1.8, label="Elev. média servidora (°)", zorder=5)
        for xi, ei in zip(x[valid_e], elev[valid_e]):
            ax_el.text(xi, ei + 1.4, f"{ei:.1f}°", ha="center", va="bottom", fontsize=7.6, fontweight="bold", color=C_PURPLE)
    ax_el.set_ylabel("Elevação média no disparo (°)", color=C_PURPLE)
    ax_el.tick_params(axis="y", labelcolor=C_PURPLE)
    ax_el.set_ylim(25.0, 72.0)
    ax_el.grid(False)

    l1, lb1 = ax_del.get_legend_handles_labels()
    l2, lb2 = ax_el.get_legend_handles_labels()
    ax_del.legend(l1 + l2, lb1 + lb2, loc="lower left", fontsize=7.4, frameon=True, facecolor="white", framealpha=0.92)

    fig.tight_layout(rect=[0, 0, 1, 0.955])
    save_fig(fig, out_dir, "fig9_m9_trigger_comparison")
    return True, "fig9_m9_trigger_comparison.{png,pdf}"


# ---------------------------------------------------------------------------
# Figura 10 — Marco 9: Linha do Tempo & Métricas Físicas dos Triggers 3GPP
# ---------------------------------------------------------------------------
def plot_fig10_m9_timeline(log_dir: Path, out_dir: Path) -> tuple[bool, str]:
    mode_cfg = [
        ("t1", "T1 (TS 38.331 §5.5.4.15c)", C_GREEN, "s"),
        ("baseline", "Baseline (timer)", C_GRAY, "o"),
        ("a3", "A3 (TS 38.331 §5.5.4.4)", C_BLUE, "^"),
        ("d1", "D1 (TS 38.331 §5.5.4.15a)", C_ORANGE, "D"),
    ]
    loaded: dict[str, list[dict[str, Any]]] = {}
    for m, _lbl, _col, _mk in mode_cfg:
        ev_path = log_dir / f"m9_{m}_ho_events.json"
        csv_path = log_dir / f"m9_{m}_hops.csv"
        if ev_path.exists():
            doc = json.loads(ev_path.read_text(encoding="utf-8"))
            loaded[m] = list(doc.get("hops", []))
        elif csv_path.exists():
            loaded[m] = read_csv_dicts(csv_path)

    if not loaded:
        return False, "Ausentes: logs/m9_*_ho_events.json e logs/m9_*_hops.csv"

    fig, axes = plt.subplots(3, 1, figsize=(8.8, 7.2), sharex=True)
    fig.suptitle(
        "Marco 9 — Instante e Estado Físico de Disparo dos Gatilhos 3GPP (Hops Reais)",
        fontsize=11.0,
        fontweight="bold",
        y=0.99,
    )

    ax_el, ax_snr, ax_d = axes
    for m, lbl, col, mk in mode_cfg:
        hops = loaded.get(m, [])
        if not hops:
            continue
        ts, els, snrs, drefs, mets = [], [], [], [], []
        for h in hops:
            t_val = _safe_float(h.get("trigger_time_s"))
            el_val = _safe_float(h.get("serving_elev_deg"))
            snr_val = _safe_float(h.get("serving_snr_db"))
            dr_val = _safe_float(h.get("serving_dist_ref_km"))
            met_raw = h.get("trigger_condition_met", False)
            met_ok = met_raw is True or str(met_raw).strip().lower() == "true"
            if np.isfinite(t_val) and np.isfinite(el_val) and el_val > 0.0:
                ts.append(t_val)
                els.append(el_val)
                snrs.append(snr_val)
                drefs.append(dr_val)
                mets.append(met_ok)

        if not ts:
            continue
        ts_a = np.array(ts)
        el_a = np.array(els)
        snr_a = np.array(snrs)
        dr_a = np.array(drefs)
        met_a = np.array(mets, dtype=bool)

        for ax, ys in ((ax_el, el_a), (ax_snr, snr_a), (ax_d, dr_a)):
            valid = np.isfinite(ys)
            if not np.any(valid):
                continue
            ok = valid & met_a
            fb = valid & (~met_a)
            if np.any(ok):
                ax.scatter(ts_a[ok], ys[ok], color=col, marker=mk, s=58, edgecolor=C_DARK, lw=0.6, label=lbl, zorder=4)
            if np.any(fb):
                ax.scatter(ts_a[fb], ys[fb], facecolor="none", edgecolor=col, marker=mk, s=58, lw=1.3, label=f"{lbl} (fallback)", zorder=3)

    # Linhas de referência dos limiares calibrados (b44d182)
    ax_el.axhline(54.0, color=C_GREEN, ls=":", lw=1.0, alpha=0.8, label="T1 elev. ref. (54°)")
    ax_el.axhline(25.0, color=C_DARK, ls="--", lw=0.8, alpha=0.6, label="Piso mínimo HO (25°)")
    ax_d.axhline(420.0, color=C_ORANGE, ls=":", lw=1.0, alpha=0.8, label="D1 Thresh1 (420 km)")

    ax_el.set_ylabel("Elev. servidora (°)")
    ax_el.set_title("(a) Elevação da célula servidora no disparo", fontsize=9.6, fontweight="bold")
    ax_el.legend(loc="upper right", ncol=3, fontsize=7.2, frameon=True, facecolor="white", framealpha=0.9)

    ax_snr.set_ylabel("SNR DL rural (dB)")
    ax_snr.set_title("(b) SNR DL estimado (3GPP TR 38.821/38.811 rural) no disparo", fontsize=9.6, fontweight="bold")

    ax_d.set_ylabel("dist_ref nadir (km)")
    ax_d.set_xlabel("Tempo relativo no controlador (s)")
    ax_d.set_title("(c) Distância 3D WGS-84 ao ponto nadir da servidora", fontsize=9.6, fontweight="bold")
    ax_d.legend(loc="upper left", ncol=3, fontsize=7.2, frameon=True, facecolor="white", framealpha=0.9)

    fig.tight_layout(rect=[0, 0, 1, 0.96])
    save_fig(fig, out_dir, "fig10_m9_ho_timeline_triggers")
    return True, "fig10_m9_ho_timeline_triggers.{png,pdf}"


# ---------------------------------------------------------------------------
# Figura 11 — Benchmark oficial galactus: EPYC 9354 vs. RTX PRO 6000 Blackwell
# ---------------------------------------------------------------------------
def plot_fig11_blackwell_bench(log_dir: Path, out_dir: Path, bench_csv: Path | None = None) -> tuple[bool, str]:
    target = bench_csv if bench_csv is not None else (log_dir / "bench_cpu_vs_opencl_docker.csv")
    if not target.exists():
        return False, f"Ausente: {target} (gerar no galactus via ./scripts/bench_channel_engine.sh --mode docker)"

    rows = read_csv_dicts(target)
    if not rows:
        return False, f"CSV vazio: {target}"

    modes = [("leo", "LEO 1-Sat"), ("multi-leo", "Multi-LEO (2-Sat)")]
    fig, axes = plt.subplots(2, 2, figsize=(9.6, 6.2), sharex="col")
    fig.suptitle(
        "Benchmark channel_engine_cpp (NTN-TDL-D) — 2× EPYC 9354 vs. RTX PRO 6000 Blackwell (OpenCL 3.0)",
        fontsize=10.8,
        fontweight="bold",
        y=0.99,
    )

    for col_idx, (m_key, m_lbl) in enumerate(modes):
        m_rows = [r for r in rows if r.get("mode", "").strip() == m_key]
        blocks = sorted({int(float(r["block_samples"])) for r in m_rows if r.get("block_samples")})
        if not blocks:
            continue
        x = np.arange(len(blocks))
        b_labels = [f"{b // 1024}k" if b >= 65536 else str(b) for b in blocks]

        cpu_msps, ocl_msps, speedups = [], [], []
        for b in blocks:
            rc = next((r for r in m_rows if int(float(r["block_samples"])) == b and r.get("backend") == "cpu"), None)
            ro = next((r for r in m_rows if int(float(r["block_samples"])) == b and r.get("backend") == "opencl"), None)
            cpu_msps.append(_safe_float(rc["throughput_msps"]) if rc else np.nan)
            ocl_msps.append(_safe_float(ro["throughput_msps"]) if ro else np.nan)
            speedups.append(_safe_float(ro["speedup_vs_cpu"]) if ro else np.nan)

        ax_tp = axes[0, col_idx]
        ax_sp = axes[1, col_idx]
        w = 0.36
        b_cpu = ax_tp.bar(x - w / 2, np.nan_to_num(cpu_msps, nan=0.0), width=w, color=C_GRAY, edgecolor=C_DARK, lw=0.65, label="CPU (EPYC 9354 AVX-512)", zorder=3)
        b_ocl = ax_tp.bar(x + w / 2, np.nan_to_num(ocl_msps, nan=0.0), width=w, color=C_BLUE, edgecolor=C_DARK, lw=0.65, label="OpenCL (RTX PRO 6000)", zorder=3)
        for bar, v in zip(b_ocl, ocl_msps):
            if np.isfinite(v):
                ax_tp.text(bar.get_x() + bar.get_width() / 2, v * 1.03, f"{v:.1f}", ha="center", va="bottom", fontsize=7.4, fontweight="bold", color=C_BLUE)
        for bar, v in zip(b_cpu, cpu_msps):
            if np.isfinite(v):
                ax_tp.text(bar.get_x() + bar.get_width() / 2, v * 1.03 + 2.0, f"{v:.1f}", ha="center", va="bottom", fontsize=7.0, color=C_DARK)

        # Linhas de referência real-time para 5, 10 e 20 MHz (justificativa Marco 10)
        for bw_lbl, rt_msps, ls, col in [
            ("5 MHz (7.68 Msps)", 7.68, ":", C_GREEN),
            ("10 MHz (15.36 Msps)", 15.36, "--", C_AMBER),
            ("20 MHz (30.72 Msps)", 30.72, "-.", C_ORANGE),
        ]:
            ax_tp.axhline(rt_msps, color=col, ls=ls, lw=1.05, alpha=0.9, label=bw_lbl, zorder=4)

        ax_tp.set_title(f"{m_lbl} — Throughput (Msps)", fontsize=9.8, fontweight="bold")
        ax_tp.set_ylabel("Throughput efetivo (Msps)")
        if col_idx == 0:
            ax_tp.legend(loc="upper left", fontsize=6.9, frameon=True, facecolor="white", framealpha=0.92)
        ymax = max(float(np.nanmax(ocl_msps)) if np.any(np.isfinite(ocl_msps)) else 40.0, 35.0)
        ax_tp.set_ylim(0.0, ymax * 1.22)

        sp_bars = ax_sp.bar(x, np.nan_to_num(speedups, nan=0.0), width=0.52, color=C_GREEN, alpha=0.85, edgecolor=C_DARK, lw=0.65, zorder=3)
        for bar, v in zip(sp_bars, speedups):
            if np.isfinite(v):
                ax_sp.text(bar.get_x() + bar.get_width() / 2, v + 0.35, f"{v:.2f}×", ha="center", va="bottom", fontsize=7.8, fontweight="bold", color=C_DARK)
        ax_sp.axhline(1.0, color=C_GRAY, ls="--", lw=0.9)
        ax_sp.set_title(f"{m_lbl} — Speedup OpenCL vs. CPU", fontsize=9.8, fontweight="bold")
        ax_sp.set_ylabel("Speedup (×)")
        ax_sp.set_xticks(x)
        ax_sp.set_xticklabels(b_labels)
        ax_sp.set_xlabel("Tamanho do bloco (amostras cf32)")
        smax = max(float(np.nanmax(speedups)) if np.any(np.isfinite(speedups)) else 2.0, 2.0)
        ax_sp.set_ylim(0.0, smax * 1.24)

    fig.tight_layout(rect=[0, 0, 1, 0.96])
    save_fig(fig, out_dir, "fig11_blackwell_opencl_scaling")
    return True, "fig11_blackwell_opencl_scaling.{png,pdf}"


def main() -> int:
    ap = argparse.ArgumentParser(description="Gera figuras IEEE/ACM fig7..fig11 (Marcos M7–M9).")
    ap.add_argument("--log-dir", type=Path, default=Path("logs"))
    ap.add_argument("--out-dir", type=Path, default=Path("docs/figures"))
    ap.add_argument("--bench-csv", type=Path, default=None, help="CSV opcional para fig11 (padrão: logs/bench_cpu_vs_opencl_docker.csv)")
    ap.add_argument("--only", choices=["fig7", "fig8", "fig9", "fig10", "fig11"], default=None)
    ap.add_argument("--strict", action="store_true", help="Retorna código 1 se algum log obrigatório faltar.")
    args = ap.parse_args()

    jobs = [
        ("fig7", lambda: plot_fig7_m7(args.log_dir, args.out_dir)),
        ("fig8", lambda: plot_fig8_m8(args.log_dir, args.out_dir)),
        ("fig9", lambda: plot_fig9_m9_comparison(args.log_dir, args.out_dir)),
        ("fig10", lambda: plot_fig10_m9_timeline(args.log_dir, args.out_dir)),
        ("fig11", lambda: plot_fig11_blackwell_bench(args.log_dir, args.out_dir, args.bench_csv)),
    ]

    missing = 0
    for name, fn in jobs:
        if args.only and args.only != name:
            continue
        ok, msg = fn()
        tag = "[OK]" if ok else "[SKIP]"
        print(f"  {tag} {name}: {msg}")
        if not ok:
            missing += 1

    if args.strict and missing > 0:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
