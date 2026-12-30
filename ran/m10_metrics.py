#!/usr/bin/env python3
"""Extrator e agregador comparativo do Marco 10 (Perfis TR 38.811 + Wideband 5/10/20 MHz).

Lê logs reais de gNB OCUDU, OAI UE, `ping -D`, `iperf3` (opcional), `channel_engine_m10.log`,
`m10_<profile>_<bw>mhz_telemetry.csv` e `ho_events_m10.json`, gerando:
  - Por combinação: `logs/m10_<profile>_<bw>mhz_summary.json`
  - Agregado (`--aggregate`): `logs/m10_comparison.csv` e tabela no stdout.
"""

from __future__ import annotations

import argparse
import csv
import json
import math
import re
import statistics
from pathlib import Path
from typing import Any

_RE_PING_LINE = re.compile(r"\[([0-9.]+)\].*icmp_seq=([0-9]+).*(?:time|tempo)=([0-9.]+)\s*ms")
_RE_SLIP = re.compile(r"sample_slip=([0-9]+)")
_RE_MSPS = re.compile(r"eff_msps=([0-9.]+)")
_RE_REEST = re.compile(r"Initiating RRC re-establishment", re.IGNORECASE)
_RE_OAI_DL_CHAN = re.compile(
    r"DL Chan:\s*SSB\s+\d+\s+SINR\s+([+-]?[0-9]+(?:\.[0-9]+)?)\s*dB\s+RSRP\s+([+-]?[0-9]+(?:\.[0-9]+)?)\s*dBm,\s*RI\s+\d+\s+(?:CQI\s+([0-9]+)|CQI:\s*N/A)",
    re.IGNORECASE,
)
_RE_SINR = re.compile(r"(?:PUSCH.*?sinr|sinr)=\s*([+-]?[0-9]+(?:\.[0-9]+)?)\s*(?:dB)?", re.IGNORECASE)
_RE_NONFINITE_SINR = re.compile(r"\bsinr=\s*[+-]?(?:inf|nan)(?:dB|\b)", re.IGNORECASE)
_RE_RSRP = re.compile(r"rsrp[=:\s]+([+-]?[0-9]+(?:\.[0-9]+)?)\s*(?:dBm)?", re.IGNORECASE)
_RE_MCS = re.compile(r"(?:PDSCH|PUSCH|dci):.*?\bmcs=\s*([0-9]+)|\bmcs=\s*([0-9]+)", re.IGNORECASE)
_RE_CRC = re.compile(r"\bcrc=(OK|KO)\b", re.IGNORECASE)
_RE_IPERF_MBPS = re.compile(r"([0-9]+(?:\.[0-9]+)?)\s*(Mbits/sec|Gbits/sec|Kbits/sec)")


def _mean_or_none(vals: list[float]) -> float | None:
    return round(statistics.fmean(vals), 2) if vals else None


def parse_oai_ue_phy_stats(ue_log: Path) -> dict[str, Any]:
    if not ue_log.exists():
        return {
            "avg_dl_sinr_db": None,
            "avg_rsrp_dbm": None,
            "avg_cqi": None,
            "connected_samples": 0,
            "rlf_reestablishments": 0,
        }
    text = ue_log.read_text(encoding="utf-8", errors="ignore")
    reest_count = len(_RE_REEST.findall(text))
    cqi_sinrs: list[float] = []
    cqi_rsrps: list[float] = []
    cqi_vals: list[float] = []
    pre_rlf_sinrs: list[float] = []
    pre_rlf_rsrps: list[float] = []
    saw_rlf = False

    for line in text.splitlines():
        if _RE_REEST.search(line):
            saw_rlf = True
        m = _RE_OAI_DL_CHAN.search(line)
        if not m:
            continue
        sinr = float(m.group(1))
        rsrp = float(m.group(2))
        cqi_s = m.group(3)
        if cqi_s is not None:
            if -40.0 <= sinr <= 60.0:
                cqi_sinrs.append(sinr)
            if -156.0 <= rsrp <= -30.0:
                cqi_rsrps.append(rsrp)
            cqi_vals.append(float(int(cqi_s)))
        elif not saw_rlf and rsrp > -156.0 and sinr > -10.0:
            pre_rlf_sinrs.append(sinr)
            pre_rlf_rsrps.append(rsrp)

    use_sinrs = cqi_sinrs if cqi_sinrs else pre_rlf_sinrs
    use_rsrps = cqi_rsrps if cqi_rsrps else pre_rlf_rsrps
    return {
        "avg_dl_sinr_db": _mean_or_none(use_sinrs),
        "avg_rsrp_dbm": _mean_or_none(use_rsrps),
        "avg_cqi": _mean_or_none(cqi_vals),
        "connected_samples": len(use_sinrs),
        "rlf_reestablishments": reest_count,
    }


def parse_gnb_phy_stats(ipc_dir: Path, gnb_prefix: str = "gnb_m10_sat") -> dict[str, Any]:
    sinrs: list[float] = []
    rsrps: list[float] = []
    mcss: list[float] = []
    crc_ok = 0
    crc_ko = 0
    for log_p in sorted(ipc_dir.glob(f"{gnb_prefix}*.log")):
        for line in log_p.read_text(encoding="utf-8", errors="ignore").splitlines():
            # Ignora slots PUSCH vazios/pós-HO com sinr=infdB, -infdB ou nan (não infla BLER nem distorce SINR).
            if _RE_NONFINITE_SINR.search(line):
                continue
            for m in _RE_SINR.findall(line):
                v = float(m)
                if math.isfinite(v) and -40.0 <= v <= 60.0:
                    sinrs.append(v)
            for m in _RE_RSRP.findall(line):
                v = float(m)
                if -156.0 <= v <= -30.0:
                    rsrps.append(v)
            for g1, g2 in _RE_MCS.findall(line):
                m_str = g1 or g2
                if m_str:
                    v = int(m_str)
                    if 0 <= v <= 31:
                        mcss.append(float(v))
            for c in _RE_CRC.findall(line):
                if c.upper() == "OK":
                    crc_ok += 1
                else:
                    crc_ko += 1
    tot_crc = crc_ok + crc_ko
    bler_pct = round((crc_ko / tot_crc) * 100.0, 2) if tot_crc > 0 else None
    return {
        "avg_sinr_db": _mean_or_none(sinrs),
        "avg_rsrp_dbm": _mean_or_none(rsrps),
        "avg_mcs": _mean_or_none(mcss),
        "bler_pct": bler_pct,
        "crc_samples": tot_crc,
    }


def _row_serving_elev_deg(row: dict[str, str]) -> float | None:
    if "serving_elev_deg" in row and row["serving_elev_deg"] not in (None, ""):
        try:
            return float(row["serving_elev_deg"])
        except ValueError:
            return None
    # Apenas satélites servindo/visíveis (SAT1..SAT3), nunca relays negativos SAT4/SAT5.
    elevs: list[float] = []
    for k in ("sat1_elev_deg", "sat2_elev_deg", "sat3_elev_deg"):
        if k in row and row[k] not in (None, ""):
            try:
                elevs.append(float(row[k]))
            except ValueError:
                pass
    if elevs:
        return max(elevs)
    if "elevation_deg" in row and row["elevation_deg"] not in (None, ""):
        try:
            return float(row["elevation_deg"])
        except ValueError:
            return None
    return None


def parse_telemetry_tr38811(tel_csv: Path) -> dict[str, Any]:
    if not tel_csv.exists():
        return {
            "los_pct": None,
            "los_pct_all_visible": None,
            "avg_clutter_loss_db": None,
            "avg_shadow_fading_db": None,
            "tdl_modes": [],
        }
    vis_rows: list[dict[str, str]] = []
    post_warmup_rows: list[dict[str, str]] = []
    has_elev_col = False
    has_warmup_col = False

    with tel_csv.open("r", encoding="utf-8", newline="") as f:
        reader = csv.DictReader(f)
        fields = set(reader.fieldnames or [])
        has_elev_col = bool(fields & {"serving_elev_deg", "sat1_elev_deg", "sat2_elev_deg", "sat3_elev_deg", "elevation_deg"})
        has_warmup_col = "in_warmup" in fields
        for row in reader:
            if has_elev_col:
                ev = _row_serving_elev_deg(row)
                if ev is None or ev < 10.0:
                    continue
            vis_rows.append(row)
            if has_warmup_col and str(row.get("in_warmup", "0")).strip() in ("0", "false", "False"):
                post_warmup_rows.append(row)

    target_rows = post_warmup_rows if (has_warmup_col and post_warmup_rows) else vis_rows
    los_cnt_vis = sum(1 for r in vis_rows if str(r.get("los_state", "LOS")).upper() == "LOS")
    los_cnt = 0
    cl_vals: list[float] = []
    sf_vals: list[float] = []
    tdls: set[str] = set()
    for row in target_rows:
        if str(row.get("los_state", "LOS")).upper() == "LOS":
            los_cnt += 1
        try:
            cl_vals.append(float(row.get("clutter_loss_db", 0.0)))
        except (TypeError, ValueError):
            pass
        try:
            sf_vals.append(float(row.get("shadow_fading_db", 0.0)))
        except (TypeError, ValueError):
            pass
        tdl = str(row.get("tdl_active", "")).strip()
        if tdl:
            tdls.add(tdl)
    return {
        "los_pct": round((los_cnt / len(target_rows)) * 100.0, 2) if target_rows else None,
        "los_pct_all_visible": round((los_cnt_vis / len(vis_rows)) * 100.0, 2) if vis_rows else None,
        "avg_clutter_loss_db": _mean_or_none(cl_vals),
        "avg_shadow_fading_db": _mean_or_none(sf_vals),
        "tdl_modes": sorted(tdls),
    }


def parse_iperf_mbps(path: Path) -> float | None:
    if not path.exists():
        return None
    txt = path.read_text(encoding="utf-8", errors="ignore").strip()
    if not txt:
        return None
    if txt.startswith("{"):
        try:
            doc = json.loads(txt)
            bps = doc.get("end", {}).get("sum_received", {}).get("bits_per_second")
            if bps is None:
                bps = doc.get("end", {}).get("sum_sent", {}).get("bits_per_second")
            if bps is None:
                b = doc.get("bytes")
                dur = doc.get("duration_s")
                if b is not None and dur is not None and float(dur) > 0.0:
                    bps = (float(b) * 8.0) / float(dur)
            if bps is None or float(bps) <= 0.0:
                return None
            mbps = float(bps) / 1.0e6
            return round(mbps, 2) if mbps >= 0.01 else round(mbps, 4)
        except (json.JSONDecodeError, TypeError, ValueError):
            pass
    matches = _RE_IPERF_MBPS.findall(txt)
    if not matches:
        return None
    val_s, unit = matches[-1]
    val = float(val_s)
    if unit == "Gbits/sec":
        val *= 1000.0
    elif unit == "Kbits/sec":
        val /= 1000.0
    return round(val, 2)


def extract_m10_summary(
    profile: str,
    bandwidth_mhz: int,
    ipc_dir: Path,
    log_dir: Path,
    ping_count: int,
    gnb_prefix: str = "gnb_m10_sat",
) -> dict[str, Any]:
    tag = f"{profile}_{bandwidth_mhz}mhz"
    ping_log = log_dir / f"m10_{tag}_ping.log"
    tel_csv = log_dir / f"m10_{tag}_telemetry.csv"
    ev_json = log_dir / f"m10_{tag}_ho_events.json"
    ch_log = log_dir / f"m10_{tag}_channel.log"
    if not ch_log.exists():
        ch_log = ipc_dir / "channel_engine_m10.log"
    ue_log = ipc_dir / "oaiue_ue1_stdout.log"

    pings: list[tuple[float, int, float]] = []
    if ping_log.exists():
        for line in ping_log.read_text(encoding="utf-8", errors="ignore").splitlines():
            m = _RE_PING_LINE.search(line)
            if m:
                pings.append((float(m.group(1)), int(m.group(2)), float(m.group(3))))
    deliv_pct = round((len(pings) / max(ping_count, 1)) * 100.0, 2) if ping_count > 0 else 0.0

    hit_vals: list[float] = []
    hops_conf = 0
    hops_exp = 2
    if ev_json.exists():
        doc = json.loads(ev_json.read_text(encoding="utf-8"))
        hops = doc.get("hops", [])
        hops_exp = int(doc.get("expected_hops", 2) or 2)
        hops_conf = sum(1 for h in hops if h.get("ho_confirmed"))
        for h in hops:
            t_tr = float(h.get("t_trigger", 0.0) or 0.0)
            t_rp = float(h.get("t_ramp_start", t_tr) or t_tr)
            best = 0.0
            for i in range(1, len(pings)):
                if pings[i][0] >= t_tr - 0.5 and pings[i - 1][0] <= max(t_rp, t_tr) + 5.0:
                    best = max(best, (pings[i][0] - pings[i - 1][0]) * 1000.0)
            if best > 0.0:
                hit_vals.append(best)

    ch_txt = ch_log.read_text(encoding="utf-8", errors="ignore") if ch_log.exists() else ""
    slips = [int(x) for x in _RE_SLIP.findall(ch_txt)]
    msps = [float(x) for x in _RE_MSPS.findall(ch_txt)]

    ue_phy = parse_oai_ue_phy_stats(ue_log)
    reest = int(ue_phy["rlf_reestablishments"])
    phy = parse_gnb_phy_stats(ipc_dir, gnb_prefix=gnb_prefix)
    tr = parse_telemetry_tr38811(tel_csv)
    dl_mbps = parse_iperf_mbps(log_dir / f"m10_{tag}_iperf_dl.json")
    ul_mbps = parse_iperf_mbps(log_dir / f"m10_{tag}_iperf_ul.json")

    avg_rsrp = ue_phy["avg_rsrp_dbm"] if ue_phy["avg_rsrp_dbm"] is not None else phy["avg_rsrp_dbm"]
    avg_sinr = ue_phy["avg_dl_sinr_db"] if ue_phy["avg_dl_sinr_db"] is not None else phy["avg_sinr_db"]
    if phy["avg_mcs"] is not None:
        avg_mcs = phy["avg_mcs"]
        mcs_source: str | None = "ocudu_mcs"
    elif ue_phy["avg_cqi"] is not None:
        avg_mcs = ue_phy["avg_cqi"]
        mcs_source = "oai_cqi_fallback"
    else:
        avg_mcs = None
        mcs_source = None

    summary: dict[str, Any] = {
        "channel_profile": profile,
        "bandwidth_mhz": bandwidth_mhz,
        "hops_confirmed": f"{hops_conf}/{hops_exp}",
        "avg_rsrp_dbm": avg_rsrp,
        "avg_sinr_db": avg_sinr,
        "avg_ul_sinr_db": phy["avg_sinr_db"],
        "avg_cqi": ue_phy["avg_cqi"],
        "avg_mcs": avg_mcs,
        "mcs_source": mcs_source,
        "bler_pct": phy["bler_pct"],
        "los_pct": tr["los_pct"],
        "los_pct_all_visible": tr["los_pct_all_visible"],
        "avg_clutter_loss_db": tr["avg_clutter_loss_db"],
        "avg_shadow_fading_db": tr["avg_shadow_fading_db"],
        "tdl_modes": tr["tdl_modes"],
        "hit_ms": _mean_or_none(hit_vals),
        "ping_delivery_pct": deliv_pct,
        "pings_rx": len(pings),
        "pings_tx": ping_count,
        "rlf_reestablishments": reest,
        "sample_slip": slips[-1] if slips else 0,
        "eff_msps": round(msps[-1], 2) if msps else 0.0,
        "iperf_dl_mbps": dl_mbps,
        "iperf_ul_mbps": ul_mbps,
    }
    log_dir.mkdir(parents=True, exist_ok=True)
    (log_dir / f"m10_{tag}_summary.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
    return summary


def aggregate_m10(log_dir: Path) -> list[dict[str, Any]]:
    files = sorted(log_dir.glob("m10_*mhz_summary.json"))
    rows = [json.loads(p.read_text(encoding="utf-8")) for p in files]
    csv_path = log_dir / "m10_comparison.csv"
    fields = [
        "channel_profile", "bandwidth_mhz", "hops_confirmed", "avg_rsrp_dbm", "avg_sinr_db",
        "avg_cqi", "avg_mcs", "mcs_source", "bler_pct", "los_pct", "avg_clutter_loss_db",
        "hit_ms", "ping_delivery_pct", "rlf_reestablishments", "sample_slip", "eff_msps",
        "iperf_dl_mbps", "iperf_ul_mbps",
    ]
    with csv_path.open("w", encoding="utf-8", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields)
        w.writeheader()
        for r in rows:
            w.writerow({k: "" if r.get(k) is None else r.get(k) for k in fields})

    print(
        f"{'PROFILE':<12} {'BW':<5} {'HOPS':<5} {'RSRP':<6} {'SINR':<6} {'MCS':<6} {'BLER%':<6} "
        f"{'LOS%':<6} {'CL(dB)':<7} {'HIT':<7} {'DELIV%':<7} {'RLF':<4} {'SLIP':<5} {'MSPS':<6} {'DL/UL Mbps':<12}"
    )
    print("-" * 124)
    for r in rows:
        def _f(v: Any) -> str:
            return "-" if v is None else (f"{v:.1f}" if isinstance(v, (int, float)) else str(v))
        mcs_s = _f(r.get("avg_mcs"))
        if r.get("mcs_source") == "oai_cqi_fallback" and mcs_s != "-":
            mcs_s = f"{mcs_s}*"
        tp = f"{_f(r['iperf_dl_mbps'])}/{_f(r['iperf_ul_mbps'])}"
        print(
            f"{r['channel_profile']:<12} {str(r['bandwidth_mhz'])+'M':<5} {r['hops_confirmed']:<5} "
            f"{_f(r['avg_rsrp_dbm']):<6} {_f(r['avg_sinr_db']):<6} {mcs_s:<6} {_f(r['bler_pct']):<6} "
            f"{_f(r['los_pct']):<6} {_f(r['avg_clutter_loss_db']):<7} {_f(r['hit_ms']):<7} "
            f"{_f(r['ping_delivery_pct']):<7} {str(r['rlf_reestablishments']):<4} "
            f"{str(r['sample_slip']):<5} {_f(r['eff_msps']):<6} {tp:<12}"
        )
    return rows


def main() -> int:
    ap = argparse.ArgumentParser(description="Extrator/agregador de métricas do Marco 10.")
    ap.add_argument("--channel-profile", default="rural")
    ap.add_argument("--bandwidth-mhz", type=int, default=5)
    ap.add_argument("--ipc-dir", type=Path, default=Path("/tmp/ntn5g"))
    ap.add_argument("--log-dir", type=Path, default=Path("logs"))
    ap.add_argument("--ping-count", type=int, default=450)
    ap.add_argument("--gnb-prefix", default="gnb_m10_sat")
    ap.add_argument("--aggregate", action="store_true")
    args = ap.parse_args()

    if args.aggregate:
        aggregate_m10(args.log_dir)
        return 0

    summary = extract_m10_summary(
        profile=args.channel_profile,
        bandwidth_mhz=args.bandwidth_mhz,
        ipc_dir=args.ipc_dir,
        log_dir=args.log_dir,
        ping_count=args.ping_count,
        gnb_prefix=args.gnb_prefix,
    )
    print(json.dumps(summary, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
