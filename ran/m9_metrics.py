#!/usr/bin/env python3
"""Extrator e agregador comparativo de métricas do Marco 9 (baseline | a3 | t1 | d1).

Lê logs reais de gNB OCUDU, OAI UE, `ping -D`, `channel_engine_m9.log` e
`ho_events_m9.json`, gerando:
  - Por modo: `logs/m9_<mode>_hops.csv` e `logs/m9_<mode>_summary.json`
  - Agregado (`--aggregate`): `logs/m9_summary.json`, `logs/m9_comparison.csv`
    e tabela comparativa no stdout.
"""

from __future__ import annotations

import argparse
import csv
import datetime as dt
import json
import re
import statistics
from pathlib import Path
from typing import Any

_RE_ISO_TS = re.compile(r"(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d+)?)")
_RE_PING_LINE = re.compile(r"\[([0-9.]+)\].*icmp_seq=([0-9]+).*(?:time|tempo)=([0-9.]+)\s*ms")
_RE_MEAS_REPORT = re.compile(r"DCCH UL measurementReport\b", re.IGNORECASE)
_RE_SLIP = re.compile(r"sample_slip=([0-9]+)")
_RE_MSPS = re.compile(r"eff_msps=([0-9.]+)")
_RE_REEST = re.compile(r"Initiating RRC re-establishment", re.IGNORECASE)


def parse_log_ts_s(line: str) -> float | None:
    """Extrai timestamp ISO UTC do log OCUDU em segundos epoch (UTC)."""
    m = _RE_ISO_TS.search(line)
    if not m:
        return None
    ts_str = m.group(1)
    try:
        parsed = dt.datetime.fromisoformat(ts_str)
        if parsed.tzinfo is None:
            parsed = parsed.replace(tzinfo=dt.timezone.utc)
        return parsed.timestamp()
    except ValueError:
        return None


def parse_gnb_ho_timestamps(gnb_log: Path) -> dict[str, list[float]]:
    """Extrai timestamps exatos dos PDUs XnAP/NGAP e `measurementReport` do log OCUDU."""
    out: dict[str, list[float]] = {
        "xnap_ho_req": [],
        "xnap_ho_ack": [],
        "xnap_ue_ctx_rel": [],
        "ngap_path_switch_req": [],
        "ngap_path_switch_ack": [],
        "meas_reports": [],
    }
    if not gnb_log.exists():
        return out
    for line in gnb_log.read_text(encoding="utf-8", errors="ignore").splitlines():
        ts = parse_log_ts_s(line)
        if _RE_MEAS_REPORT.search(line):
            out["meas_reports"].append(ts if ts is not None else 0.0)
            continue
        if ts is None:
            continue
        if "Tx PDU: HandoverRequest" in line and "Acknowledge" not in line:
            out["xnap_ho_req"].append(ts)
        elif "Rx PDU: HandoverRequestAcknowledge" in line:
            out["xnap_ho_ack"].append(ts)
        elif "Rx PDU: UEContextRelease" in line and "Request" not in line:
            out["xnap_ue_ctx_rel"].append(ts)
        elif "PathSwitchRequest" in line and "Acknowledge" not in line and "Failure" not in line and "Tx PDU" in line:
            out["ngap_path_switch_req"].append(ts)
        elif "PathSwitchRequestAcknowledge" in line and "Rx PDU" in line:
            out["ngap_path_switch_ack"].append(ts)
    return out


def _nearest_after(ts_list: list[float], t_ref: float, max_delta_s: float = 10.0) -> float | None:
    best: float | None = None
    for t in ts_list:
        if t_ref - 0.5 <= t <= t_ref + max_delta_s:
            if best is None or abs(t - t_ref) < abs(best - t_ref):
                best = t
    return best


def compute_hit_ms(
    pings: list[tuple[float, int, float]],
    t_trigger: float,
    t_ramp_start: float,
    ramp_s: float = 0.005,
    window_post_s: float = 5.0,
) -> float | None:
    """Calcula o maior gap inter-ping (HIT) em torno do handover."""
    if len(pings) < 2:
        return None
    t_lo = t_trigger - 0.5
    t_hi = max(t_ramp_start, t_trigger) + ramp_s + window_post_s
    best = 0.0
    found = False
    for i in range(1, len(pings)):
        t_prev = pings[i - 1][0]
        t_curr = pings[i][0]
        if t_curr >= t_lo and t_prev <= t_hi:
            gap_ms = (t_curr - t_prev) * 1000.0
            if gap_ms > best:
                best = gap_ms
                found = True
    return round(best, 2) if found else None


def parse_ping_log(ping_log: Path) -> list[tuple[float, int, float]]:
    if not ping_log.exists():
        return []
    pings: list[tuple[float, int, float]] = []
    for line in ping_log.read_text(encoding="utf-8", errors="ignore").splitlines():
        m = _RE_PING_LINE.search(line)
        if m:
            pings.append((float(m.group(1)), int(m.group(2)), float(m.group(3))))
    return pings


def parse_channel_stats(ch_log: Path) -> tuple[int, float]:
    if not ch_log.exists():
        return (0, 0.0)
    txt = ch_log.read_text(encoding="utf-8", errors="ignore")
    slips = [int(x) for x in _RE_SLIP.findall(txt)]
    msps = [float(x) for x in _RE_MSPS.findall(txt)]
    return (slips[-1] if slips else 0, round(msps[-1], 2) if msps else 0.0)


def extract_mode_metrics(
    ho_mode: str,
    ipc_dir: Path,
    log_dir: Path,
    events_json: Path,
    ping_count: int,
    ramp_s: float = 0.005,
    gnb_prefix: str = "gnb_m9_sat",
    expected_hops: int = 0,
) -> dict[str, Any]:
    events_doc = json.loads(events_json.read_text(encoding="utf-8")) if events_json.exists() else {}
    hops = events_doc.get("hops", [])

    if expected_hops <= 0:
        if int(events_doc.get("expected_hops", 0) or 0) > 0:
            expected_hops = int(events_doc["expected_hops"])
        elif int(events_doc.get("num_ues", 0) or 0) > 0 and int(events_doc.get("chain_len", 0) or 0) > 0:
            expected_hops = int(events_doc["num_ues"]) * int(events_doc["chain_len"])
        else:
            chain_len = len([x for x in str(events_doc.get("chain", "")).split(",") if x.strip()])
            ue_ids_ev = sorted({int(h.get("ue_idx", 1)) for h in hops}) or [1]
            expected_hops = (len(ue_ids_ev) * chain_len) if chain_len > 0 else len(hops)

    gnb_cache: dict[int, dict[str, list[float]]] = {}
    meas_reports_total = 0
    for gnb_log in sorted(ipc_dir.glob(f"{gnb_prefix}*.log")):
        m = re.search(r"(\d+)\.log$", gnb_log.name)
        if not m:
            continue
        pci = int(m.group(1))
        parsed = parse_gnb_ho_timestamps(gnb_log)
        gnb_cache[pci] = parsed
        meas_reports_total += len(parsed["meas_reports"])

    ping_cache: dict[int, list[tuple[float, int, float]]] = {}
    reest_total = 0
    pings_rx_total = 0
    num_ues_doc = int(events_doc.get("num_ues", 0) or 0)
    ue_ids = sorted({int(h.get("ue_idx", 1)) for h in hops}) or [1]
    if num_ues_doc > len(ue_ids):
        ue_ids = list(range(1, num_ues_doc + 1))
    for u in ue_ids:
        p_log = log_dir / f"m9_{ho_mode}_ue{u}_ping.log"
        pings = parse_ping_log(p_log)
        ping_cache[u] = pings
        pings_rx_total += len(pings)
        ue_log = ipc_dir / f"oaiue_ue{u}_stdout.log"
        if ue_log.exists():
            reest_total += len(_RE_REEST.findall(ue_log.read_text(encoding="utf-8", errors="ignore")))

    pings_tx_total = ping_count * len(ue_ids)
    sample_slip, eff_msps = parse_channel_stats(ipc_dir / "channel_engine_m9.log")

    hop_rows: list[dict[str, Any]] = []
    for h in hops:
        src_pci = int(h.get("serving_pci", 0))
        dst_pci = int(h.get("target_pci", 0))
        ue_idx = int(h.get("ue_idx", 1))
        t_tr = float(h.get("t_trigger", 0.0) or 0.0)
        t_rp = float(h.get("t_ramp_start", t_tr) or t_tr)

        src_ts = gnb_cache.get(src_pci, {})
        dst_ts = gnb_cache.get(dst_pci, {})

        t_ho_req = _nearest_after(src_ts.get("xnap_ho_req", []), t_tr)
        t_ho_ack = _nearest_after(src_ts.get("xnap_ho_ack", []), t_ho_req or t_tr)
        t_ps_req = _nearest_after(dst_ts.get("ngap_path_switch_req", []), t_ho_ack or t_tr)
        t_ps_ack = _nearest_after(dst_ts.get("ngap_path_switch_ack", []), t_ps_req or t_tr)
        t_ue_rel = _nearest_after(src_ts.get("xnap_ue_ctx_rel", []), t_ps_ack or t_tr)

        xnap_prep_ms = round((t_ho_ack - t_ho_req) * 1000.0, 2) if (t_ho_req and t_ho_ack and t_ho_ack >= t_ho_req) else None
        ngap_ps_ms = round((t_ps_ack - t_ps_req) * 1000.0, 2) if (t_ps_req and t_ps_ack and t_ps_ack >= t_ps_req) else None
        cp_end = t_ue_rel or t_ps_ack or t_ho_ack
        cp_ho_ms = round((cp_end - t_ho_req) * 1000.0, 2) if (t_ho_req and cp_end and cp_end >= t_ho_req) else None
        hit_ms = compute_hit_ms(ping_cache.get(ue_idx, []), t_tr, t_rp, ramp_s=ramp_s) if h.get("status", "") != "skipped_prev_hop_unconfirmed" else None

        hop_rows.append(
            {
                "ho_mode": ho_mode,
                "hop": h.get("hop", ""),
                "ue_idx": ue_idx,
                "serving_pci": src_pci,
                "target_pci": dst_pci,
                "trigger_time_s": h.get("trigger_time_s", ""),
                "trigger_condition_met": bool(h.get("trigger_condition_met", False)),
                "trigger_reason": h.get("trigger_condition_reason", h.get("trigger_reason", "")),
                "serving_elev_deg": h.get("serving_elev_deg", ""),
                "target_elev_deg": h.get("target_elev_deg", ""),
                "serving_dist_ref_km": h.get("serving_dist_ref_km", ""),
                "target_dist_ref_km": h.get("target_dist_ref_km", ""),
                "serving_snr_db": h.get("serving_snr_db", ""),
                "target_snr_db": h.get("target_snr_db", ""),
                "xnap_prep_ms": xnap_prep_ms if xnap_prep_ms is not None else "",
                "ngap_path_switch_ms": ngap_ps_ms if ngap_ps_ms is not None else "",
                "cp_ho_latency_ms": cp_ho_ms if cp_ho_ms is not None else "",
                "hit_ms": hit_ms if hit_ms is not None else "",
                "ho_confirmed": bool(h.get("ho_confirmed", False)),
            }
        )

    def _mean_col(col: str) -> float | None:
        vals = [float(r[col]) for r in hop_rows if r[col] != ""]
        return round(statistics.fmean(vals), 2) if vals else None

    met_count = sum(
        1
        for r in hop_rows
        if r["trigger_condition_met"] is True and "fallback" not in str(r["trigger_reason"]).lower()
    )
    trigger_met_pct = round((met_count / expected_hops) * 100.0, 2) if expected_hops > 0 else 0.0
    elev_vals = [float(r["serving_elev_deg"]) for r in hop_rows if r["serving_elev_deg"] != "" and float(r["serving_elev_deg"]) > 0.0]
    avg_trigger_elev_deg = round(statistics.fmean(elev_vals), 2) if elev_vals else None

    delivery_pct = round((pings_rx_total / pings_tx_total) * 100.0, 2) if pings_tx_total > 0 else 0.0
    summary = {
        "ho_mode": ho_mode,
        "hops_total": expected_hops,
        "hops_attempted": len(hop_rows),
        "hops_confirmed": sum(1 for r in hop_rows if r["ho_confirmed"]),
        "trigger_met_pct": trigger_met_pct,
        "avg_trigger_elev_deg": avg_trigger_elev_deg,
        "xnap_prep_ms": _mean_col("xnap_prep_ms"),
        "ngap_path_switch_ms": _mean_col("ngap_path_switch_ms"),
        "cp_ho_latency_ms": _mean_col("cp_ho_latency_ms"),
        "hit_ms": _mean_col("hit_ms"),
        "pings_rx": pings_rx_total,
        "pings_tx": pings_tx_total,
        "ping_delivery_pct": delivery_pct,
        "rlf_reestablishments": reest_total,
        "sample_slip": sample_slip,
        "eff_msps": eff_msps,
        "meas_reports_total": meas_reports_total,
        "hops": hop_rows,
    }

    log_dir.mkdir(parents=True, exist_ok=True)
    csv_path = log_dir / f"m9_{ho_mode}_hops.csv"
    fieldnames = [
        "ho_mode", "hop", "ue_idx", "serving_pci", "target_pci",
        "trigger_time_s", "trigger_condition_met", "trigger_reason",
        "serving_elev_deg", "target_elev_deg", "serving_dist_ref_km", "target_dist_ref_km",
        "serving_snr_db", "target_snr_db",
        "xnap_prep_ms", "ngap_path_switch_ms", "cp_ho_latency_ms", "hit_ms", "ho_confirmed",
    ]
    with csv_path.open("w", encoding="utf-8", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fieldnames)
        w.writeheader()
        w.writerows(hop_rows)

    json_path = log_dir / f"m9_{ho_mode}_summary.json"
    json_path.write_text(json.dumps(summary, indent=2), encoding="utf-8")
    return summary


def aggregate_summaries(log_dir: Path, modes: list[str]) -> dict[str, Any]:
    rows: list[dict[str, Any]] = []
    for mode in modes:
        p = log_dir / f"m9_{mode}_summary.json"
        if not p.exists():
            continue
        doc = json.loads(p.read_text(encoding="utf-8"))
        rows.append(
            {
                "ho_mode": doc.get("ho_mode", mode),
                "hops_confirmed": f"{doc.get('hops_confirmed', 0)}/{doc.get('hops_total', 0)}",
                "trigger_met_pct": doc.get("trigger_met_pct"),
                "avg_trigger_elev_deg": doc.get("avg_trigger_elev_deg"),
                "xnap_prep_ms": doc.get("xnap_prep_ms"),
                "ngap_path_switch_ms": doc.get("ngap_path_switch_ms"),
                "cp_ho_latency_ms": doc.get("cp_ho_latency_ms"),
                "hit_ms": doc.get("hit_ms"),
                "ping_delivery_pct": doc.get("ping_delivery_pct"),
                "pings_rx": doc.get("pings_rx"),
                "pings_tx": doc.get("pings_tx"),
                "rlf_reestablishments": doc.get("rlf_reestablishments"),
                "sample_slip": doc.get("sample_slip"),
                "eff_msps": doc.get("eff_msps"),
                "meas_reports_total": doc.get("meas_reports_total"),
            }
        )

    out = {"modes": rows}
    (log_dir / "m9_summary.json").write_text(json.dumps(out, indent=2), encoding="utf-8")
    csv_path = log_dir / "m9_comparison.csv"
    fieldnames = [
        "ho_mode", "hops_confirmed", "trigger_met_pct", "avg_trigger_elev_deg",
        "xnap_prep_ms", "ngap_path_switch_ms",
        "cp_ho_latency_ms", "hit_ms", "ping_delivery_pct", "pings_rx", "pings_tx",
        "rlf_reestablishments", "sample_slip", "eff_msps", "meas_reports_total",
    ]
    with csv_path.open("w", encoding="utf-8", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fieldnames)
        w.writeheader()
        for r in rows:
            w.writerow({k: "" if r.get(k) is None else r.get(k) for k in fieldnames})

    print(
        f"{'MODE':<10} {'HOPS':<7} {'MET%':<7} {'ELEV°':<7} {'XNAP(ms)':<9} {'NGAP(ms)':<9} {'CP(ms)':<9} "
        f"{'HIT(ms)':<9} {'DELIV%':<8} {'REEST':<6} {'SLIP':<5} {'MSPS':<6} {'MEAS':<5}"
    )
    print("-" * 108)
    for r in rows:
        def _fmt(v: Any) -> str:
            return "-" if v is None else f"{v:.1f}" if isinstance(v, (int, float)) else str(v)
        print(
            f"{str(r['ho_mode']):<10} {str(r['hops_confirmed']):<7} "
            f"{_fmt(r['trigger_met_pct']):<7} {_fmt(r['avg_trigger_elev_deg']):<7} "
            f"{_fmt(r['xnap_prep_ms']):<9} {_fmt(r['ngap_path_switch_ms']):<9} "
            f"{_fmt(r['cp_ho_latency_ms']):<9} {_fmt(r['hit_ms']):<9} "
            f"{_fmt(r['ping_delivery_pct']):<8} {str(r['rlf_reestablishments']):<6} "
            f"{str(r['sample_slip']):<5} {_fmt(r['eff_msps']):<6} {str(r['meas_reports_total']):<5}"
        )
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description="Extrator/agregador de métricas do Marco 9.")
    ap.add_argument("--ho-mode", default="baseline")
    ap.add_argument("--ipc-dir", type=Path, default=Path("/tmp/ntn5g"))
    ap.add_argument("--log-dir", type=Path, default=Path("logs"))
    ap.add_argument("--events-json", type=Path, default=Path("/tmp/ntn5g/ho_events_m9.json"))
    ap.add_argument("--ping-count", type=int, default=550)
    ap.add_argument("--ramp-s", type=float, default=0.005)
    ap.add_argument("--gnb-prefix", default="gnb_m9_sat")
    ap.add_argument("--expected-hops", type=int, default=0)
    ap.add_argument("--aggregate", action="store_true")
    ap.add_argument("--modes", default="baseline,a3,t1,d1")
    args = ap.parse_args()

    if args.aggregate:
        modes = [m.strip() for m in args.modes.split(",") if m.strip()]
        aggregate_summaries(args.log_dir, modes)
        return 0

    summary = extract_mode_metrics(
        ho_mode=args.ho_mode,
        ipc_dir=args.ipc_dir,
        log_dir=args.log_dir,
        events_json=args.events_json,
        ping_count=args.ping_count,
        ramp_s=args.ramp_s,
        gnb_prefix=args.gnb_prefix,
        expected_hops=args.expected_hops,
    )
    print(json.dumps({k: v for k, v in summary.items() if k != "hops"}, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
