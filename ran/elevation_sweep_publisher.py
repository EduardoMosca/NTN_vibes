#!/usr/bin/env python3
"""Publicador de varredura de elevação LEO (10°–90°, 1 satélite) — schema ntn.telemetry.v1.

Publica telemetria orbital determinística para caracterização de link-adaptation
(CQI OAI UE + DL/UL MCS reais OCUDU gNB) em função do ângulo de elevação theta:
  - Geometria esférica exata (h = 600 km, R_E = 6371 km):
      d(theta) = sqrt((R_E * sin(theta))^2 + 2 * R_E * h + h^2) - R_E * sin(theta)
  - Warmup inicial em `--warmup-elev` (padrão 60°) até surgir `--attach-signal`
    ou expirar `--attach-timeout-s`.
  - Varredura configurável (padrão 90° -> 10°, passo 5°, dwell 8 s: 17 patamares),
    gravando `elevation_schedule.json` com timestamps exatos [t_start, t_end] e
    offset monotônico->epoch para alinhamento preciso dos logs do OAI UE e OCUDU.
"""

from __future__ import annotations

import argparse
import csv
import datetime as dt
import json
import math
import os
import signal
import sys
import time
from pathlib import Path
from typing import Any

import numpy as np

try:
    import zmq
except ImportError:  # permite importar funções geométricas em testes sem pyzmq
    zmq = None  # type: ignore[assignment]

WGS84_A = 6378137.0
WGS84_F = 1.0 / 298.257223563
WGS84_E2 = WGS84_F * (2.0 - WGS84_F)
EARTH_RADIUS_M = 6371000.0
C_LIGHT = 299792458.0

DEFAULT_DL_FREQ_HZ = 2185.0e6
DEFAULT_UL_FREQ_HZ = 1995.0e6
DEFAULT_UE_LAT = -21.1775
DEFAULT_UE_LON = -47.8103
DEFAULT_UE_ALT = 546.0

running = True


def _handle_sig(_signum: int, _frame: object) -> None:
    global running
    running = False


def slant_range_m(
    elevation_deg: float,
    altitude_m: float = 600000.0,
    earth_radius_m: float = EARTH_RADIUS_M,
) -> float:
    """Distância inclinada exata d(theta) = sqrt((R_E*sin(theta))^2 + 2*R_E*h + h^2) - R_E*sin(theta)."""
    elev_rad = math.radians(max(0.0, min(90.0, float(elevation_deg))))
    re_sin = earth_radius_m * math.sin(elev_rad)
    return math.sqrt(re_sin * re_sin + 2.0 * earth_radius_m * altitude_m + altitude_m * altitude_m) - re_sin


def one_way_delay_us(range_m: float) -> float:
    return (float(range_m) / C_LIGHT) * 1.0e6


def fspl_db(range_m: float, freq_hz: float) -> float:
    return 20.0 * math.log10(max(float(range_m), 1.0)) + 20.0 * math.log10(float(freq_hz)) - 147.55


def atmospheric_loss_db(elevation_deg: float) -> float:
    elev = max(float(elevation_deg), 5.0)
    return 0.05 / math.sin(math.radians(elev))


def lla_to_ecef(lat_deg: float, lon_deg: float, alt_m: float) -> np.ndarray:
    lat = math.radians(lat_deg)
    lon = math.radians(lon_deg)
    sin_lat, cos_lat = math.sin(lat), math.cos(lat)
    sin_lon, cos_lon = math.sin(lon), math.cos(lon)
    n_val = WGS84_A / math.sqrt(1.0 - WGS84_E2 * sin_lat * sin_lat)
    x = (n_val + alt_m) * cos_lat * cos_lon
    y = (n_val + alt_m) * cos_lat * sin_lon
    z = (n_val * (1.0 - WGS84_E2) + alt_m) * sin_lat
    return np.array([x, y, z], dtype=np.float64)


def enu_basis_ecef(lat_deg: float, lon_deg: float) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Vetores unitários (East, North, Up) em coordenadas ECEF no ponto do UE."""
    lat = math.radians(lat_deg)
    lon = math.radians(lon_deg)
    sin_lat, cos_lat = math.sin(lat), math.cos(lat)
    sin_lon, cos_lon = math.sin(lon), math.cos(lon)
    east = np.array([-sin_lon, cos_lon, 0.0], dtype=np.float64)
    north = np.array([-sin_lat * cos_lon, -sin_lat * sin_lon, cos_lat], dtype=np.float64)
    up = np.array([cos_lat * cos_lon, cos_lat * sin_lon, sin_lat], dtype=np.float64)
    return east, north, up


def sat_ecef_for_elevation(
    ue_lat_deg: float,
    ue_lon_deg: float,
    ue_alt_m: float,
    elevation_deg: float,
    altitude_m: float = 600000.0,
    earth_radius_m: float = EARTH_RADIUS_M,
    azimuth_deg: float = 0.0,
) -> tuple[np.ndarray, float]:
    """Retorna (pos_ecef_m, slant_range_m) com distância e elevação exatas no horizonte do UE."""
    ue_ecef = lla_to_ecef(ue_lat_deg, ue_lon_deg, ue_alt_m)
    east, north, up = enu_basis_ecef(ue_lat_deg, ue_lon_deg)
    d_m = slant_range_m(elevation_deg, altitude_m=altitude_m, earth_radius_m=earth_radius_m)
    el = math.radians(elevation_deg)
    az = math.radians(azimuth_deg)
    horiz = d_m * math.cos(el)
    rho = horiz * (math.sin(az) * east + math.cos(az) * north) + (d_m * math.sin(el)) * up
    return ue_ecef + rho, d_m


def build_elevation_sequence(elev_start: float, elev_end: float, elev_step: float) -> list[float]:
    """Gera sequência inclusiva de ângulos de elevação (crescente ou decrescente)."""
    step = abs(float(elev_step))
    if step <= 0.0:
        raise ValueError("--elev-step deve ser > 0")
    vals: list[float] = []
    if elev_start >= elev_end:
        cur = float(elev_start)
        while cur >= elev_end - 1e-6:
            vals.append(round(cur, 3))
            cur -= step
    else:
        cur = float(elev_start)
        while cur <= elev_end + 1e-6:
            vals.append(round(cur, 3))
            cur += step
    return vals


def build_telemetry_payload(
    seq: int,
    epoch_ms: int,
    ue_lat_deg: float,
    ue_lon_deg: float,
    ue_alt_m: float,
    elevation_deg: float,
    altitude_m: float,
    earth_radius_m: float,
    gnb_ws_endpoint: str,
    dl_freq_hz: float = DEFAULT_DL_FREQ_HZ,
    ul_freq_hz: float = DEFAULT_UL_FREQ_HZ,
    override_delay_us: float | None = None,
    override_pos_ecef: np.ndarray | None = None,
) -> dict[str, Any]:
    sat_pos, d_m = sat_ecef_for_elevation(
        ue_lat_deg, ue_lon_deg, ue_alt_m, elevation_deg,
        altitude_m=altitude_m, earth_radius_m=earth_radius_m,
    )
    ep_pos = override_pos_ecef if override_pos_ecef is not None else sat_pos
    delay_us = override_delay_us if override_delay_us is not None else one_way_delay_us(d_m)
    fspl = fspl_db(d_m, dl_freq_hz)
    atm = atmospheric_loss_db(elevation_deg)
    ts_utc = dt.datetime.fromtimestamp(epoch_ms / 1000.0, tz=dt.timezone.utc).strftime(
        "%Y-%m-%dT%H:%M:%S.%f"
    )[:-3] + "Z"

    return {
        "schema_version": "1.0",
        "seq": seq,
        "timestamp_utc": ts_utc,
        "epoch_ms": epoch_ms,
        "simulation_mode": "LEO-ELEVATION-SWEEP",
        "ue_position_lla": {
            "latitude_deg": ue_lat_deg,
            "longitude_deg": ue_lon_deg,
            "altitude_m": ue_alt_m,
        },
        "serving_satellite": {
            "sat_id": "LEO-SAT-01",
            "norad_id": 99001,
            "gnb_ws_endpoint": gnb_ws_endpoint,
            "ephemeris_ecef": {
                "pos_x_m": round(float(ep_pos[0]), 3),
                "pos_y_m": round(float(ep_pos[1]), 3),
                "pos_z_m": round(float(ep_pos[2]), 3),
                "vel_x_mps": 0.0,
                "vel_y_mps": 0.0,
                "vel_z_mps": 0.0,
            },
            "link_metrics": {
                "slant_range_m": round(d_m, 3),
                "elevation_deg": round(float(elevation_deg), 3),
                "radial_velocity_mps": 0.0,
                "one_way_delay_us": round(delay_us, 3),
                "doppler_shift_dl_hz": 0.0,
                "doppler_shift_ul_hz": 0.0,
                "fspl_dl_db": round(fspl, 3),
                "atmospheric_loss_db": round(atm, 3),
                "isl_delay_ms": 0.0,
                "channel_profile": "NTN-TDL-D",
            },
        },
        "neighbor_satellites": [],
        "sats": [
            {
                "id": "LEO-SAT-01",
                "index": 1,
                "pci": 1,
                "elev_deg": round(float(elevation_deg), 3),
                "range_km": round(d_m / 1000.0, 4),
                "delay_us": round(delay_us, 3),
                "doppler_dl_hz": 0.0,
                "doppler_ul_hz": 0.0,
                "fspl_dl_db": round(fspl, 3),
                "pos_ecef": [round(float(ep_pos[0]), 3), round(float(ep_pos[1]), 3), round(float(ep_pos[2]), 3)],
                "vel_ecef": [0.0, 0.0, 0.0],
                "visible": bool(elevation_deg >= 10.0),
            }
        ],
    }


def _atomic_write_json(path: Path, data: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(data, indent=2), encoding="utf-8")
    os.replace(tmp, path)


def main() -> int:
    signal.signal(signal.SIGINT, _handle_sig)
    signal.signal(signal.SIGTERM, _handle_sig)

    ap = argparse.ArgumentParser(
        description="Publicador de varredura de elevação LEO (10°–90°, 1 satélite, ntn.telemetry.v1)."
    )
    ap.add_argument("--endpoint", default="ipc:///tmp/ntn5g/orbital_telemetry.ipc")
    ap.add_argument("--elev-start", type=float, default=90.0)
    ap.add_argument("--elev-end", type=float, default=10.0)
    ap.add_argument("--elev-step", type=float, default=5.0)
    ap.add_argument("--dwell-s", type=float, default=8.0)
    ap.add_argument("--warmup-elev", type=float, default=60.0)
    ap.add_argument("--attach-signal", type=Path, default=None, help="Arquivo sinalizador de UE conectado")
    ap.add_argument("--attach-timeout-s", type=float, default=45.0)
    ap.add_argument("--interval-ms", type=int, default=100)
    ap.add_argument("--altitude-km", type=float, default=600.0)
    ap.add_argument("--ue-lat", type=float, default=DEFAULT_UE_LAT)
    ap.add_argument("--ue-lon", type=float, default=DEFAULT_UE_LON)
    ap.add_argument("--ue-alt", type=float, default=DEFAULT_UE_ALT)
    ap.add_argument("--gnb-ws", default="ws://10.99.0.11:8001")
    ap.add_argument("--schedule-out", type=Path, default=Path("/tmp/ntn5g/elevation_schedule.json"))
    ap.add_argument("--log-csv", type=Path, default=None)
    ap.add_argument("--done-signal", type=Path, default=None)
    ap.add_argument("--static-delay", action="store_true", help="Mantém delay/ephemeris no warmup_elev (isola path-loss)")
    ap.add_argument("--print-first", action="store_true")
    args = ap.parse_args()

    if zmq is None:
        print("ERRO: pacote pyzmq não disponível.", file=sys.stderr)
        return 1

    alt_m = args.altitude_km * 1000.0
    elevations = build_elevation_sequence(args.elev_start, args.elev_end, args.elev_step)
    warmup_pos, warmup_d_m = sat_ecef_for_elevation(
        args.ue_lat, args.ue_lon, args.ue_alt, args.warmup_elev, altitude_m=alt_m
    )
    warmup_delay_us = one_way_delay_us(warmup_d_m)

    ctx = zmq.Context()
    pub = ctx.socket(zmq.PUB)
    pub.setsockopt(zmq.LINGER, 0)
    pub.bind(args.endpoint)

    csv_file = None
    csv_writer = None
    if args.log_csv:
        args.log_csv.parent.mkdir(parents=True, exist_ok=True)
        csv_file = args.log_csv.open("w", encoding="utf-8", newline="")
        csv_writer = csv.writer(csv_file)
        csv_writer.writerow(
            [
                "seq", "epoch_ms", "phase", "elevation_deg", "slant_range_m",
                "one_way_delay_us", "fspl_dl_db", "atmospheric_loss_db",
            ]
        )

    dt_s = max(args.interval_ms, 10) / 1000.0
    topic = b"ntn.telemetry.v1"
    mono_to_epoch_offset = time.time() - time.monotonic()

    schedule: dict[str, Any] = {
        "ue_lla": {"latitude_deg": args.ue_lat, "longitude_deg": args.ue_lon, "altitude_m": args.ue_alt},
        "altitude_km": args.altitude_km,
        "earth_radius_km": EARTH_RADIUS_M / 1000.0,
        "warmup_elev_deg": args.warmup_elev,
        "elev_start_deg": args.elev_start,
        "elev_end_deg": args.elev_end,
        "elev_step_deg": args.elev_step,
        "dwell_s": args.dwell_s,
        "static_delay": bool(args.static_delay),
        "mono_to_epoch_offset_s": round(mono_to_epoch_offset, 6),
        "steps": [],
    }

    print(
        f"[ELEV-SWEEP] PUB bound on {args.endpoint} (warmup={args.warmup_elev}deg, "
        f"sweep={args.elev_start}->{args.elev_end}deg step={args.elev_step}deg, "
        f"points={len(elevations)}, dwell={args.dwell_s}s, static_delay={args.static_delay})",
        flush=True,
    )

    seq = 0
    t_wall0 = time.monotonic()

    def _publish(elev: float, phase: str) -> dict[str, Any]:
        nonlocal seq
        epoch_ms = int(time.time() * 1000)
        payload = build_telemetry_payload(
            seq=seq,
            epoch_ms=epoch_ms,
            ue_lat_deg=args.ue_lat,
            ue_lon_deg=args.ue_lon,
            ue_alt_m=args.ue_alt,
            elevation_deg=elev,
            altitude_m=alt_m,
            earth_radius_m=EARTH_RADIUS_M,
            gnb_ws_endpoint=args.gnb_ws,
            override_delay_us=warmup_delay_us if args.static_delay else None,
            override_pos_ecef=warmup_pos if args.static_delay else None,
        )
        pub.send_multipart([topic, json.dumps(payload).encode("utf-8")])
        lm = payload["serving_satellite"]["link_metrics"]
        if csv_writer:
            csv_writer.writerow(
                [
                    seq, epoch_ms, phase, lm["elevation_deg"], lm["slant_range_m"],
                    lm["one_way_delay_us"], lm["fspl_dl_db"], lm["atmospheric_loss_db"],
                ]
            )
            if seq % 10 == 0 and csv_file is not None:
                csv_file.flush()
        if seq == 0 and args.print_first:
            ep = payload["serving_satellite"]["ephemeris_ecef"]
            print(
                f"[INIT] elev={lm['elevation_deg']:.2f}deg range={lm['slant_range_m']/1000.0:.3f}km "
                f"delay_us={lm['one_way_delay_us']:.2f} doppler_dl=0.0Hz doppler_ul=0.0Hz "
                f"pos=({ep['pos_x_m']},{ep['pos_y_m']},{ep['pos_z_m']}) vel=(0.0,0.0,0.0)",
                flush=True,
            )
        seq += 1
        next_tick = t_wall0 + seq * dt_s
        sleep_s = next_tick - time.monotonic()
        if sleep_s > 0:
            time.sleep(sleep_s)
        return payload

    try:
        # 1) Warmup de attach em warmup_elev (padrão 60°)
        t_warm0 = time.monotonic()
        attached = False
        while running:
            _publish(args.warmup_elev, "warmup")
            if args.attach_signal is not None and args.attach_signal.exists():
                attached = True
                break
            if (time.monotonic() - t_warm0) >= args.attach_timeout_s:
                break

        print(
            f"[ELEV-SWEEP] Warmup encerrado em {time.monotonic() - t_warm0:.1f}s "
            f"(attached_signal={attached}); iniciando varredura de {len(elevations)} patamares.",
            flush=True,
        )

        # 2) Varredura de elevação (padrão 90° -> 10°)
        for idx, elev in enumerate(elevations):
            if not running:
                break
            t_step_start = time.time()
            t_step_mono = time.monotonic()
            d_m = slant_range_m(elev, altitude_m=alt_m)
            d_us = one_way_delay_us(d_m)
            f_db = fspl_db(d_m, DEFAULT_DL_FREQ_HZ)
            print(
                f"[ELEV-STEP {idx + 1:02d}/{len(elevations):02d}] elev={elev:5.1f}deg "
                f"range={d_m/1000.0:7.2f}km delay={d_us/1000.0:5.3f}ms fspl={f_db:.2f}dB dwell={args.dwell_s}s",
                flush=True,
            )
            while running and (time.monotonic() - t_step_mono) < args.dwell_s:
                _publish(elev, f"step_{elev:.1f}")
            t_step_end = time.time()
            schedule["steps"].append(
                {
                    "step_idx": idx,
                    "elevation_deg": elev,
                    "slant_range_km": round(d_m / 1000.0, 4),
                    "one_way_delay_us": round(d_us, 3),
                    "fspl_dl_db": round(f_db, 3),
                    "t_start": round(t_step_start, 6),
                    "t_end": round(t_step_end, 6),
                    "t_start_utc": dt.datetime.fromtimestamp(t_step_start, tz=dt.timezone.utc).isoformat(),
                    "t_end_utc": dt.datetime.fromtimestamp(t_step_end, tz=dt.timezone.utc).isoformat(),
                }
            )
            _atomic_write_json(args.schedule_out, schedule)

        print(f"[ELEV-SWEEP] Concluído ({len(schedule['steps'])} patamares). Schedule salvo em {args.schedule_out}", flush=True)
        if args.done_signal is not None:
            args.done_signal.parent.mkdir(parents=True, exist_ok=True)
            args.done_signal.write_text("done\n", encoding="utf-8")
    finally:
        if csv_file is not None:
            csv_file.close()
        pub.close()
        ctx.term()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
