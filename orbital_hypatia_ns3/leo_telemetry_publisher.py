#!/usr/bin/env python3
"""Publicador de telemetria orbital LEO (Subfase 3A/3B) — schema ntn.telemetry.v1.

Publica a cada 100 ms (10 Hz) em ZMQ PUB ipc:///tmp/ntn5g/orbital_telemetry.ipc:
  - Modo `--source analytic`: propaga passagem LEO circular inclinada (~600 km)
    sobre Ribeirão Preto-SP (-21.1775, -47.8103, 546.0 m) com elevação > 20°.
  - Modo `--source trace_csv`: lê traços exportados pelo Hypatia/ns-3 (Subfase 3B).

Todos os campos seguem estritamente a Seção 5 de ARCHITECTURE.md.
"""

from __future__ import annotations

import argparse
import csv
import datetime as dt
import json
import math
import signal
import sys
import time
from pathlib import Path

import numpy as np
import zmq

WGS84_A = 6378137.0
WGS84_F = 1.0 / 298.257223563
WGS84_E2 = WGS84_F * (2.0 - WGS84_F)
MU_EARTH = 3.986004418e14  # m^3/s^2
OMEGA_EARTH = 7.2921159e-5  # rad/s
C_LIGHT = 299792458.0  # m/s

DEFAULT_DL_FREQ_HZ = 2185.0e6
DEFAULT_UL_FREQ_HZ = 1995.0e6
DEFAULT_UE_LAT = -21.1775
DEFAULT_UE_LON = -47.8103
DEFAULT_UE_ALT = 546.0

running = True


def _handle_sig(_signum: int, _frame: object) -> None:
    global running
    running = False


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


def ecef_up_vector(lat_deg: float, lon_deg: float) -> np.ndarray:
    lat = math.radians(lat_deg)
    lon = math.radians(lon_deg)
    return np.array(
        [math.cos(lat) * math.cos(lon), math.cos(lat) * math.sin(lon), math.sin(lat)],
        dtype=np.float64,
    )


def build_circular_leo_pass(
    ue_lat_deg: float,
    ue_lon_deg: float,
    ue_alt_m: float,
    altitude_km: float = 600.0,
    inclination_deg: float = 53.0,
) -> tuple[np.ndarray, float, float, float, float]:
    """Constrói parâmetros de órbita circular inclinada passando no zênite do UE em t=0."""
    ue_ecef = lla_to_ecef(ue_lat_deg, ue_lon_deg, ue_alt_m)
    r_sat = WGS84_A + altitude_km * 1000.0
    n_mean = math.sqrt(MU_EARTH / (r_sat ** 3))

    # Escolhe plano orbital com inclinação >= |ue_lat| passando exatamente sobre o UE em t=0
    lat_r = math.radians(ue_lat_deg)
    lon_r = math.radians(ue_lon_deg)
    inc_r = math.radians(max(inclination_deg, abs(ue_lat_deg) + 5.0))

    # Argumento de latitude u0 tal que sin(u0) = sin(lat) / sin(inc)
    sin_u0 = max(-1.0, min(1.0, math.sin(lat_r) / math.sin(inc_r)))
    u0 = math.asin(sin_u0)
    # Ascensão reta / longitude do nó ascendente alinhada ao UE em t=0
    delta_lon = math.atan2(math.sin(u0) * math.cos(inc_r), math.cos(u0))
    raan = lon_r - delta_lon
    return ue_ecef, r_sat, n_mean, inc_r, raan, u0


def propagate_analytic_ecef(
    t_s: float, r_sat: float, n_mean: float, inc_r: float, raan: float, u0: float
) -> tuple[np.ndarray, np.ndarray]:
    """Posição e velocidade ECEF em t_s segundos (t=0 é o zênite sobre o UE)."""
    u = u0 + n_mean * t_s
    cos_u, sin_u = math.cos(u), math.sin(u)
    cos_i, sin_i = math.cos(inc_r), math.sin(inc_r)
    theta = raan - OMEGA_EARTH * t_s
    cos_o, sin_o = math.cos(theta), math.sin(theta)

    # Posição no referencial rotacionante (aprox. ECEF para janelas curtas <= 120 s)
    px = r_sat * (cos_o * cos_u - sin_o * sin_u * cos_i)
    py = r_sat * (sin_o * cos_u + cos_o * sin_u * cos_i)
    pz = r_sat * (sin_u * sin_i)

    # Velocidade ECI rotacionada - omega_E x r
    v_orb = r_sat * n_mean
    vx_eci = v_orb * (-cos_o * sin_u - sin_o * cos_u * cos_i)
    vy_eci = v_orb * (-sin_o * sin_u + cos_o * cos_u * cos_i)
    vz_eci = v_orb * (cos_u * sin_i)

    vx = vx_eci + OMEGA_EARTH * py
    vy = vy_eci - OMEGA_EARTH * px
    vz = vz_eci
    return np.array([px, py, pz], dtype=np.float64), np.array([vx, vy, vz], dtype=np.float64)


def fspl_db(slant_range_m: float, freq_hz: float) -> float:
    return 20.0 * math.log10(max(slant_range_m, 1.0)) + 20.0 * math.log10(freq_hz) - 147.55


def atmospheric_loss_db(elevation_deg: float) -> float:
    elev = max(elevation_deg, 5.0)
    return 0.04 / math.sin(math.radians(elev))


def build_payload(
    seq: int,
    ue_lat_deg: float,
    ue_lon_deg: float,
    ue_alt_m: float,
    ue_ecef: np.ndarray,
    ue_up: np.ndarray,
    sat_pos: np.ndarray,
    sat_vel: np.ndarray,
    dl_freq_hz: float,
    ul_freq_hz: float,
    gnb_ws_endpoint: str,
    epoch_ms: int,
) -> dict:
    rho = sat_pos - ue_ecef
    slant_range_m = float(np.linalg.norm(rho))
    rho_hat = rho / max(slant_range_m, 1.0)
    radial_vel_mps = float(np.dot(sat_vel, rho_hat))
    elev_rad = math.asin(max(-1.0, min(1.0, float(np.dot(rho_hat, ue_up)))))
    elevation_deg = math.degrees(elev_rad)
    one_way_delay_us = (slant_range_m / C_LIGHT) * 1.0e6
    doppler_dl_hz = -(radial_vel_mps / C_LIGHT) * dl_freq_hz
    doppler_ul_hz = -(radial_vel_mps / C_LIGHT) * ul_freq_hz

    ts_utc = dt.datetime.fromtimestamp(epoch_ms / 1000.0, tz=dt.timezone.utc).strftime(
        "%Y-%m-%dT%H:%M:%S.%f"
    )[:-3] + "Z"

    return {
        "schema_version": "1.0",
        "seq": seq,
        "timestamp_utc": ts_utc,
        "epoch_ms": epoch_ms,
        "simulation_mode": "LEO",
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
                "pos_x_m": round(float(sat_pos[0]), 3),
                "pos_y_m": round(float(sat_pos[1]), 3),
                "pos_z_m": round(float(sat_pos[2]), 3),
                "vel_x_mps": round(float(sat_vel[0]), 3),
                "vel_y_mps": round(float(sat_vel[1]), 3),
                "vel_z_mps": round(float(sat_vel[2]), 3),
            },
            "link_metrics": {
                "slant_range_m": round(slant_range_m, 3),
                "elevation_deg": round(elevation_deg, 3),
                "radial_velocity_mps": round(radial_vel_mps, 3),
                "one_way_delay_us": round(one_way_delay_us, 3),
                "doppler_shift_dl_hz": round(doppler_dl_hz, 3),
                "doppler_shift_ul_hz": round(doppler_ul_hz, 3),
                "fspl_dl_db": round(fspl_db(slant_range_m, dl_freq_hz), 3),
                "atmospheric_loss_db": round(atmospheric_loss_db(elevation_deg), 3),
                "channel_profile": "NTN-TDL-C",
            },
        },
        "neighbor_satellites": [],
    }


def load_trace_csv(path: Path) -> list[dict]:
    rows: list[dict] = []
    with path.open("r", encoding="utf-8", newline="") as f:
        reader = csv.DictReader(f)
        for row in reader:
            rows.append({k: float(v) for k, v in row.items()})
    return rows


def main() -> int:
    signal.signal(signal.SIGINT, _handle_sig)
    signal.signal(signal.SIGTERM, _handle_sig)

    ap = argparse.ArgumentParser(description="Publicador de telemetria orbital LEO (ntn.telemetry.v1)")
    ap.add_argument("--endpoint", default="ipc:///tmp/ntn5g/orbital_telemetry.ipc")
    ap.add_argument("--source", choices=["analytic", "trace_csv"], default="analytic")
    ap.add_argument("--trace-csv", type=Path, default=None, help="CSV de traço orbital (Subfase 3B / Hypatia)")
    ap.add_argument("--interval-ms", type=int, default=100, help="Período de publicação (ms)")
    ap.add_argument("--duration-s", type=float, default=90.0, help="Duração da passagem (s), 0 = loop")
    ap.add_argument("--t-start-s", type=float, default=-30.0, help="Instante inicial relativo ao zênite (s)")
    ap.add_argument("--altitude-km", type=float, default=600.0)
    ap.add_argument("--inclination-deg", type=float, default=53.0)
    ap.add_argument("--ue-lat", type=float, default=DEFAULT_UE_LAT)
    ap.add_argument("--ue-lon", type=float, default=DEFAULT_UE_LON)
    ap.add_argument("--ue-alt", type=float, default=DEFAULT_UE_ALT)
    ap.add_argument("--gnb-ws", default="ws://127.0.0.1:8001")
    ap.add_argument("--gnb2-ws", default="ws://10.99.0.12:8001")
    ap.add_argument("--gnb3-ws", default="ws://10.99.0.13:8001")
    ap.add_argument("--multi-sat", action="store_true", help="Publica LEO-SAT-01 (descendo) e LEO-SAT-02 (subindo)")
    ap.add_argument("--num-sats", type=int, default=0, help="Número de satélites (1, 2 ou 3; 0 = auto via --multi-sat)")
    ap.add_argument("--sat-sep-s", type=float, default=160.0, help="Separação orbital temporal entre satélites adjacentes (s)")
    ap.add_argument("--isl-state", type=Path, default=None, help="JSON atualizado pelo ns-3 (isl_delay_ms)")
    ap.add_argument("--log-csv", type=Path, default=None, help="Arquivo CSV opcional para salvar telemetria")
    ap.add_argument("--print-first", action="store_true", help="Imprime parâmetros iniciais para o validate_m3a.sh")
    args = ap.parse_args()

    num_sats = args.num_sats if args.num_sats > 0 else (2 if args.multi_sat else 1)
    if num_sats < 1 or num_sats > 3:
        print("ERRO: --num-sats deve ser 1, 2 ou 3", file=sys.stderr)
        return 2
    args.multi_sat = num_sats >= 2

    ue_ecef, r_sat, n_mean, inc_r, raan, u0 = build_circular_leo_pass(
        args.ue_lat, args.ue_lon, args.ue_alt, args.altitude_km, args.inclination_deg
    )
    ue_up = ecef_up_vector(args.ue_lat, args.ue_lon)

    trace_rows: list[dict] = []
    if args.source == "trace_csv":
        if not args.trace_csv or not args.trace_csv.exists():
            print("ERRO: --trace-csv inválido para --source trace_csv", file=sys.stderr)
            return 2
        trace_rows = load_trace_csv(args.trace_csv)
        if not trace_rows:
            print("ERRO: CSV de traço vazio", file=sys.stderr)
            return 2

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
        header = [
            "seq",
            "epoch_ms",
            "t_pass_s",
            "elevation_deg",
            "slant_range_m",
            "one_way_delay_us",
            "doppler_dl_hz",
            "doppler_ul_hz",
            "fspl_dl_db",
            "isl_delay_ms",
        ]
        if num_sats >= 2:
            header.extend(
                [
                    "sat2_elev_deg",
                    "sat2_range_m",
                    "sat2_doppler_dl_hz",
                    "sat2_doppler_ul_hz",
                    "sat2_fspl_dl_db",
                ]
            )
        if num_sats >= 3:
            header.extend(
                [
                    "sat3_elev_deg",
                    "sat3_range_m",
                    "sat3_doppler_dl_hz",
                    "sat3_doppler_ul_hz",
                    "sat3_fspl_dl_db",
                ]
            )
        csv_writer.writerow(header)

    print(
        f"[TELEMETRY] PUB bound on {args.endpoint} (source={args.source}, num_sats={num_sats}, "
        f"alt={args.altitude_km}km, interval={args.interval_ms}ms, t_start={args.t_start_s}s)",
        flush=True,
    )

    dt_s = args.interval_ms / 1000.0
    t_wall0 = time.monotonic()
    seq = 0
    topic = b"ntn.telemetry.v1"

    try:
        while running:
            t_elapsed = time.monotonic() - t_wall0
            if args.duration_s > 0 and t_elapsed > args.duration_s:
                break

            t_pass = args.t_start_s + t_elapsed
            if args.source == "analytic":
                sat_pos, sat_vel = propagate_analytic_ecef(t_pass, r_sat, n_mean, inc_r, raan, u0)
            else:
                row = trace_rows[min(seq, len(trace_rows) - 1)]
                sat_pos = np.array([row["pos_x_m"], row["pos_y_m"], row["pos_z_m"]], dtype=np.float64)
                sat_vel = np.array([row["vel_x_mps"], row["vel_y_mps"], row["vel_z_mps"]], dtype=np.float64)

            epoch_ms = int(time.time() * 1000)
            payload = build_payload(
                seq=seq,
                ue_lat_deg=args.ue_lat,
                ue_lon_deg=args.ue_lon,
                ue_alt_m=args.ue_alt,
                ue_ecef=ue_ecef,
                ue_up=ue_up,
                sat_pos=sat_pos,
                sat_vel=sat_vel,
                dl_freq_hz=DEFAULT_DL_FREQ_HZ,
                ul_freq_hz=DEFAULT_UL_FREQ_HZ,
                gnb_ws_endpoint=args.gnb_ws,
                epoch_ms=epoch_ms,
            )

            isl_delay_ms = 0.0
            if args.isl_state and args.isl_state.exists():
                try:
                    isl_delay_ms = float(json.loads(args.isl_state.read_text()).get("isl_delay_ms", 0.0))
                except (OSError, ValueError, json.JSONDecodeError):
                    pass
            payload["serving_satellite"]["link_metrics"]["isl_delay_ms"] = round(isl_delay_ms, 3)

            if num_sats >= 2 and args.source == "analytic":
                neighbors = []
                ws_list = [args.gnb2_ws, args.gnb3_ws]
                for nb_idx in range(1, num_sats):
                    sat_n_pos, sat_n_vel = propagate_analytic_ecef(
                        t_pass - nb_idx * args.sat_sep_s, r_sat, n_mean, inc_r, raan, u0
                    )
                    pn = build_payload(
                        seq=seq,
                        ue_lat_deg=args.ue_lat,
                        ue_lon_deg=args.ue_lon,
                        ue_alt_m=args.ue_alt,
                        ue_ecef=ue_ecef,
                        ue_up=ue_up,
                        sat_pos=sat_n_pos,
                        sat_vel=sat_n_vel,
                        dl_freq_hz=DEFAULT_DL_FREQ_HZ,
                        ul_freq_hz=DEFAULT_UL_FREQ_HZ,
                        gnb_ws_endpoint=ws_list[nb_idx - 1],
                        epoch_ms=epoch_ms,
                    )
                    sn = pn["serving_satellite"]
                    neighbors.append(
                        {
                            "sat_id": f"LEO-SAT-0{nb_idx + 1}",
                            "gnb_ws_endpoint": ws_list[nb_idx - 1],
                            "ephemeris_ecef": sn["ephemeris_ecef"],
                            "elevation_deg": sn["link_metrics"]["elevation_deg"],
                            "slant_range_m": sn["link_metrics"]["slant_range_m"],
                            "one_way_delay_us": sn["link_metrics"]["one_way_delay_us"],
                            "doppler_shift_dl_hz": sn["link_metrics"]["doppler_shift_dl_hz"],
                            "doppler_shift_ul_hz": sn["link_metrics"]["doppler_shift_ul_hz"],
                            "fspl_dl_db": sn["link_metrics"]["fspl_dl_db"],
                        }
                    )
                payload["neighbor_satellites"] = neighbors

            pub.send_multipart([topic, json.dumps(payload).encode("utf-8")])

            lm = payload["serving_satellite"]["link_metrics"]
            if csv_writer:
                row_out = [
                    seq,
                    epoch_ms,
                    f"{t_pass:.2f}",
                    lm["elevation_deg"],
                    lm["slant_range_m"],
                    lm["one_way_delay_us"],
                    lm["doppler_shift_dl_hz"],
                    lm["doppler_shift_ul_hz"],
                    lm["fspl_dl_db"],
                    lm["isl_delay_ms"],
                ]
                if num_sats >= 2:
                    nb = payload["neighbor_satellites"][0] if len(payload["neighbor_satellites"]) >= 1 else {}
                    row_out.extend(
                        [
                            nb.get("elevation_deg", 0.0),
                            nb.get("slant_range_m", 0.0),
                            nb.get("doppler_shift_dl_hz", 0.0),
                            nb.get("doppler_shift_ul_hz", 0.0),
                            nb.get("fspl_dl_db", 0.0),
                        ]
                    )
                if num_sats >= 3:
                    nb3 = payload["neighbor_satellites"][1] if len(payload["neighbor_satellites"]) >= 2 else {}
                    row_out.extend(
                        [
                            nb3.get("elevation_deg", 0.0),
                            nb3.get("slant_range_m", 0.0),
                            nb3.get("doppler_shift_dl_hz", 0.0),
                            nb3.get("doppler_shift_ul_hz", 0.0),
                            nb3.get("fspl_dl_db", 0.0),
                        ]
                    )
                csv_writer.writerow(row_out)
                if seq % 10 == 0:
                    csv_file.flush()

            if seq == 0 and args.print_first:
                ep = payload["serving_satellite"]["ephemeris_ecef"]
                print(
                    f"[INIT] elev={lm['elevation_deg']:.2f}deg range={lm['slant_range_m']/1000:.3f}km "
                    f"delay_us={lm['one_way_delay_us']:.2f} doppler_dl={lm['doppler_shift_dl_hz']:.1f}Hz "
                    f"doppler_ul={lm['doppler_shift_ul_hz']:.1f}Hz "
                    f"pos=({ep['pos_x_m']},{ep['pos_y_m']},{ep['pos_z_m']}) "
                    f"vel=({ep['vel_x_mps']},{ep['vel_y_mps']},{ep['vel_z_mps']})",
                    flush=True,
                )
                for idx_nb, nb in enumerate(payload["neighbor_satellites"], start=2):
                    epn = nb["ephemeris_ecef"]
                    print(
                        f"[INIT-SAT{idx_nb}] elev={nb['elevation_deg']:.2f}deg range={nb['slant_range_m']/1000:.3f}km "
                        f"delay_us={nb['one_way_delay_us']:.2f} doppler_dl={nb['doppler_shift_dl_hz']:.1f}Hz "
                        f"doppler_ul={nb['doppler_shift_ul_hz']:.1f}Hz "
                        f"pos=({epn['pos_x_m']},{epn['pos_y_m']},{epn['pos_z_m']}) "
                        f"vel=({epn['vel_x_mps']},{epn['vel_y_mps']},{epn['vel_z_mps']})",
                        flush=True,
                    )
            elif seq % 10 == 0:
                print(
                    f"[TEL #{seq:04d}] t={t_pass:+.1f}s elev={lm['elevation_deg']:.2f}deg "
                    f"range={lm['slant_range_m']/1000:.2f}km delay={lm['one_way_delay_us']/1000:.3f}ms "
                    f"doppler_dl={lm['doppler_shift_dl_hz']:+.1f}Hz fspl={lm['fspl_dl_db']:.2f}dB",
                    flush=True,
                )

            seq += 1
            next_tick = t_wall0 + seq * dt_s
            sleep_s = next_tick - time.monotonic()
            if sleep_s > 0:
                time.sleep(sleep_s)
    finally:
        if csv_file:
            csv_file.close()
        pub.close()
        ctx.term()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
