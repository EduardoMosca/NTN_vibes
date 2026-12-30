#!/usr/bin/env python3
"""Extrator e alinhador temporal do experimento de varredura de elevação (10°–90°).

Alinha por timestamp exato (`elevation_schedule.json`):
  - Métricas MAC/Scheduler reais do OCUDU gNB (`dl_mcs`, `ul_mcs`, `cqi`,
    `dl_bler`, `ul_bler`, `ul_sinr`, `dl_brate`, `ul_brate`) via log estruturado
    (`Scheduler UE ... metrics:`) ou JSONL.
  - Logs do OAI UE (`DL Chan: SSB 0 SINR ... dB RSRP ... dBm, RI ... CQI ...`),
    convertendo timestamps monotônicos para epoch UTC via `mono_to_epoch_offset_s`.
  - Logs do `channel_engine` (`snr_dl_db`, `sample_slip`).

Gera:
  - `logs/elev_sweep_<profile>_5mhz.csv` (ordenado crescente 10° -> 90°)
  - `logs/elev_sweep_<profile>_5mhz.json` (resumo completo com média e ±1σ)
"""

from __future__ import annotations

import argparse
import csv
import datetime as dt
import json
import math
import re
import statistics
from pathlib import Path
from typing import Any

# Formato oficial OCUDU (scheduler_metrics_consumers.cpp:295-365)
_RE_OCUDU_TS = re.compile(r"^(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d+)?)")
_RE_OCUDU_SCHED_UE = re.compile(r"Scheduler UE\s+ue=\d+\s+pci=\d+\s+rnti=\S+\s+metrics:(.*)$")
_RE_KV = re.compile(r"([a-z0-9_]+)=([^\s]+)")

# Formato oficial OAI UE (NR_IF_Module.c:57-64)
_RE_OAI_MONO_TS = re.compile(r"^\s*([0-9]+\.[0-9]+)\s+")
_RE_OAI_EPOCH_PREFIX = re.compile(r"^\[([0-9]+(?:\.[0-9]+)?)\]\s*")
_RE_OAI_DL_CHAN = re.compile(
    r"DL Chan:\s*SSB\s+\d+\s+SINR\s+([+-]?[0-9]+(?:\.[0-9]+)?)\s*dB\s+"
    r"RSRP\s+([+-]?[0-9]+(?:\.[0-9]+)?)\s*dBm,\s*RI\s+\d+\s+"
    r"(?:CQI\s+([0-9]+)|CQI:\s*N/A)",
    re.IGNORECASE,
)

# Formato channel_engine_cpp [STATS]
_RE_CH_STATS = re.compile(r"\[STATS\].*")
_RE_CH_ELEV = re.compile(r"\belev=([+-]?[0-9]+(?:\.[0-9]+)?)")
_RE_CH_SNR = re.compile(r"\bsnr_dl_db=([+-]?[0-9]+(?:\.[0-9]+)?)")
_RE_CH_SLIP = re.compile(r"\bsample_slip=([0-9]+)")


def _parse_iso_utc(ts_str: str) -> float | None:
    try:
        s = ts_str.strip()
        if s.endswith("Z"):
            s = s[:-1] + "+00:00"
        d = dt.datetime.fromisoformat(s)
        if d.tzinfo is None:
            d = d.replace(tzinfo=dt.timezone.utc)
        return d.timestamp()
    except ValueError:
        return None


def parse_eng_bps_to_mbps(val_str: str) -> float | None:
    """Converte notação de engenharia do OCUDU (ex.: '1.85Mbps', '950.0kbps', '0bps') para Mbps."""
    s = val_str.strip()
    if not s or s.lower() == "n/a":
        return None
    m = re.match(r"^([+-]?[0-9]+(?:\.[0-9]+)?)\s*([kKmMgG]?)(?:bps)?$", s)
    if not m:
        return None
    num = float(m.group(1))
    unit = m.group(2)
    if unit in ("G", "g"):
        return num * 1000.0
    if unit == "M":
        return num
    if unit in ("k", "K"):
        return num / 1000.0
    if unit == "m":
        return num * 1e-9
    return num / 1.0e6


def _safe_float(s: str | None) -> float | None:
    if s is None:
        return None
    t = s.strip().rstrip("%")
    if not t or t.lower() in ("n/a", "ovl", "nan", "inf", "-inf", "+inf"):
        return None
    try:
        v = float(t)
        return v if math.isfinite(v) else None
    except ValueError:
        return None


def parse_ocudu_mac_log(log_path: Path) -> list[dict[str, Any]]:
    """Extrai registros periódicos `Scheduler UE ... metrics:` do log do OCUDU gNB."""
    records: list[dict[str, Any]] = []
    if not log_path.exists():
        return records

    for line in log_path.read_text(encoding="utf-8", errors="ignore").splitlines():
        m_ue = _RE_OCUDU_SCHED_UE.search(line)
        if not m_ue:
            continue
        m_ts = _RE_OCUDU_TS.match(line.strip())
        ts = _parse_iso_utc(m_ts.group(1)) if m_ts else None
        if ts is None:
            continue
        kv = dict(_RE_KV.findall(m_ue.group(1)))

        dl_ok = int(kv["dl_nof_ok"]) if "dl_nof_ok" in kv and kv["dl_nof_ok"].isdigit() else 0
        dl_nok = int(kv["dl_nof_nok"]) if "dl_nof_nok" in kv and kv["dl_nof_nok"].isdigit() else 0
        ul_ok = int(kv["ul_nof_ok"]) if "ul_nof_ok" in kv and kv["ul_nof_ok"].isdigit() else 0
        ul_nok = int(kv["ul_nof_nok"]) if "ul_nof_nok" in kv and kv["ul_nof_nok"].isdigit() else 0

        dl_tot = dl_ok + dl_nok
        ul_tot = ul_ok + ul_nok
        dl_bler = (100.0 * dl_nok / dl_tot) if dl_tot > 0 else _safe_float(kv.get("dl_error_rate"))
        ul_bler = (100.0 * ul_nok / ul_tot) if ul_tot > 0 else _safe_float(kv.get("ul_error_rate"))

        rec = {
            "ts": ts,
            "cqi": _safe_float(kv.get("cqi")),
            "dl_mcs": _safe_float(kv.get("dl_mcs")),
            "ul_mcs": _safe_float(kv.get("ul_mcs")),
            "dl_brate_mbps": parse_eng_bps_to_mbps(kv.get("dl_brate", "")),
            "ul_brate_mbps": parse_eng_bps_to_mbps(kv.get("ul_brate", "")),
            "dl_bler_pct": dl_bler,
            "ul_bler_pct": ul_bler,
            "ul_sinr_db": _safe_float(kv.get("pusch_snr_db")),
            "dl_nof_ok": dl_ok,
            "dl_nof_nok": dl_nok,
            "ul_nof_ok": ul_ok,
            "ul_nof_nok": ul_nok,
        }
        records.append(rec)
    return records


def parse_ocudu_mac_jsonl(jsonl_path: Path) -> list[dict[str, Any]]:
    """Extrai registros de métricas MAC de um arquivo JSONL do OCUDU (quando habilitado)."""
    records: list[dict[str, Any]] = []
    if not jsonl_path.exists():
        return records

    for line in jsonl_path.read_text(encoding="utf-8", errors="ignore").splitlines():
        line = line.strip()
        if not line.startswith("{"):
            continue
        try:
            doc = json.loads(line)
        except json.JSONDecodeError:
            continue
        ts_raw = doc.get("timestamp")
        ts = float(ts_raw) if isinstance(ts_raw, (int, float)) else (
            _parse_iso_utc(str(ts_raw)) if ts_raw is not None else None
        )
        if ts is None:
            continue
        cells = doc.get("cells") or []
        ue_entries: list[dict[str, Any]] = []
        if isinstance(cells, list):
            for cell in cells:
                if isinstance(cell, dict):
                    ue_entries.extend(cell.get("ue_list") or [])
        if not ue_entries and isinstance(doc.get("ue_list"), list):
            ue_entries.extend(doc["ue_list"])
        for ue in ue_entries:
            if not isinstance(ue, dict):
                continue
            dl_ok = int(ue.get("dl_nof_ok", 0) or 0)
            dl_nok = int(ue.get("dl_nof_nok", 0) or 0)
            ul_ok = int(ue.get("ul_nof_ok", 0) or 0)
            ul_nok = int(ue.get("ul_nof_nok", 0) or 0)
            dl_tot = dl_ok + dl_nok
            ul_tot = ul_ok + ul_nok
            cqi_raw = ue.get("cqi")
            cqi = float(cqi_raw) if isinstance(cqi_raw, (int, float)) and cqi_raw >= 0 else None
            dl_br = ue.get("dl_brate")
            ul_br = ue.get("ul_brate")
            records.append(
                {
                    "ts": ts,
                    "cqi": cqi,
                    "dl_mcs": _safe_float(str(ue.get("dl_mcs"))) if ue.get("dl_mcs") is not None else None,
                    "ul_mcs": _safe_float(str(ue.get("ul_mcs"))) if ue.get("ul_mcs") is not None else None,
                    "dl_brate_mbps": (float(dl_br) / 1.0e6) if isinstance(dl_br, (int, float)) else None,
                    "ul_brate_mbps": (float(ul_br) / 1.0e6) if isinstance(ul_br, (int, float)) else None,
                    "dl_bler_pct": (100.0 * dl_nok / dl_tot) if dl_tot > 0 else None,
                    "ul_bler_pct": (100.0 * ul_nok / ul_tot) if ul_tot > 0 else None,
                    "ul_sinr_db": _safe_float(str(ue.get("pusch_snr_db"))) if ue.get("pusch_snr_db") is not None else None,
                    "dl_nof_ok": dl_ok,
                    "dl_nof_nok": dl_nok,
                    "ul_nof_ok": ul_ok,
                    "ul_nof_nok": ul_nok,
                }
            )
    return records


def parse_oai_ue_log(ue_log: Path, mono_to_epoch_offset_s: float = 0.0) -> list[dict[str, Any]]:
    """Extrai `DL Chan: SSB 0 SINR ... RSRP ... CQI ...` com timestamp Unix epoch."""
    records: list[dict[str, Any]] = []
    if not ue_log.exists():
        return records

    last_ts: float | None = None
    for line in ue_log.read_text(encoding="utf-8", errors="ignore").splitlines():
        m_ep = _RE_OAI_EPOCH_PREFIX.match(line)
        if m_ep:
            last_ts = float(m_ep.group(1))
        else:
            m_mono = _RE_OAI_MONO_TS.match(line)
            if m_mono:
                raw_t = float(m_mono.group(1))
                last_ts = raw_t if raw_t > 1.0e9 else (raw_t + mono_to_epoch_offset_s)

        m_ch = _RE_OAI_DL_CHAN.search(line)
        if not m_ch or last_ts is None:
            continue
        sinr = float(m_ch.group(1))
        rsrp = float(m_ch.group(2))
        cqi_s = m_ch.group(3)
        cqi = float(int(cqi_s)) if cqi_s is not None else None
        records.append(
            {
                "ts": last_ts,
                "dl_sinr_db": sinr if -40.0 <= sinr <= 60.0 else None,
                "rsrp_dbm": rsrp if -156.0 <= rsrp <= -20.0 else None,
                "cqi": cqi,
            }
        )
    return records


def parse_channel_engine_log(ch_log: Path) -> tuple[list[dict[str, Any]], int]:
    """Extrai amostras `[STATS]` de `channel_engine` (elev, snr_dl_db, sample_slip)."""
    samples: list[dict[str, Any]] = []
    max_slip = 0
    if not ch_log.exists():
        return samples, max_slip

    for line in ch_log.read_text(encoding="utf-8", errors="ignore").splitlines():
        if not _RE_CH_STATS.search(line):
            continue
        m_ep = _RE_OAI_EPOCH_PREFIX.match(line)
        ts = float(m_ep.group(1)) if m_ep else None
        m_el = _RE_CH_ELEV.search(line)
        m_sn = _RE_CH_SNR.search(line)
        m_sl = _RE_CH_SLIP.search(line)
        if m_sl:
            max_slip = max(max_slip, int(m_sl.group(1)))
        if m_el and m_sn:
            samples.append(
                {
                    "ts": ts,
                    "elevation_deg": float(m_el.group(1)),
                    "snr_dl_db": float(m_sn.group(1)),
                }
            )
    return samples, max_slip


def _mean_std(vals: list[float]) -> tuple[float | None, float | None]:
    if not vals:
        return None, None
    mean_v = round(statistics.fmean(vals), 3)
    std_v = round(statistics.pstdev(vals), 3) if len(vals) > 1 else 0.0
    return mean_v, std_v


def align_and_aggregate(
    schedule_path: Path,
    gnb_log: Path,
    ue_log: Path,
    ch_log: Path,
    profile: str,
    gnb_jsonl: Path | None = None,
    settle_s: float = 1.5,
) -> dict[str, Any]:
    sched = json.loads(schedule_path.read_text(encoding="utf-8"))
    mono_offset = float(sched.get("mono_to_epoch_offset_s", 0.0) or 0.0)

    mac_recs = parse_ocudu_mac_log(gnb_log)
    if not mac_recs and gnb_jsonl is not None:
        mac_recs = parse_ocudu_mac_jsonl(gnb_jsonl)
    ue_recs = parse_oai_ue_log(ue_log, mono_to_epoch_offset_s=mono_offset)
    ch_recs, max_slip = parse_channel_engine_log(ch_log)

    steps = sorted(sched.get("steps", []), key=lambda s: float(s["elevation_deg"]))
    rows: list[dict[str, Any]] = []

    for st in steps:
        elev = float(st["elevation_deg"])
        t0 = float(st["t_start"])
        t1 = float(st["t_end"])
        win_start = min(t0 + max(settle_s, 0.0), t1) if (t1 - t0) > settle_s else t0

        w_mac = [r for r in mac_recs if win_start <= r["ts"] <= t1]
        if not w_mac:
            w_mac = [r for r in mac_recs if t0 <= r["ts"] <= t1]

        w_ue = [r for r in ue_recs if win_start <= r["ts"] <= t1]
        if not w_ue:
            w_ue = [r for r in ue_recs if t0 <= r["ts"] <= t1]

        w_ch_ts = [r for r in ch_recs if r["ts"] is not None and win_start <= r["ts"] <= t1]
        if w_ch_ts:
            ch_snrs = [r["snr_dl_db"] for r in w_ch_ts]
        else:
            ch_snrs = [r["snr_dl_db"] for r in ch_recs if abs(r["elevation_deg"] - elev) <= 0.5]

        dl_sinr_m, dl_sinr_s = _mean_std([r["dl_sinr_db"] for r in w_ue if r["dl_sinr_db"] is not None])
        rsrp_m, rsrp_s = _mean_std([r["rsrp_dbm"] for r in w_ue if r["rsrp_dbm"] is not None])
        ue_cqi_m, ue_cqi_s = _mean_std([r["cqi"] for r in w_ue if r["cqi"] is not None])

        gnb_cqi_m, gnb_cqi_s = _mean_std([r["cqi"] for r in w_mac if r["cqi"] is not None])
        dl_mcs_m, dl_mcs_s = _mean_std([r["dl_mcs"] for r in w_mac if r["dl_mcs"] is not None])
        ul_mcs_m, ul_mcs_s = _mean_std([r["ul_mcs"] for r in w_mac if r["ul_mcs"] is not None])
        ul_sinr_m, ul_sinr_s = _mean_std([r["ul_sinr_db"] for r in w_mac if r["ul_sinr_db"] is not None])
        dl_bler_m, dl_bler_s = _mean_std([r["dl_bler_pct"] for r in w_mac if r["dl_bler_pct"] is not None])
        ul_bler_m, ul_bler_s = _mean_std([r["ul_bler_pct"] for r in w_mac if r["ul_bler_pct"] is not None])
        dl_br_m, dl_br_s = _mean_std([r["dl_brate_mbps"] for r in w_mac if r["dl_brate_mbps"] is not None])
        ul_br_m, ul_br_s = _mean_std([r["ul_brate_mbps"] for r in w_mac if r["ul_brate_mbps"] is not None])
        ch_snr_m, ch_snr_s = _mean_std(ch_snrs)

        mcs_source = "ocudu_mac_real" if (dl_mcs_m is not None or ul_mcs_m is not None) else "none"

        rows.append(
            {
                "elevation_deg": elev,
                "slant_range_km": float(st["slant_range_km"]),
                "one_way_delay_us": float(st["one_way_delay_us"]),
                "fspl_dl_db": float(st["fspl_dl_db"]),
                "t_start": t0,
                "t_end": t1,
                "dl_sinr_db_mean": dl_sinr_m,
                "dl_sinr_db_std": dl_sinr_s,
                "ul_sinr_db_mean": ul_sinr_m,
                "ul_sinr_db_std": ul_sinr_s,
                "rsrp_dbm_mean": rsrp_m,
                "rsrp_dbm_std": rsrp_s,
                "ue_cqi_mean": ue_cqi_m,
                "ue_cqi_std": ue_cqi_s,
                "gnb_cqi_mean": gnb_cqi_m,
                "gnb_cqi_std": gnb_cqi_s,
                "dl_mcs_mean": dl_mcs_m,
                "dl_mcs_std": dl_mcs_s,
                "ul_mcs_mean": ul_mcs_m,
                "ul_mcs_std": ul_mcs_s,
                "dl_bler_pct_mean": dl_bler_m,
                "dl_bler_pct_std": dl_bler_s,
                "ul_bler_pct_mean": ul_bler_m,
                "ul_bler_pct_std": ul_bler_s,
                "dl_brate_mbps_mean": dl_br_m,
                "dl_brate_mbps_std": dl_br_s,
                "ul_brate_mbps_mean": ul_br_m,
                "ul_brate_mbps_std": ul_br_s,
                "channel_snr_dl_db_mean": ch_snr_m,
                "channel_snr_dl_db_std": ch_snr_s,
                "n_mac_samples": len(w_mac),
                "n_ue_samples": len(w_ue),
                "sample_slip": max_slip,
                "mcs_source": mcs_source,
            }
        )

    return {
        "channel_profile": profile,
        "bandwidth_mhz": 5,
        "altitude_km": sched.get("altitude_km", 600.0),
        "earth_radius_km": sched.get("earth_radius_km", 6371.0),
        "settle_s": settle_s,
        "sample_slip": max_slip,
        "total_mac_records": len(mac_recs),
        "total_ue_records": len(ue_recs),
        "mcs_source": "ocudu_mac_real" if any(r["mcs_source"] == "ocudu_mac_real" for r in rows) else "none",
        "points": rows,
    }


CSV_FIELDS = [
    "elevation_deg",
    "slant_range_km",
    "one_way_delay_us",
    "fspl_dl_db",
    "dl_sinr_db_mean",
    "dl_sinr_db_std",
    "ul_sinr_db_mean",
    "ul_sinr_db_std",
    "rsrp_dbm_mean",
    "rsrp_dbm_std",
    "ue_cqi_mean",
    "ue_cqi_std",
    "gnb_cqi_mean",
    "gnb_cqi_std",
    "dl_mcs_mean",
    "dl_mcs_std",
    "ul_mcs_mean",
    "ul_mcs_std",
    "dl_bler_pct_mean",
    "dl_bler_pct_std",
    "ul_bler_pct_mean",
    "ul_bler_pct_std",
    "dl_brate_mbps_mean",
    "dl_brate_mbps_std",
    "ul_brate_mbps_mean",
    "ul_brate_mbps_std",
    "channel_snr_dl_db_mean",
    "channel_snr_dl_db_std",
    "n_mac_samples",
    "n_ue_samples",
    "sample_slip",
    "mcs_source",
]


def save_outputs(result: dict[str, Any], out_dir: Path, profile: str) -> tuple[Path, Path]:
    out_dir.mkdir(parents=True, exist_ok=True)
    stem = f"elev_sweep_{profile}_5mhz"
    csv_path = out_dir / f"{stem}.csv"
    json_path = out_dir / f"{stem}.json"

    with csv_path.open("w", encoding="utf-8", newline="") as f:
        w = csv.DictWriter(f, fieldnames=CSV_FIELDS)
        w.writeheader()
        for row in result["points"]:
            w.writerow({k: "" if row.get(k) is None else row.get(k) for k in CSV_FIELDS})

    json_path.write_text(json.dumps(result, indent=2), encoding="utf-8")
    return csv_path, json_path


def print_summary_table(result: dict[str, Any]) -> None:
    print(
        f"{'ELEV':>6} {'RANGE':>8} {'DL_SINR':>8} {'UL_SINR':>8} {'RSRP':>7} "
        f"{'UE_CQI':>7} {'DL_MCS':>7} {'UL_MCS':>7} {'DL_BLER':>8} {'UL_BLER':>8} {'SOURCE':<15}"
    )
    print("-" * 102)
    for r in result["points"]:
        def _f(v: Any, dec: int = 1) -> str:
            return "-" if v is None else f"{float(v):.{dec}f}"

        print(
            f"{r['elevation_deg']:>5.1f}° {r['slant_range_km']:>7.1f}k "
            f"{_f(r['dl_sinr_db_mean']):>8} {_f(r['ul_sinr_db_mean']):>8} {_f(r['rsrp_dbm_mean']):>7} "
            f"{_f(r['ue_cqi_mean']):>7} {_f(r['dl_mcs_mean']):>7} {_f(r['ul_mcs_mean']):>7} "
            f"{_f(r['dl_bler_pct_mean']):>8} {_f(r['ul_bler_pct_mean']):>8} {r['mcs_source']:<15}"
        )


def main() -> int:
    ap = argparse.ArgumentParser(description="Extrator de métricas CQI/MCS por ângulo de elevação.")
    ap.add_argument("--schedule", type=Path, required=True)
    ap.add_argument("--gnb-log", type=Path, required=True)
    ap.add_argument("--gnb-jsonl", type=Path, default=None)
    ap.add_argument("--ue-log", type=Path, required=True)
    ap.add_argument("--ch-log", type=Path, required=True)
    ap.add_argument("--channel-profile", default="rural")
    ap.add_argument("--settle-s", type=float, default=1.5)
    ap.add_argument("--out-dir", type=Path, default=Path("logs"))
    args = ap.parse_args()

    res = align_and_aggregate(
        schedule_path=args.schedule,
        gnb_log=args.gnb_log,
        ue_log=args.ue_log,
        ch_log=args.ch_log,
        profile=args.channel_profile,
        gnb_jsonl=args.gnb_jsonl,
        settle_s=args.settle_s,
    )
    csv_p, json_p = save_outputs(res, args.out_dir, args.channel_profile)
    print_summary_table(res)
    print(f"\n[OK] Salvo: {csv_p} e {json_p} (sample_slip={res['sample_slip']}, mcs_source={res['mcs_source']})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
