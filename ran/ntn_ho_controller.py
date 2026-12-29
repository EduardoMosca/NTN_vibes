#!/usr/bin/env python3
"""Controlador de mobilidade NTN e orquestrador CHO-Ready (Marco 9).

Como o OAI UE 2026.w51 não implementa ConditionalReconfiguration, Event T1,
Event D1 nem medição L1 de células vizinhas (ver docs/M9_CHO_CAPABILITY_AUDIT.md),
este controlador avalia em tempo real os critérios oficiais 3GPP TS 38.331 sobre
dados orbitais e de enlace reais (`ntn.telemetry.v1` + `topology.json`) e executa
handovers XnAP reais no OCUDU 26.12.0 reutilizando todas as salvaguardas do Marco 8.

Modos (`--ho-mode`):
  - baseline: disparo reativo temporizado (M7/M8)
  - a3:       TS 38.331 §5.5.4.4  (M_n - Hys > M_s + Off por TTT)
  - t1:       TS 38.331 §5.5.4.15c (t1-Threshold + duration derivado de efemérides)
  - d1:       TS 38.331 §5.5.4.15a (Ml1 - Hys > Thresh1 e Ml2 + Hys < Thresh2 por TTT)
"""

from __future__ import annotations

import argparse
import asyncio
import datetime as dt
import json
import math
import os
import re
import sys
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any

_SCRIPT_DIR = Path(__file__).resolve().parent
if str(_SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(_SCRIPT_DIR))

import ho_trigger as ht  # type: ignore

WGS84_A = 6378137.0
WGS84_F = 1.0 / 298.257223563
WGS84_E2 = WGS84_F * (2.0 - WGS84_F)
EARTH_RADIUS_M = 6371000.0
OMEGA_EARTH = 7.2921159e-5

_RE_MEAS_REPORT = re.compile(r"DCCH UL measurementReport\b", re.IGNORECASE)
_RE_PERIODIC_SLOT = re.compile(r"Run periodic config update task\b.*?\bslot=(\d+)\.(\d+)")
_RE_SIB19_EPOCH = re.compile(r"SIB19 msg update,\s*NTN serving cell=\S+:.*?\bepoch_slot=(\d+)\.(\d+)")


def lla_to_ecef_tuple(lat_deg: float, lon_deg: float, alt_m: float) -> tuple[float, float, float]:
    lat = math.radians(lat_deg)
    lon = math.radians(lon_deg)
    sin_lat, cos_lat = math.sin(lat), math.cos(lat)
    sin_lon, cos_lon = math.sin(lon), math.cos(lon)
    n_val = WGS84_A / math.sqrt(1.0 - WGS84_E2 * sin_lat * sin_lat)
    x = (n_val + alt_m) * cos_lat * cos_lon
    y = (n_val + alt_m) * cos_lat * sin_lon
    z = (n_val * (1.0 - WGS84_E2) + alt_m) * sin_lat
    return (x, y, z)


def ecef_to_lla_tuple(pos_ecef: tuple[float, float, float] | list[float]) -> tuple[float, float, float]:
    """Converte posição ECEF WGS-84 (m) em (lat_deg, lon_deg, alt_m) via Bowring."""
    x, y, z = float(pos_ecef[0]), float(pos_ecef[1]), float(pos_ecef[2])
    lon = math.atan2(y, x)
    p = math.hypot(x, y)
    b = WGS84_A * (1.0 - WGS84_F)
    ep2 = (WGS84_A * WGS84_A - b * b) / (b * b)
    if p < 1e-6:
        lat = math.copysign(math.pi / 2.0, z)
        alt = abs(z) - b
        return (math.degrees(lat), math.degrees(lon), alt)
    theta = math.atan2(z * WGS84_A, p * b)
    st, ct = math.sin(theta), math.cos(theta)
    lat = math.atan2(z + ep2 * b * st * st * st, p - WGS84_E2 * WGS84_A * ct * ct * ct)
    for _ in range(4):
        sin_lat = math.sin(lat)
        n_val = WGS84_A / math.sqrt(1.0 - WGS84_E2 * sin_lat * sin_lat)
        alt = p / max(math.cos(lat), 1e-12) - n_val
        lat = math.atan2(z, p * (1.0 - WGS84_E2 * n_val / (n_val + alt)))
    sin_lat = math.sin(lat)
    n_val = WGS84_A / math.sqrt(1.0 - WGS84_E2 * sin_lat * sin_lat)
    alt = p / max(math.cos(lat), 1e-12) - n_val
    return (math.degrees(lat), math.degrees(lon), alt)


def sat_nadir_ecef_m(sat_pos_ecef: tuple[float, float, float] | list[float]) -> tuple[float, float, float]:
    """Projeta a posição ECEF do satélite no ponto nadir sobre o elipsoide WGS-84 (alt=0)."""
    lat_deg, lon_deg, _ = ecef_to_lla_tuple(sat_pos_ecef)
    return lla_to_ecef_tuple(lat_deg, lon_deg, 0.0)


def distance_3d_m(
    a: tuple[float, float, float] | list[float],
    b: tuple[float, float, float] | list[float],
) -> float:
    return math.sqrt(
        (float(a[0]) - float(b[0])) ** 2
        + (float(a[1]) - float(b[1])) ** 2
        + (float(a[2]) - float(b[2])) ** 2
    )


def evaluate_ntn_rural_snr_db(
    elevation_deg: float,
    slant_range_m: float = 0.0,
    snr_zenith_db: float = 14.5,
    altitude_m: float = 600000.0,
    min_snr_db: float = -2.0,
) -> float:
    """Espelho exato do orçamento de enlace rural de `channel_engine_cpp/src/ntn_link_budget.cpp`."""
    elev = min(max(float(elevation_deg), 5.0), 90.0)
    s = math.sin(math.radians(elev))
    u = (1.0 / s) - 1.0
    alt_m = max(float(altitude_m), 1.0)
    range_m = float(slant_range_m)
    if range_m <= 0.0:
        re_s = EARTH_RADIUS_M * s
        range_m = math.sqrt(re_s * re_s + 2.0 * EARTH_RADIUS_M * alt_m + alt_m * alt_m) - re_s
    range_m = max(range_m, alt_m)
    delta_fspl_db = 20.0 * math.log10(range_m / alt_m)
    loss_atm_clutter_db = 0.10 + 2.30 * u
    excess_loss_db = delta_fspl_db + loss_atm_clutter_db
    return max(float(min_snr_db), float(snr_zenith_db) - excess_loss_db)


@dataclass
class EventA3Evaluator:
    """3GPP TS 38.331 §5.5.4.4 — Event A3 (vizinho melhor que servidora + offset)."""

    offset_db: float = 0.78
    hysteresis_db: float = 0.12
    ttt_ms: float = 320.0
    _enter_start_s: float | None = None
    triggered: bool = False

    def reset(self) -> None:
        self._enter_start_s = None
        self.triggered = False

    def evaluate(self, m_serving_db: float, m_neighbor_db: float, t_s: float) -> bool:
        entry_cond = (m_neighbor_db - self.hysteresis_db) > (m_serving_db + self.offset_db)
        leave_cond = (m_neighbor_db + self.hysteresis_db) < (m_serving_db + self.offset_db)

        if leave_cond:
            self._enter_start_s = None
            self.triggered = False
            return False

        if entry_cond:
            if self._enter_start_s is None:
                self._enter_start_s = t_s
            if (t_s - self._enter_start_s) * 1000.0 >= self.ttt_ms:
                self.triggered = True
                return True
            return False

        # Zona morta entre leave e entry: preserva estado atual sem oscilar.
        return self.triggered


@dataclass
class EventT1Evaluator:
    """3GPP TS 38.331 §5.5.4.15c — Event T1 (janela temporal t1-Threshold + duration)."""

    t1_threshold_s: float
    duration_s: float = 45.0

    def evaluate(self, t_s: float) -> bool:
        return self.t1_threshold_s <= t_s <= (self.t1_threshold_s + self.duration_s)


@dataclass
class EventD1Evaluator:
    """3GPP TS 38.331 §5.5.4.15a — Event D1 (distâncias a pontos de referência nadir)."""

    thresh1_m: float = 420000.0
    thresh2_m: float = 600000.0
    hysteresis_m: float = 5000.0
    ttt_ms: float = 200.0
    _enter_start_s: float | None = None
    triggered: bool = False

    def reset(self) -> None:
        self._enter_start_s = None
        self.triggered = False

    def evaluate(self, ml1_m: float, ml2_m: float, t_s: float) -> bool:
        c1_enter = (ml1_m - self.hysteresis_m) > self.thresh1_m
        c2_enter = (ml2_m + self.hysteresis_m) < self.thresh2_m
        c1_leave = (ml1_m + self.hysteresis_m) < self.thresh1_m
        c2_leave = (ml2_m - self.hysteresis_m) > self.thresh2_m

        if c1_leave or c2_leave:
            self._enter_start_s = None
            self.triggered = False
            return False

        if c1_enter and c2_enter:
            if self._enter_start_s is None:
                self._enter_start_s = t_s
            if (t_s - self._enter_start_s) * 1000.0 >= self.ttt_ms:
                self.triggered = True
                return True
            return False

        return self.triggered


def _propagate_walker_simple(t_s: float, orb: dict[str, Any]) -> tuple[float, float, float]:
    r_sat = float(orb["r_sat_m"])
    n_mean = float(orb["n_mean_rad_s"])
    inc_r = float(orb["inc_rad"])
    raan = float(orb["raan_rad"])
    u0 = float(orb["u_start_rad"])
    u = u0 + n_mean * t_s
    cos_u, sin_u = math.cos(u), math.sin(u)
    cos_i, sin_i = math.cos(inc_r), math.sin(inc_r)
    theta = raan - OMEGA_EARTH * t_s
    cos_o, sin_o = math.cos(theta), math.sin(theta)
    px = r_sat * (cos_o * cos_u - sin_o * sin_u * cos_i)
    py = r_sat * (sin_o * cos_u + cos_o * sin_u * cos_i)
    pz = r_sat * (sin_u * sin_i)
    return (px, py, pz)


def _elev_deg_from_ecef(
    sat_pos: tuple[float, float, float],
    ue_ecef: tuple[float, float, float],
    ue_up: tuple[float, float, float],
) -> float:
    dx = sat_pos[0] - ue_ecef[0]
    dy = sat_pos[1] - ue_ecef[1]
    dz = sat_pos[2] - ue_ecef[2]
    norm = math.sqrt(dx * dx + dy * dy + dz * dz)
    if norm <= 1.0:
        return 90.0
    dot = (dx * ue_up[0] + dy * ue_up[1] + dz * ue_up[2]) / norm
    return math.degrees(math.asin(max(-1.0, min(1.0, dot))))


def derive_t1_schedule_from_topology(
    topology: dict[str, Any],
    hops: list[tuple[int, int]],
    ue_lla: tuple[float, float, float] | None = None,
    t1_duration_s: float = 45.0,
    min_dwell_s: float = 4.0,
    fallback_step_s: float = 10.0,
    dt_step_s: float = 0.25,
    elev_threshold_deg: float = 54.0,
) -> dict[tuple[int, int], EventT1Evaluator]:
    """Deriva `t1-Threshold` reais em tempo orbital `t_orb_s` a partir das efemérides Walker/TLE.

    Procura o primeiro instante orbital em que a célula servidora cruza abaixo de
    `elev_threshold_deg` enquanto a célula alvo possui elevação superior (`ed > es`).
    """
    sats_by_pci: dict[int, dict[str, Any]] = {int(s["pci"]): s for s in topology.get("satellites", [])}
    if ue_lla is None:
        u_obj = topology.get("ue_position_lla", {})
        ue_lla = (
            float(u_obj.get("latitude_deg", -21.1775)),
            float(u_obj.get("longitude_deg", -47.8103)),
            float(u_obj.get("altitude_m", 546.0)),
        )
    ue_ecef = lla_to_ecef_tuple(ue_lla[0], ue_lla[1], ue_lla[2])
    lat_r, lon_r = math.radians(ue_lla[0]), math.radians(ue_lla[1])
    ue_up = (math.cos(lat_r) * math.cos(lon_r), math.cos(lat_r) * math.sin(lon_r), math.sin(lat_r))

    window_s = float(topology.get("window_s", 90.0))
    epoch_str = str(topology.get("epoch_utc", "")).replace("Z", "+00:00")
    base_epoch = (
        dt.datetime.fromisoformat(epoch_str).astimezone(dt.timezone.utc)
        if epoch_str
        else dt.datetime.now(dt.timezone.utc)
    )

    cg_mod = None
    needs_tle = any(s.get("orbit", {}).get("type") == "tle_sgp4" for s in sats_by_pci.values())
    if needs_tle:
        if str(_SCRIPT_DIR) not in sys.path:
            sys.path.insert(0, str(_SCRIPT_DIR))
        import constellation_gen as cg_mod  # type: ignore

    def sat_pos_at(sat: dict[str, Any], t_s: float) -> tuple[float, float, float]:
        orb = sat.get("orbit", {})
        if orb.get("type") == "tle_sgp4" and cg_mod is not None:
            pos, _ = cg_mod.propagate_tle_ecef(
                orb["line1"], orb["line2"], base_epoch + dt.timedelta(seconds=t_s)
            )
            return (float(pos[0]), float(pos[1]), float(pos[2]))
        return _propagate_walker_simple(t_s, orb)

    schedule: dict[tuple[int, int], EventT1Evaluator] = {}
    prev_t1 = 0.0
    for idx, (src_pci, dst_pci) in enumerate(hops):
        src = sats_by_pci.get(src_pci)
        dst = sats_by_pci.get(dst_pci)
        earliest = prev_t1 + min_dwell_s if idx > 0 else min_dwell_s
        found_t: float | None = None
        if src is not None and dst is not None:
            t_s = earliest
            while t_s <= window_s:
                es = _elev_deg_from_ecef(sat_pos_at(src, t_s), ue_ecef, ue_up)
                ed = _elev_deg_from_ecef(sat_pos_at(dst, t_s), ue_ecef, ue_up)
                if es <= elev_threshold_deg and ed > es:
                    found_t = round(t_s, 2)
                    break
                t_s += dt_step_s
            if found_t is None:
                t_s = earliest
                while t_s <= window_s:
                    es = _elev_deg_from_ecef(sat_pos_at(src, t_s), ue_ecef, ue_up)
                    ed = _elev_deg_from_ecef(sat_pos_at(dst, t_s), ue_ecef, ue_up)
                    if ed >= es:
                        found_t = round(t_s, 2)
                        break
                    t_s += dt_step_s
        if found_t is None:
            found_t = round(prev_t1 + (min_dwell_s if idx == 0 else fallback_step_s), 2)
        schedule[(src_pci, dst_pci)] = EventT1Evaluator(
            t1_threshold_s=found_t,
            duration_s=t1_duration_s,
        )
        prev_t1 = found_t
    return schedule


async def wait_for_safe_target_epoch(
    gnb_log: Path,
    min_lead_frames: int = 22,
    min_safe_frames: int = 22,
    timeout_s: float = 15.0,
) -> tuple[int, int] | None:
    """Aguarda um `SIB19 msg update` fresco com margem ESTRITA >= `min_safe_frames` (sem wrap).

    Diferente do fallback de margem curta do M8, nunca dispara com fase < `min_safe_frames`
    (evitando `epoch_sfn < frame` -> `epoch_hfn = hfn + 1` no OAI UE `configure_ntn_ta`).
    """
    required_frames = max(min_lead_frames, min_safe_frames)
    start_pos = gnb_log.stat().st_size if gnb_log.exists() else 0
    deadline = time.monotonic() + timeout_s
    cur_sfn: int | None = None
    partial = ""
    warned_short = False
    warned_wrap = False

    while time.monotonic() < deadline:
        if gnb_log.exists():
            size = gnb_log.stat().st_size
            if size < start_pos:
                start_pos = 0
                cur_sfn = None
                partial = ""
            if size > start_pos:
                with gnb_log.open("r", encoding="utf-8", errors="ignore") as f:
                    f.seek(start_pos)
                    chunk = f.read()
                    start_pos = f.tell()
                data = partial + chunk
                lines = data.splitlines(keepends=True)
                if lines and not lines[-1].endswith("\n"):
                    partial = lines.pop()
                else:
                    partial = ""
                for line in lines:
                    m_cur = _RE_PERIODIC_SLOT.search(line)
                    if m_cur:
                        cur_sfn = int(m_cur.group(1))
                        continue
                    if cur_sfn is None:
                        continue
                    m_ep = _RE_SIB19_EPOCH.search(line)
                    if m_ep:
                        ep_sfn = int(m_ep.group(1))
                        margin_frames = ep_sfn - cur_sfn
                        phase_mod = (ep_sfn - cur_sfn) % 1024
                        if ep_sfn < cur_sfn or ep_sfn >= 1016:
                            if not warned_wrap:
                                print(
                                    f"AVISO: [NTN-HO] SIB19 em {gnb_log.name} próximo do wrap-around SFN "
                                    f"(cur={cur_sfn}, ep={ep_sfn}, phase=+{phase_mod}); aguardando próximo ciclo sem wrap.",
                                    flush=True,
                                )
                                warned_wrap = True
                            cur_sfn = None
                            continue
                        if margin_frames >= required_frames:
                            return (cur_sfn, ep_sfn)
                        if not warned_short:
                            print(
                                f"AVISO: [NTN-HO] Fase SIB19 em {gnb_log.name} é +{margin_frames} frames "
                                f"(< {required_frames}); recusando disparo inseguro e aguardando próximo ciclo limpo.",
                                flush=True,
                            )
                            warned_short = True
                        cur_sfn = None
        await asyncio.sleep(0.01)
    return None


def count_meas_reports(gnb_log: Path | None) -> int:
    if gnb_log is None or not gnb_log.exists():
        return 0
    txt = gnb_log.read_text(encoding="utf-8", errors="ignore")
    return len(_RE_MEAS_REPORT.findall(txt))


def _index_sats_dict(sats_list: list[dict[str, Any]]) -> dict[int, dict[str, Any]]:
    by_key: dict[int, dict[str, Any]] = {}
    for entry in sats_list:
        if "pci" in entry:
            by_key[int(entry["pci"])] = entry
        elif "index" in entry:
            by_key[int(entry["index"])] = entry
        else:
            m = re.search(r"(\d+)$", str(entry.get("id", entry.get("sat_id", ""))))
            if m:
                by_key[int(m.group(1))] = entry
    return by_key


def _extract_sat_pos_ecef(sat_entry: dict[str, Any] | None) -> list[float] | None:
    if not sat_entry:
        return None
    pos = sat_entry.get("pos_ecef")
    if isinstance(pos, (list, tuple)) and len(pos) == 3:
        vals = [float(pos[0]), float(pos[1]), float(pos[2])]
        if any(abs(v) > 1.0 for v in vals):
            return vals
    ep = sat_entry.get("ephemeris_ecef")
    if isinstance(ep, dict) and {"pos_x_m", "pos_y_m", "pos_z_m"}.issubset(ep.keys()):
        vals = [float(ep["pos_x_m"]), float(ep["pos_y_m"]), float(ep["pos_z_m"])]
        if any(abs(v) > 1.0 for v in vals):
            return vals
    return None


class TelemetryCache:
    """Assinante assíncrono multipart-safe para `ntn.telemetry.v1` via ZMQ SUB.

    IMPORTANTE: NÃO usar `ZMQ_CONFLATE` em sockets `ZMQ_SUB` que recebem mensagens
    multipart `[topic, json_payload]`: o `libzmq` descarta o frame de payload.
    Em vez disso, drenamos a fila em modo `NOBLOCK` após cada `recv_multipart()`
    mantendo sempre a amostra JSON mais recente e válida com zero backlog.
    """

    def __init__(self, endpoint: str, interval_ms: float = 100.0) -> None:
        self.endpoint = endpoint
        self.interval_ms = interval_ms
        self.latest: dict[str, Any] | None = None
        self.rx_count: int = 0
        self.last_rx_mono: float = 0.0
        self._ctx = None
        self._sock = None
        self._task: asyncio.Task | None = None
        self._stop = False

    async def start(self) -> None:
        import zmq
        import zmq.asyncio

        self._ctx = zmq.asyncio.Context()
        self._sock = self._ctx.socket(zmq.SUB)
        self._sock.setsockopt(zmq.LINGER, 0)
        self._sock.setsockopt(zmq.RCVHWM, 64)
        self._sock.setsockopt(zmq.SUBSCRIBE, b"ntn.telemetry.v1")
        self._sock.connect(self.endpoint)
        self._task = asyncio.create_task(self._loop())

    def _ingest_parts(self, parts: list[bytes]) -> bool:
        if len(parts) < 2:
            return False
        try:
            doc = json.loads(parts[-1].decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError):
            return False
        if not isinstance(doc, dict) or not (doc.get("sats") or doc.get("serving_satellite")):
            return False
        self.latest = doc
        self.rx_count += 1
        self.last_rx_mono = time.monotonic()
        return True

    async def _loop(self) -> None:
        import zmq

        assert self._sock is not None
        while not self._stop:
            try:
                parts = await asyncio.wait_for(self._sock.recv_multipart(), timeout=0.25)
                self._ingest_parts(parts)
                # Drena amostras mais novas acumuladas sem bloquear (substitui CONFLATE com segurança).
                while not self._stop:
                    try:
                        more = self._sock.recv_multipart(flags=zmq.NOBLOCK)
                        if asyncio.isfuture(more) or asyncio.iscoroutine(more):
                            more = await more
                        self._ingest_parts(more)
                    except zmq.Again:
                        break
            except asyncio.TimeoutError:
                continue
            except zmq.ZMQError:
                break

    async def close(self) -> None:
        self._stop = True
        if self._task is not None:
            self._task.cancel()
            try:
                await self._task
            except asyncio.CancelledError:
                pass
        if self._sock is not None:
            self._sock.close(0)
        if self._ctx is not None:
            self._ctx.term()

    async def wait_ready(
        self,
        required_pcis: set[int],
        ue_ids: list[int] | None = None,
        timeout_s: float = 3.0,
    ) -> dict[str, Any]:
        """Health-check explícito: exige amostra válida com todos os PCIs requeridos em <= `timeout_s`."""
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            payload = self.latest
            if payload is not None:
                global_sats = _index_sats_dict(payload.get("sats") or [])
                if required_pcis.issubset(global_sats.keys()):
                    all_ok = True
                    for pci in required_pcis:
                        entry = global_sats[pci]
                        if _extract_sat_pos_ecef(entry) is None or float(entry.get("range_km", 0.0)) <= 0.0:
                            all_ok = False
                            break
                    if all_ok and ue_ids and payload.get("ues"):
                        avail_ues = {int(u.get("ue_idx", -1)) for u in payload.get("ues", [])}
                        if not set(ue_ids).issubset(avail_ues):
                            all_ok = False
                    if all_ok:
                        return payload
            await asyncio.sleep(0.05)

        raise RuntimeError(
            f"Health-check de telemetria falhou após {timeout_s:.1f}s em {self.endpoint} "
            f"(rx_count={self.rx_count}, required_pcis={sorted(required_pcis)})."
        )

    def snapshot_for(
        self,
        ue_idx: int,
        serving_pci: int,
        target_pci: int,
        ue_ecef: tuple[float, float, float],
        snr_zenith_db: float,
    ) -> dict[str, float] | None:
        payload = self.latest
        if payload is None:
            return None

        global_sats = _index_sats_dict(payload.get("sats") or [])
        ue_sats = global_sats
        for u in payload.get("ues") or []:
            if int(u.get("ue_idx", -1)) == ue_idx:
                ue_sats = _index_sats_dict(u.get("sats") or [])
                break

        s_srv = ue_sats.get(serving_pci) or global_sats.get(serving_pci)
        s_tgt = ue_sats.get(target_pci) or global_sats.get(target_pci)
        if s_srv is None or s_tgt is None:
            return None

        srv_elev = float(s_srv.get("elev_deg", s_srv.get("elevation_deg", 0.0)))
        tgt_elev = float(s_tgt.get("elev_deg", s_tgt.get("elevation_deg", 0.0)))
        srv_range_m = float(s_srv.get("range_km", 0.0)) * 1000.0
        tgt_range_m = float(s_tgt.get("range_km", 0.0)) * 1000.0
        if srv_range_m <= 0.0 and "slant_range_m" in s_srv:
            srv_range_m = float(s_srv["slant_range_m"])
        if tgt_range_m <= 0.0 and "slant_range_m" in s_tgt:
            tgt_range_m = float(s_tgt["slant_range_m"])

        srv_snr = evaluate_ntn_rural_snr_db(srv_elev, srv_range_m, snr_zenith_db=snr_zenith_db)
        tgt_snr = evaluate_ntn_rural_snr_db(tgt_elev, tgt_range_m, snr_zenith_db=snr_zenith_db)

        # `ues[].sats[]` omite `pos_ecef`, então obtemos sempre do vetor global `payload["sats"]`.
        srv_pos = _extract_sat_pos_ecef(global_sats.get(serving_pci)) or _extract_sat_pos_ecef(s_srv)
        tgt_pos = _extract_sat_pos_ecef(global_sats.get(target_pci)) or _extract_sat_pos_ecef(s_tgt)
        srv_dist_m = distance_3d_m(ue_ecef, sat_nadir_ecef_m(srv_pos)) if srv_pos else 0.0
        tgt_dist_m = distance_3d_m(ue_ecef, sat_nadir_ecef_m(tgt_pos)) if tgt_pos else 0.0

        t_orb_s = float(payload["t_pass_s"]) if "t_pass_s" in payload else float(payload.get("seq", 0)) * (self.interval_ms / 1000.0)
        return {
            "t_orb_s": t_orb_s,
            "serving_elev_deg": srv_elev,
            "target_elev_deg": tgt_elev,
            "serving_range_m": srv_range_m,
            "target_range_m": tgt_range_m,
            "serving_snr_db": srv_snr,
            "target_snr_db": tgt_snr,
            "serving_dist_ref_m": srv_dist_m,
            "target_dist_ref_m": tgt_dist_m,
        }


async def wait_for_trigger_condition(
    ho_mode: str,
    ue_idx: int,
    serving_pci: int,
    target_pci: int,
    ue_ecef: tuple[float, float, float],
    tel: TelemetryCache | None,
    t0_mono: float,
    min_wait_s: float,
    max_wait_s: float,
    snr_zenith_db: float,
    a3_cfg: dict[str, float],
    d1_cfg: dict[str, float],
    t1_eval: EventT1Evaluator | None,
) -> tuple[bool, str, dict[str, float]]:
    """Aguarda a condição 3GPP do modo selecionado, respeitando `[min_wait_s, max_wait_s]`."""
    a3_eval = EventA3Evaluator(
        offset_db=a3_cfg["offset_db"],
        hysteresis_db=a3_cfg["hysteresis_db"],
        ttt_ms=a3_cfg["ttt_ms"],
    )
    d1_eval = EventD1Evaluator(
        thresh1_m=d1_cfg["thresh1_m"],
        thresh2_m=d1_cfg["thresh2_m"],
        hysteresis_m=d1_cfg["hysteresis_m"],
        ttt_ms=d1_cfg["ttt_ms"],
    )

    last_snap: dict[str, float] = {
        "t_orb_s": 0.0,
        "serving_elev_deg": 0.0,
        "target_elev_deg": 0.0,
        "serving_snr_db": 0.0,
        "target_snr_db": 0.0,
        "serving_dist_ref_m": 0.0,
        "target_dist_ref_m": 0.0,
    }
    t_enter = time.monotonic()
    deadline = t_enter + max_wait_s

    while True:
        now = time.monotonic()
        t_rel = now - t0_mono
        waited = now - t_enter
        if tel is not None:
            snap = tel.snapshot_for(ue_idx, serving_pci, target_pci, ue_ecef, snr_zenith_db)
            if snap is not None:
                last_snap = snap

        t_orb = last_snap.get("t_orb_s", t_rel)
        if waited >= min_wait_s:
            if ho_mode == "baseline":
                return (True, "baseline_timer", last_snap)
            if ho_mode == "a3":
                if a3_eval.evaluate(last_snap["serving_snr_db"], last_snap["target_snr_db"], now):
                    return (True, "event_a3_3gpp_ts38331", last_snap)
            elif ho_mode == "t1":
                if t1_eval is not None and t1_eval.evaluate(t_orb):
                    return (True, "event_t1_3gpp_ts38331", last_snap)
            elif ho_mode == "d1":
                if d1_eval.evaluate(last_snap["serving_dist_ref_m"], last_snap["target_dist_ref_m"], now):
                    return (True, "event_d1_3gpp_ts38331", last_snap)

        if now >= deadline:
            return (False, f"{ho_mode}_max_wait_fallback", last_snap)

        await asyncio.sleep(0.05)


async def send_trigger_handover(
    ws_url: str,
    serving_pci: int,
    rnti: int,
    target_pci: int,
    plmn: str,
    tac: int,
) -> tuple[float, float, dict[str, Any]]:
    import websockets

    cmd = {
        "cmd": "trigger_handover",
        "serving_pci": serving_pci,
        "rnti": rnti,
        "target_pci": target_pci,
        "plmn": plmn,
        "tac": tac,
    }
    t_trigger = time.time()
    print(f"[NTN-HO] t={t_trigger:.3f} -> {ws_url}: {json.dumps(cmd)}", flush=True)
    async with websockets.connect(ws_url, ping_interval=None, open_timeout=3) as ws:
        await ws.send(json.dumps(cmd))
        try:
            reply_raw = await asyncio.wait_for(ws.recv(), timeout=3.0)
        except asyncio.TimeoutError:
            reply_raw = '{"error":"timeout aguardando resposta"}'
    t_reply = time.time()
    print(
        f"[NTN-HO] t={t_reply:.3f} ({(t_reply - t_trigger) * 1000.0:.1f} ms) reply={reply_raw}",
        flush=True,
    )
    try:
        reply_obj = json.loads(reply_raw)
    except json.JSONDecodeError:
        reply_obj = {"error": f"invalid json: {reply_raw}"}
    return (t_trigger, t_reply, reply_obj)


async def run_controller(args: argparse.Namespace) -> int:
    plan_data = json.loads(args.ho_plan.read_text(encoding="utf-8"))
    chain_str = str(plan_data.get("chain", ""))
    if not chain_str:
        print(f"ERRO: [NTN-HO] ho_plan {args.ho_plan} sem saltos.", file=sys.stderr, flush=True)
        return 2
    hops = ht.parse_chain(chain_str)
    ws_map = ht.parse_kv_map(str(plan_data.get("ws_urls", "")))
    log_map = {k: Path(v) for k, v in ht.parse_kv_map(str(plan_data.get("gnb_logs", ""))).items()}
    hop_delays = [
        float(x.strip())
        for x in (args.hop_delays or str(plan_data.get("hop_delays", ""))).split(",")
        if x.strip()
    ]

    ue_log_map: dict[int, Path] = {}
    if args.ue_logs:
        ue_log_map = {k: Path(v) for k, v in ht.parse_kv_map(args.ue_logs).items()}
    ue_ecef_map: dict[int, tuple[float, float, float]] = {}
    if args.ues_json and args.ues_json.exists():
        ues_doc = json.loads(args.ues_json.read_text(encoding="utf-8"))
        for raw_u in ues_doc.get("ues", []):
            uidx = int(raw_u["ue_idx"])
            if uidx not in ue_log_map:
                ue_log_map[uidx] = Path(f"/tmp/ntn5g/oaiue_ue{uidx}_stdout.log")
            em = raw_u.get("ecef_m")
            if isinstance(em, (list, tuple)) and len(em) == 3:
                ue_ecef_map[uidx] = (float(em[0]), float(em[1]), float(em[2]))
            else:
                ue_ecef_map[uidx] = lla_to_ecef_tuple(
                    float(raw_u["lat"]), float(raw_u["lon"]), float(raw_u["alt_m"])
                )
    if not ue_log_map:
        ue_log_map = {1: args.ue_log}
    if not ue_ecef_map:
        topo_u = {}
        if args.topology and args.topology.exists():
            topo_u = json.loads(args.topology.read_text(encoding="utf-8")).get("ue_position_lla", {})
        ue_ecef_map[1] = lla_to_ecef_tuple(
            float(topo_u.get("latitude_deg", -21.1775)),
            float(topo_u.get("longitude_deg", -47.8103)),
            float(topo_u.get("altitude_m", 546.0)),
        )

    ue_ids = sorted(ue_log_map.keys())
    expected_hops = len(ue_ids) * len(hops)
    if len(ue_ids) >= 2:
        tpl_src = args.trigger_template or str(plan_data.get("per_ue_trigger_files", ""))
    else:
        tpl_src = args.trigger_template or str(plan_data.get("trigger_files", ""))
    trig_templates = [p.strip() for p in tpl_src.split(",") if p.strip()]
    if len(trig_templates) < len(hops):
        print("ERRO: [NTN-HO] trigger templates insuficientes para a cadeia.", file=sys.stderr, flush=True)
        return 2

    t1_schedule: dict[tuple[int, int], EventT1Evaluator] = {}
    if args.topology and args.topology.exists():
        topo_doc = json.loads(args.topology.read_text(encoding="utf-8"))
        t1_schedule = derive_t1_schedule_from_topology(
            topo_doc,
            hops,
            t1_duration_s=args.t1_duration_s,
            min_dwell_s=args.min_dwell_s,
            elev_threshold_deg=args.t1_elev_threshold_deg,
        )
        for pair, ev_t1 in t1_schedule.items():
            print(
                f"[NTN-HO] T1 schedule PCI={pair[0]}->{pair[1]}: "
                f"t1_threshold={ev_t1.t1_threshold_s:.2f}s duration={ev_t1.duration_s:.1f}s "
                f"(elev_thresh={args.t1_elev_threshold_deg:.1f}°)",
                flush=True,
            )

    required_pcis = {p for pair in hops for p in pair}
    tel: TelemetryCache | None = None
    if args.telemetry:
        tel = TelemetryCache(args.telemetry, interval_ms=args.telemetry_interval_ms)
        await tel.start()
        try:
            init_doc = await tel.wait_ready(
                required_pcis=required_pcis,
                ue_ids=ue_ids if len(ue_ids) >= 2 else None,
                timeout_s=args.telemetry_timeout_s,
            )
            snap0 = tel.snapshot_for(
                ue_ids[0], hops[0][0], hops[0][1], ue_ecef_map[ue_ids[0]], args.snr_zenith_db
            )
            if snap0 is None:
                raise RuntimeError("Snapshot inicial nulo mesmo após wait_ready().")
            print(
                f"[NTN-HO] Telemetria OK (seq={init_doc.get('seq', '?')}, t_orb={snap0['t_orb_s']:.1f}s, "
                f"elev=({snap0['serving_elev_deg']:.2f},{snap0['target_elev_deg']:.2f})°, "
                f"snr=({snap0['serving_snr_db']:.2f},{snap0['target_snr_db']:.2f})dB, "
                f"dist_ref=({snap0['serving_dist_ref_m']/1000:.1f},{snap0['target_dist_ref_m']/1000:.1f})km)",
                flush=True,
            )
        except Exception as exc:
            print(f"ERRO: [NTN-HO] {exc}", file=sys.stderr, flush=True)
            await tel.close()
            return 2

    a3_cfg = {
        "offset_db": args.a3_offset_db,
        "hysteresis_db": args.a3_hyst_db,
        "ttt_ms": args.a3_ttt_ms,
    }
    d1_cfg = {
        "thresh1_m": args.d1_thresh1_m,
        "thresh2_m": args.d1_thresh2_m,
        "hysteresis_m": args.d1_hyst_m,
        "ttt_ms": args.d1_ttt_ms,
    }

    print(
        f"[NTN-HO] mode={args.ho_mode} UEs={ue_ids} chain={hops} expected_hops={expected_hops} "
        f"min_dwell={args.min_dwell_s:.1f}s max_wait={args.max_wait_s:.1f}s "
        f"ue_stagger={args.ue_stagger_s:.1f}s event_timeout={args.event_timeout_ms:.0f}ms "
        f"confirm_timeout={args.confirm_timeout_s:.1f}s min_sib19_frames={args.min_safe_sib19_frames}",
        flush=True,
    )

    t0_mono = time.monotonic()
    all_events: list[dict[str, Any]] = []
    by_ue: dict[str, list[dict[str, Any]]] = {str(u): [] for u in ue_ids}
    ue_offsets: dict[int, int] = {u: 0 for u in ue_ids}
    ue_rntis: dict[int, int | None] = {u: None for u in ue_ids}
    ue_serving_pci: dict[int, int] = {u: hops[0][0] for u in ue_ids}
    ue_confirmed: dict[int, bool] = {u: True for u in ue_ids}
    had_failure = False

    def _persist_events() -> None:
        if args.events_json:
            args.events_json.write_text(
                json.dumps(
                    {
                        "ho_mode": args.ho_mode,
                        "chain": chain_str,
                        "num_ues": len(ue_ids),
                        "chain_len": len(hops),
                        "expected_hops": expected_hops,
                        "hops": all_events,
                        "by_ue": by_ue,
                    },
                    indent=2,
                ),
                encoding="utf-8",
            )

    def _record_skip(hop_idx: int, ue_idx: int, src_pci: int, dst_pci: int, status: str) -> None:
        nonlocal had_failure
        had_failure = True
        ev = {
            "hop": hop_idx + 1,
            "ue_idx": ue_idx,
            "ho_mode": args.ho_mode,
            "serving_pci": src_pci,
            "target_pci": dst_pci,
            "t_trigger": time.time(),
            "t_ramp_start": time.time(),
            "trigger_time_s": round(time.monotonic() - t0_mono, 3),
            "trigger_condition_met": False,
            "trigger_condition_reason": status,
            "status": status,
            "ho_confirmed": False,
        }
        all_events.append(ev)
        by_ue[str(ue_idx)].append(ev)
        _persist_events()

    try:
        for idx, (src_pci, dst_pci) in enumerate(hops):
            base_delay = hop_delays[idx] if idx < len(hop_delays) else args.min_dwell_s
            min_wait = base_delay if args.ho_mode == "baseline" else args.min_dwell_s
            max_wait = max(min_wait, args.max_wait_s)

            for u_pos, ue_idx in enumerate(ue_ids):
                ue_log = ue_log_map[ue_idx]
                gnb_src_log = log_map.get(src_pci)
                gnb_dst_log = log_map.get(dst_pci)

                if idx == 0:
                    deadline = time.monotonic() + args.rnti_timeout_s
                    rnti = None
                    while time.monotonic() < deadline:
                        rnti = ht.find_ue_rnti_from_ue_log(ue_log)
                        if rnti is not None:
                            break
                        await asyncio.sleep(0.1)
                else:
                    if not ue_confirmed[ue_idx] or ue_serving_pci[ue_idx] != src_pci:
                        print(
                            f"AVISO: [NTN-HO] UE{ue_idx} não confirmado em PCI={src_pci} "
                            f"(atual={ue_serving_pci[ue_idx]}); pulando apenas UE{ue_idx} no salto #{idx + 1}.",
                            file=sys.stderr,
                            flush=True,
                        )
                        _record_skip(idx, ue_idx, src_pci, dst_pci, "skipped_prev_hop_unconfirmed")
                        continue
                    rnti = ue_rntis[ue_idx]
                    if rnti is None:
                        rnti = await ht.wait_for_ue_on_pci(
                            ue_log, gnb_src_log, src_pci,
                            min_ue_log_offset=ue_offsets[ue_idx],
                            timeout_s=args.rnti_timeout_s,
                        )
                    if rnti is None or not ht._gnb_confirmed_rnti(gnb_src_log, rnti):
                        print(
                            f"AVISO: [NTN-HO] UE{ue_idx} C-RNTI não confirmado em PCI={src_pci}; "
                            f"pulando apenas UE{ue_idx} no salto #{idx + 1}.",
                            file=sys.stderr,
                            flush=True,
                        )
                        _record_skip(idx, ue_idx, src_pci, dst_pci, "skipped_rnti_unconfirmed")
                        continue

                if rnti is None or rnti == 0:
                    print(
                        f"AVISO: [NTN-HO] UE{ue_idx} C-RNTI ausente em {ue_log} (PCI={src_pci}); "
                        f"pulando apenas UE{ue_idx}.",
                        file=sys.stderr,
                        flush=True,
                    )
                    _record_skip(idx, ue_idx, src_pci, dst_pci, "skipped_rnti_missing")
                    continue

                per_ue_min_wait = min_wait if u_pos == 0 else 0.0
                cond_met, cond_reason, snap = await wait_for_trigger_condition(
                    ho_mode=args.ho_mode,
                    ue_idx=ue_idx,
                    serving_pci=src_pci,
                    target_pci=dst_pci,
                    ue_ecef=ue_ecef_map.get(ue_idx, ue_ecef_map[ue_ids[0]]),
                    tel=tel,
                    t0_mono=t0_mono,
                    min_wait_s=per_ue_min_wait,
                    max_wait_s=max_wait,
                    snr_zenith_db=args.snr_zenith_db,
                    a3_cfg=a3_cfg,
                    d1_cfg=d1_cfg,
                    t1_eval=t1_schedule.get((src_pci, dst_pci)),
                )

                trigger_time_s = round(time.monotonic() - t0_mono, 3)
                print(
                    f"[NTN-HO] [HOP #{idx + 1} UE{ue_idx}] mode={args.ho_mode} met={cond_met} "
                    f"reason={cond_reason} t=+{trigger_time_s:.2f}s t_orb={snap.get('t_orb_s', 0.0):.1f}s "
                    f"elev=({snap['serving_elev_deg']:.2f},{snap['target_elev_deg']:.2f})° "
                    f"snr=({snap['serving_snr_db']:.2f},{snap['target_snr_db']:.2f})dB "
                    f"dist_ref=({snap['serving_dist_ref_m']/1000:.1f},{snap['target_dist_ref_m']/1000:.1f})km",
                    flush=True,
                )

                target_cur_sfn: int | None = None
                target_epoch_sfn: int | None = None
                if gnb_dst_log is not None:
                    aligned = await wait_for_safe_target_epoch(
                        gnb_dst_log,
                        min_lead_frames=args.epoch_lead_frames,
                        min_safe_frames=args.min_safe_sib19_frames,
                        timeout_s=args.epoch_timeout_s,
                    )
                    if aligned is None:
                        print(
                            f"AVISO: [NTN-HO] Nenhum SIB19 com margem >= {args.min_safe_sib19_frames} frames "
                            f"em PCI={dst_pci} para UE{ue_idx}; abortando apenas este par (UE, hop).",
                            file=sys.stderr,
                            flush=True,
                        )
                        _record_skip(idx, ue_idx, src_pci, dst_pci, "skipped_sib19_margin_timeout")
                        continue
                    target_cur_sfn, target_epoch_sfn = aligned
                    print(
                        f"[NTN-HO] UE{ue_idx} alinhado SIB19 PCI={dst_pci}: "
                        f"{target_cur_sfn}->{target_epoch_sfn} (+{target_epoch_sfn - target_cur_sfn} frames)",
                        flush=True,
                    )

                fresh_rnti = ht.find_ue_rnti_from_ue_log(ue_log, start_offset=ue_offsets[ue_idx] if idx > 0 else 0)
                if fresh_rnti is not None and fresh_rnti != rnti:
                    rnti = fresh_rnti

                meas_reports_rx = count_meas_reports(gnb_src_log)
                ue_log_offset = ue_log.stat().st_size if ue_log.exists() else 0
                t_trigger, t_reply, reply_obj = await send_trigger_handover(
                    ws_map[src_pci], src_pci, rnti, dst_pci, args.plmn, args.tac
                )
                if "error" in reply_obj:
                    print(
                        f"AVISO: [NTN-HO] OCUDU rejeitou trigger_handover UE{ue_idx}: {reply_obj['error']}",
                        file=sys.stderr,
                        flush=True,
                    )
                    ue_confirmed[ue_idx] = False
                    _record_skip(idx, ue_idx, src_pci, dst_pci, f"ws_error: {reply_obj['error']}")
                    continue

                event_ms, trigger_reason = await ht.wait_for_ue_reconfig_event(
                    ue_log, ue_log_offset, old_rnti=rnti, timeout_ms=args.event_timeout_ms
                )
                t_ramp = time.time()
                trig_path = Path(trig_templates[idx].replace("{ue}", str(ue_idx)))
                ev: dict[str, Any] = {
                    "hop": idx + 1,
                    "ue_idx": ue_idx,
                    "ho_mode": args.ho_mode,
                    "rnti": rnti,
                    "rnti_hex": f"0x{rnti:04x}",
                    "serving_pci": src_pci,
                    "target_pci": dst_pci,
                    "t_trigger": t_trigger,
                    "t_reply": t_reply,
                    "t_ramp_start": t_ramp,
                    "trigger_time_s": trigger_time_s,
                    "t_orb_s": round(snap.get("t_orb_s", 0.0), 2),
                    "ramp_lead_ms": round(event_ms, 1),
                    "event_ms": round(event_ms, 1),
                    "trigger_reason": trigger_reason,
                    "trigger_condition_met": cond_met,
                    "trigger_condition_reason": cond_reason,
                    "serving_elev_deg": round(snap["serving_elev_deg"], 3),
                    "target_elev_deg": round(snap["target_elev_deg"], 3),
                    "serving_dist_ref_km": round(snap["serving_dist_ref_m"] / 1000.0, 3),
                    "target_dist_ref_km": round(snap["target_dist_ref_m"] / 1000.0, 3),
                    "serving_snr_db": round(snap["serving_snr_db"], 3),
                    "target_snr_db": round(snap["target_snr_db"], 3),
                    "serving_meas_reports_rx": meas_reports_rx,
                    "target_cur_sfn": target_cur_sfn,
                    "target_epoch_sfn": target_epoch_sfn,
                    "reply": reply_obj,
                }
                tmp_path = trig_path.with_suffix(".tmp")
                tmp_path.write_text(json.dumps(ev), encoding="utf-8")
                os.replace(tmp_path, trig_path)
                print(
                    f"[NTN-HO] [HOP #{idx + 1} UE{ue_idx}] Trigger criado ({trig_path}) "
                    f"+{(t_ramp - t_trigger) * 1000.0:.1f} ms (event_ms={event_ms:.1f} ms, reason={trigger_reason})",
                    flush=True,
                )

                ue_offsets[ue_idx] = ue_log_offset
                new_rnti = await ht.wait_for_ue_on_pci(
                    ue_log, gnb_dst_log, dst_pci, min_ue_log_offset=ue_log_offset, timeout_s=args.confirm_timeout_s
                )
                if new_rnti is not None:
                    ue_rntis[ue_idx] = new_rnti
                    ue_serving_pci[ue_idx] = dst_pci
                    ue_confirmed[ue_idx] = True
                    ev["target_rnti"] = new_rnti
                    ev["target_rnti_hex"] = f"0x{new_rnti:04x}"
                    ev["status"] = "confirmed"
                    ev["ho_confirmed"] = True
                else:
                    ue_rntis[ue_idx] = None
                    ue_confirmed[ue_idx] = False
                    ev["status"] = "confirm_timeout"
                    ev["ho_confirmed"] = False
                    had_failure = True
                    print(
                        f"AVISO: [NTN-HO] UE{ue_idx} não confirmou HO #{idx + 1} para PCI={dst_pci} em "
                        f"{args.confirm_timeout_s:.1f}s; seguindo com os demais UEs.",
                        file=sys.stderr,
                        flush=True,
                    )

                all_events.append(ev)
                by_ue[str(ue_idx)].append(ev)
                _persist_events()

                # Espelha ran/ho_trigger.py:721: aguarda stagger somente APÓS confirmação/timeout do UE anterior
                # para evitar colisão de PRACH/SIB19/PathSwitch no mesmo gNB alvo.
                if u_pos + 1 < len(ue_ids) and args.ue_stagger_s > 0.0:
                    print(
                        f"[NTN-HO] Settle Multi-UE após UE{ue_idx}: aguardando {args.ue_stagger_s:.1f}s "
                        f"antes de UE{ue_ids[u_pos + 1]}...",
                        flush=True,
                    )
                    await asyncio.sleep(args.ue_stagger_s)
            if idx + 1 < len(hops):
                await asyncio.sleep(0.5)
    finally:
        if tel is not None:
            await tel.close()

    return 2 if had_failure else 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Controlador NTN CHO-Ready (Marco 9: baseline|a3|t1|d1).")
    ap.add_argument("--ho-mode", choices=["baseline", "a3", "t1", "d1"], default="baseline")
    ap.add_argument("--ho-plan", type=Path, required=True)
    ap.add_argument("--topology", type=Path, default=None)
    ap.add_argument("--ues-json", type=Path, default=None)
    ap.add_argument("--ue-log", type=Path, default=Path("/tmp/ntn5g/oaiue_ue1_stdout.log"))
    ap.add_argument("--ue-logs", default="")
    ap.add_argument("--telemetry", default="ipc:///tmp/ntn5g/orbital_telemetry.ipc")
    ap.add_argument("--telemetry-interval-ms", type=float, default=100.0)
    ap.add_argument("--telemetry-timeout-s", type=float, default=3.0)
    ap.add_argument("--trigger-template", default="")
    ap.add_argument("--hop-delays", default="")
    ap.add_argument("--min-dwell-s", type=float, default=4.0)
    ap.add_argument("--max-wait-s", type=float, default=28.0)
    ap.add_argument("--ue-stagger-s", type=float, default=2.5)
    ap.add_argument("--snr-zenith-db", type=float, default=14.5)
    ap.add_argument("--a3-offset-db", type=float, default=0.78)
    ap.add_argument("--a3-hyst-db", type=float, default=0.12)
    ap.add_argument("--a3-ttt-ms", type=float, default=320.0)
    ap.add_argument("--t1-elev-threshold-deg", type=float, default=54.0)
    ap.add_argument("--t1-duration-s", type=float, default=45.0)
    ap.add_argument("--d1-thresh1-m", type=float, default=420000.0)
    ap.add_argument("--d1-thresh2-m", type=float, default=600000.0)
    ap.add_argument("--d1-hyst-m", type=float, default=5000.0)
    ap.add_argument("--d1-ttt-ms", type=float, default=200.0)
    ap.add_argument("--epoch-lead-frames", type=int, default=22)
    ap.add_argument("--min-safe-sib19-frames", type=int, default=22)
    ap.add_argument("--min-fallback-frames", type=int, default=20)
    ap.add_argument("--phase-wait-s", type=float, default=6.0)
    ap.add_argument("--epoch-timeout-s", type=float, default=15.0)
    ap.add_argument("--event-timeout-ms", type=float, default=200.0)
    ap.add_argument("--confirm-timeout-s", type=float, default=8.0)
    ap.add_argument("--rnti-timeout-s", type=float, default=20.0)
    ap.add_argument("--plmn", default="00101")
    ap.add_argument("--tac", type=int, default=7)
    ap.add_argument("--events-json", type=Path, default=Path("/tmp/ntn5g/ho_events_m9.json"))
    args = ap.parse_args()
    return asyncio.run(run_controller(args))


if __name__ == "__main__":
    raise SystemExit(main())
