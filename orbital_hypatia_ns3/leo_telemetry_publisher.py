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
import random
import signal
import sys
import time
from pathlib import Path

import numpy as np
import zmq

# Tabelas normativas 3GPP TR 38.811 (banda S, ~2 GHz, grade 10°..90°).
_TR38811_ELEV = (10.0, 20.0, 30.0, 40.0, 50.0, 60.0, 70.0, 80.0, 90.0)
_TR38811_PLOS = {
    "dense-urban": (24.6, 38.6, 49.3, 61.3, 72.6, 80.5, 91.9, 96.8, 99.2),
    "urban": (24.6, 38.6, 49.3, 61.3, 72.6, 80.5, 91.9, 96.8, 99.2),
    "suburban": (78.2, 86.9, 91.9, 92.9, 93.5, 94.0, 94.9, 95.2, 99.8),
    "rural": (78.2, 86.9, 91.9, 92.9, 93.5, 94.0, 94.9, 95.2, 99.8),
}
_TR38811_SF_LOS = {
    "dense-urban": (3.5, 3.4, 2.9, 3.0, 3.1, 2.7, 2.5, 2.3, 1.2),
    "urban": (4.0, 4.0, 4.0, 4.0, 4.0, 4.0, 4.0, 4.0, 4.0),
    "suburban": (1.79, 1.14, 1.14, 0.92, 1.42, 1.56, 0.85, 0.72, 0.72),
    "rural": (1.79, 1.14, 1.14, 0.92, 1.42, 1.56, 0.85, 0.72, 0.72),
}
_TR38811_SF_NLOS = {
    "dense-urban": (15.5, 13.9, 12.4, 11.7, 10.6, 10.5, 10.1, 9.2, 9.2),
    "urban": (6.0, 6.0, 6.0, 6.0, 6.0, 6.0, 6.0, 6.0, 6.0),
    "suburban": (8.93, 9.08, 8.78, 10.25, 10.56, 10.74, 10.17, 11.52, 11.52),
    "rural": (8.93, 9.08, 8.78, 10.25, 10.56, 10.74, 10.17, 11.52, 11.52),
}
_TR38811_CL_NLOS = {
    "dense-urban": (34.3, 30.9, 29.0, 27.7, 26.8, 26.2, 25.8, 25.5, 25.5),
    "urban": (34.3, 30.9, 29.0, 27.7, 26.8, 26.2, 25.8, 25.5, 25.5),
    "suburban": (19.52, 18.17, 18.42, 18.28, 18.63, 20.48, 21.02, 21.02, 21.02),
    "rural": (19.52, 18.17, 18.42, 18.28, 18.63, 20.48, 21.02, 21.02, 21.02),
}


def _interp_tr38811(elev_deg: float, table: tuple[float, ...]) -> float:
    e = max(10.0, min(90.0, float(elev_deg)))
    if e <= 10.0:
        return table[0]
    if e >= 90.0:
        return table[-1]
    idx_f = (e - 10.0) / 10.0
    i0 = int(math.floor(idx_f))
    i1 = min(i0 + 1, len(table) - 1)
    a = idx_f - i0
    return table[i0] + a * (table[i1] - table[i0])


_TR38811_TAU_LOS_S = {
    "rural": 0.5,
    "suburban": 1.0,
    "urban": 2.0,
    "dense-urban": 3.0,
}


class _Tr38811MarkovTracker:
    """Cadeia de Markov 2 estados (LOS <-> NLOS) + Shadow Fading AR(1) espelho do C++."""

    def __init__(
        self,
        profile: str,
        los_mode: str,
        nlos_tdl: str,
        seed: int,
        los_warmup_s: float = 0.0,
    ) -> None:
        self.profile = profile if profile in _TR38811_PLOS else "rural"
        self.los_mode = los_mode
        self.nlos_tdl = nlos_tdl.upper()
        self.rng = random.Random(seed)
        self.los_warmup_s = max(float(los_warmup_s), 0.0)
        self.elapsed_s = 0.0
        self.initialized = False
        self.los_state = "LOS"
        self.sf_db = 0.0

    def step(self, dt_s: float, elev_deg: float) -> dict[str, object]:
        dt = max(float(dt_s), 0.0)
        p_los = _interp_tr38811(elev_deg, _TR38811_PLOS[self.profile]) * 0.01
        warmup_active = (
            self.los_warmup_s > 0.0
            and (self.elapsed_s + 1.0e-9) < self.los_warmup_s
            and self.los_mode != "nlos"
        )
        self.elapsed_s += dt
        if self.los_mode == "los" or warmup_active:
            self.los_state = "LOS"
        elif self.los_mode == "nlos":
            self.los_state = "NLOS"
        elif not self.initialized:
            self.los_state = "LOS" if self.rng.random() < p_los else "NLOS"
        else:
            tau_los = _TR38811_TAU_LOS_S.get(self.profile, 1.0)
            p_stay = math.exp(-dt / tau_los)
            if self.los_state == "LOS":
                if self.rng.random() < (1.0 - p_los) * (1.0 - p_stay):
                    self.los_state = "NLOS"
            else:
                if self.rng.random() < p_los * (1.0 - p_stay):
                    self.los_state = "LOS"

        sigma_sf = _interp_tr38811(
            elev_deg,
            _TR38811_SF_LOS[self.profile] if self.los_state == "LOS" else _TR38811_SF_NLOS[self.profile],
        )
        z = self.rng.gauss(0.0, 1.0)
        if not self.initialized:
            self.sf_db = sigma_sf * z
            self.initialized = True
        else:
            rho = math.exp(-dt / 2.0)
            self.sf_db = rho * self.sf_db + math.sqrt(max(0.0, 1.0 - rho * rho)) * sigma_sf * z
        self.sf_db = max(-15.0, min(15.0, self.sf_db))
        cl_db = _interp_tr38811(elev_deg, _TR38811_CL_NLOS[self.profile]) if self.los_state == "NLOS" else 0.0
        tdl_active = "NTN-TDL-D" if self.los_state == "LOS" else self.nlos_tdl
        return {
            "channel_profile": self.profile,
            "los_state": self.los_state,
            "p_los": round(p_los, 4),
            "shadow_fading_db": round(self.sf_db, 3),
            "clutter_loss_db": round(cl_db, 3),
            "tdl_active": tdl_active,
            "in_warmup": int(warmup_active),
        }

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


def run_topology_mode(args: argparse.Namespace) -> int:
    """Modo Marco 7: propaga N satélites a partir de topology.json (Walker ou TLE/SGP4)."""
    ran_dir = Path(__file__).resolve().parent.parent / "ran"
    if str(ran_dir) not in sys.path:
        sys.path.insert(0, str(ran_dir))
    import constellation_gen as cg  # type: ignore

    topo_path: Path = args.topology
    if not topo_path.exists():
        print(f"ERRO: topology.json não encontrado: {topo_path}", file=sys.stderr)
        return 2
    topo = json.loads(topo_path.read_text(encoding="utf-8"))
    sats_cfg = topo.get("satellites", [])
    if not sats_cfg:
        print("ERRO: topology.json sem satélites.", file=sys.stderr)
        return 2

    ue_lla = topo.get("ue_position_lla", {})
    ue_lat = float(ue_lla.get("latitude_deg", args.ue_lat))
    ue_lon = float(ue_lla.get("longitude_deg", args.ue_lon))
    ue_alt = float(ue_lla.get("altitude_m", args.ue_alt))
    ue_ecef = lla_to_ecef(ue_lat, ue_lon, ue_alt)
    ue_up = ecef_up_vector(ue_lat, ue_lon)

    ues_cfg: list[dict] = []
    if args.ues is not None:
        ues_path: Path = args.ues
        if not ues_path.exists():
            print(f"ERRO: ues.json não encontrado: {ues_path}", file=sys.stderr)
            return 2
        ues_doc = json.loads(ues_path.read_text(encoding="utf-8"))
        for raw_u in ues_doc.get("ues", []):
            u_lat = float(raw_u["lat"])
            u_lon = float(raw_u["lon"])
            u_alt = float(raw_u["alt_m"])
            if isinstance(raw_u.get("ecef_m"), (list, tuple)) and len(raw_u["ecef_m"]) == 3:
                u_ecef = np.array([float(raw_u["ecef_m"][0]), float(raw_u["ecef_m"][1]), float(raw_u["ecef_m"][2])], dtype=np.float64)
            else:
                u_ecef = lla_to_ecef(u_lat, u_lon, u_alt)
            ues_cfg.append(
                {
                    "ue_idx": int(raw_u["ue_idx"]),
                    "lat": u_lat,
                    "lon": u_lon,
                    "alt_m": u_alt,
                    "ecef": u_ecef,
                    "up": ecef_up_vector(u_lat, u_lon),
                }
            )
        if ues_cfg:
            ue_lat = ues_cfg[0]["lat"]
            ue_lon = ues_cfg[0]["lon"]
            ue_alt = ues_cfg[0]["alt_m"]
            ue_ecef = ues_cfg[0]["ecef"]
            ue_up = ues_cfg[0]["up"]

    min_elev_deg = float(args.min_elev_deg if args.min_elev_deg is not None else topo.get("min_elev_deg", 10.0))
    isl_links = topo.get("isl_links", [])
    feeder_cfg = topo.get("feeder_link", {})
    feeder_sat_idx = int(feeder_cfg.get("sat_index", sats_cfg[-1]["index"]))
    gw_pos_ecef_cfg = feeder_cfg.get("gw_position_ecef")
    gw_pos_lla_cfg = feeder_cfg.get("gw_position_lla")
    if isinstance(gw_pos_ecef_cfg, (list, tuple)) and len(gw_pos_ecef_cfg) == 3:
        gw_ecef = np.array([float(gw_pos_ecef_cfg[0]), float(gw_pos_ecef_cfg[1]), float(gw_pos_ecef_cfg[2])], dtype=np.float64)
    elif isinstance(gw_pos_lla_cfg, dict):
        gw_ecef = lla_to_ecef(
            float(gw_pos_lla_cfg.get("latitude_deg", ue_lat)),
            float(gw_pos_lla_cfg.get("longitude_deg", ue_lon)),
            float(gw_pos_lla_cfg.get("altitude_m", 0.0)),
        )
    else:
        gw_ecef = ue_ecef
    topo_epoch_str = str(topo.get("epoch_utc", "")).replace("Z", "+00:00")
    base_epoch = (
        dt.datetime.fromisoformat(topo_epoch_str).astimezone(dt.timezone.utc)
        if topo_epoch_str
        else dt.datetime.now(dt.timezone.utc)
    )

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
            "seq", "epoch_ms", "t_pass_s", "elevation_deg", "slant_range_m",
            "one_way_delay_us", "doppler_dl_hz", "doppler_ul_hz", "fspl_dl_db", "isl_delay_ms",
            "channel_profile", "los_state", "p_los", "shadow_fading_db", "clutter_loss_db", "tdl_active",
            "in_warmup", "serving_elev_deg",
        ]
        for s_cfg in sats_cfg:
            i = int(s_cfg["index"])
            header.extend([f"sat{i}_elev_deg", f"sat{i}_range_m", f"sat{i}_doppler_dl_hz", f"sat{i}_visible"])
        csv_writer.writerow(header)

    ue_csv_files: dict[int, object] = {}
    ue_csv_writers: dict[int, csv.writer] = {}
    if args.ue_log_csv_dir and ues_cfg:
        args.ue_log_csv_dir.mkdir(parents=True, exist_ok=True)
        for u_entry in ues_cfg:
            uidx = u_entry["ue_idx"]
            uf = (args.ue_log_csv_dir / f"m8_tel_ue{uidx}.csv").open("w", encoding="utf-8", newline="")
            uw = csv.writer(uf)
            u_header = ["seq", "epoch_ms", "t_pass_s", "isl_delay_ms"]
            for s_cfg in sats_cfg:
                i = int(s_cfg["index"])
                u_header.extend(
                    [
                        f"sat{i}_elev_deg",
                        f"sat{i}_range_m",
                        f"sat{i}_delay_us",
                        f"sat{i}_doppler_dl_hz",
                        f"sat{i}_doppler_ul_hz",
                        f"sat{i}_fspl_dl_db",
                        f"sat{i}_visible",
                    ]
                )
            uw.writerow(u_header)
            ue_csv_files[uidx] = uf
            ue_csv_writers[uidx] = uw

    print(
        f"[TELEMETRY-M7] PUB bound on {args.endpoint} (topology={topo_path}, num_sats={len(sats_cfg)}, "
        f"num_ues={len(ues_cfg) if ues_cfg else 1}, mode={topo.get('mode', '?')}, "
        f"min_elev={min_elev_deg}deg, interval={args.interval_ms}ms)",
        flush=True,
    )

    dt_s = args.interval_ms / 1000.0
    t_wall0 = time.monotonic()
    seq = 0
    topic = b"ntn.telemetry.v1"
    tr_tracker = _Tr38811MarkovTracker(
        args.channel_profile, args.los_mode, args.nlos_tdl, args.channel_seed,
        los_warmup_s=args.los_warmup_s,
    )

    try:
        while running:
            t_elapsed = time.monotonic() - t_wall0
            if args.duration_s > 0 and t_elapsed > args.duration_s:
                break

            epoch_ms = int(time.time() * 1000)
            ts_utc = dt.datetime.fromtimestamp(epoch_ms / 1000.0, tz=dt.timezone.utc).strftime(
                "%Y-%m-%dT%H:%M:%S.%f"
            )[:-3] + "Z"
            ts_prop = base_epoch + dt.timedelta(seconds=t_elapsed)

            pos_map: dict[int, np.ndarray] = {}
            vel_map: dict[int, np.ndarray] = {}
            sats_out: list[dict] = []
            neighbors_legacy: list[dict] = []
            serving_legacy: dict | None = None

            for s_cfg in sats_cfg:
                idx = int(s_cfg["index"])
                orb = s_cfg["orbit"]
                if orb["type"] == "tle_sgp4":
                    pos, vel = cg.propagate_tle_ecef(orb["line1"], orb["line2"], ts_prop)
                else:
                    pos, vel = propagate_walker_ecef_compat(t_elapsed, orb)
                pos_map[idx] = pos
                vel_map[idx] = vel
                lm = cg.compute_link_metrics(pos, vel, ue_ecef, ue_up, DEFAULT_DL_FREQ_HZ, DEFAULT_UL_FREQ_HZ)
                visible = bool(lm["elevation_deg"] >= min_elev_deg)
                sat_entry = {
                    "id": s_cfg["sat_id"],
                    "index": idx,
                    "pci": int(s_cfg["pci"]),
                    "elev_deg": round(lm["elevation_deg"], 3),
                    "range_km": round(lm["slant_range_m"] / 1000.0, 4),
                    "delay_us": round(lm["one_way_delay_us"], 3),
                    "doppler_dl_hz": round(lm["doppler_dl_hz"], 3),
                    "doppler_ul_hz": round(lm["doppler_ul_hz"], 3),
                    "fspl_dl_db": round(lm["fspl_dl_db"], 3),
                    "pos_ecef": [round(float(pos[0]), 3), round(float(pos[1]), 3), round(float(pos[2]), 3)],
                    "vel_ecef": [round(float(vel[0]), 3), round(float(vel[1]), 3), round(float(vel[2]), 3)],
                    "visible": visible,
                }
                sats_out.append(sat_entry)

                ep_dict = {
                    "pos_x_m": sat_entry["pos_ecef"][0],
                    "pos_y_m": sat_entry["pos_ecef"][1],
                    "pos_z_m": sat_entry["pos_ecef"][2],
                    "vel_x_mps": sat_entry["vel_ecef"][0],
                    "vel_y_mps": sat_entry["vel_ecef"][1],
                    "vel_z_mps": sat_entry["vel_ecef"][2],
                }
                if idx == 1:
                    serving_legacy = {
                        "sat_id": s_cfg["sat_id"],
                        "norad_id": 99000 + idx,
                        "gnb_ws_endpoint": s_cfg["ws_url"],
                        "ephemeris_ecef": ep_dict,
                        "link_metrics": {
                            "slant_range_m": round(lm["slant_range_m"], 3),
                            "elevation_deg": sat_entry["elev_deg"],
                            "radial_velocity_mps": round(float(np.dot(vel, (pos - ue_ecef) / max(lm["slant_range_m"], 1.0))), 3),
                            "one_way_delay_us": sat_entry["delay_us"],
                            "doppler_shift_dl_hz": sat_entry["doppler_dl_hz"],
                            "doppler_shift_ul_hz": sat_entry["doppler_ul_hz"],
                            "fspl_dl_db": sat_entry["fspl_dl_db"],
                            "atmospheric_loss_db": round(lm["atmospheric_loss_db"], 3),
                            "channel_profile": "NTN-TDL-D",
                        },
                    }
                else:
                    neighbors_legacy.append(
                        {
                            "sat_id": s_cfg["sat_id"],
                            "gnb_ws_endpoint": s_cfg["ws_url"],
                            "ephemeris_ecef": ep_dict,
                            "elevation_deg": sat_entry["elev_deg"],
                            "slant_range_m": round(lm["slant_range_m"], 3),
                            "one_way_delay_us": sat_entry["delay_us"],
                            "doppler_shift_dl_hz": sat_entry["doppler_dl_hz"],
                            "doppler_shift_ul_hz": sat_entry["doppler_ul_hz"],
                            "fspl_dl_db": sat_entry["fspl_dl_db"],
                        }
                    )

            # Calcula delays 3D reais para cada link ISL e grava JSON atômico para o ns-3.43
            link_delays = []
            for lk in isl_links:
                u, v = int(lk["u"]), int(lk["v"])
                dist_m = float(np.linalg.norm(pos_map[u] - pos_map[v]))
                d_ms = max(1.0, (dist_m / C_LIGHT) * 1.0e3)
                link_delays.append(
                    {"u": u, "v": v, "distance_km": round(dist_m / 1000.0, 3), "delay_ms": round(d_ms, 3)}
                )
            feeder_dist_m = float(np.linalg.norm(pos_map[feeder_sat_idx] - gw_ecef))
            feeder_ms = max(1.5, (feeder_dist_m / C_LIGHT) * 1.0e3)

            if args.isl_delays_out:
                tmp_d = args.isl_delays_out.with_suffix(".tmp")
                tmp_d.write_text(
                    json.dumps(
                        {
                            "tick": seq,
                            "epoch_ms": epoch_ms,
                            "feeder_sat_index": feeder_sat_idx,
                            "feeder_ms": round(feeder_ms, 3),
                            "links": link_delays,
                        }
                    ),
                    encoding="utf-8",
                )
                tmp_d.replace(args.isl_delays_out)

            isl_delay_ms = feeder_ms + (sum(x["delay_ms"] for x in link_delays) / max(len(link_delays), 1))
            if args.isl_state and args.isl_state.exists():
                try:
                    isl_delay_ms = float(json.loads(args.isl_state.read_text()).get("isl_delay_ms", isl_delay_ms))
                except (OSError, ValueError, json.JSONDecodeError):
                    pass

            visible_elevs = [float(st["elev_deg"]) for st in sats_out if st["visible"]]
            serving_elev_deg = max(visible_elevs) if visible_elevs else (
                float(serving_legacy["link_metrics"]["elevation_deg"]) if serving_legacy is not None else 90.0
            )
            tr_state = tr_tracker.step(dt_s, serving_elev_deg)
            if serving_legacy is not None:
                serving_legacy["link_metrics"]["isl_delay_ms"] = round(isl_delay_ms, 3)
                serving_legacy["link_metrics"].update(tr_state)

            ues_out: list[dict] = []
            if ues_cfg:
                for u_entry in ues_cfg:
                    u_sats: list[dict] = []
                    for s_cfg in sats_cfg:
                        idx = int(s_cfg["index"])
                        lm_u = cg.compute_link_metrics(
                            pos_map[idx], vel_map[idx], u_entry["ecef"], u_entry["up"],
                            DEFAULT_DL_FREQ_HZ, DEFAULT_UL_FREQ_HZ,
                        )
                        u_sats.append(
                            {
                                "id": s_cfg["sat_id"],
                                "index": idx,
                                "pci": int(s_cfg["pci"]),
                                "elev_deg": round(lm_u["elevation_deg"], 3),
                                "range_km": round(lm_u["slant_range_m"] / 1000.0, 4),
                                "delay_us": round(lm_u["one_way_delay_us"], 3),
                                "doppler_dl_hz": round(lm_u["doppler_dl_hz"], 3),
                                "doppler_ul_hz": round(lm_u["doppler_ul_hz"], 3),
                                "fspl_dl_db": round(lm_u["fspl_dl_db"], 3),
                                "visible": bool(lm_u["elevation_deg"] >= min_elev_deg),
                            }
                        )
                    ues_out.append(
                        {
                            "ue_idx": u_entry["ue_idx"],
                            "lat": u_entry["lat"],
                            "lon": u_entry["lon"],
                            "alt_m": u_entry["alt_m"],
                            "sats": u_sats,
                        }
                    )

            payload = {
                "schema_version": "1.0",
                "seq": seq,
                "timestamp_utc": ts_utc,
                "epoch_ms": epoch_ms,
                "simulation_mode": "LEO-CONSTELLATION",
                "ue_position_lla": {"latitude_deg": ue_lat, "longitude_deg": ue_lon, "altitude_m": ue_alt},
                "serving_satellite": serving_legacy,
                "neighbor_satellites": neighbors_legacy,
                "sats": sats_out,
            }
            if ues_out:
                payload["ues"] = ues_out
            pub.send_multipart([topic, json.dumps(payload).encode("utf-8")])

            if ue_csv_writers and ues_out:
                for u_out in ues_out:
                    uidx = int(u_out["ue_idx"])
                    uw = ue_csv_writers.get(uidx)
                    if uw is None:
                        continue
                    urow = [seq, epoch_ms, f"{t_elapsed:.2f}", round(isl_delay_ms, 3)]
                    for st in u_out["sats"]:
                        urow.extend(
                            [
                                st["elev_deg"],
                                round(st["range_km"] * 1000.0, 3),
                                st["delay_us"],
                                st["doppler_dl_hz"],
                                st["doppler_ul_hz"],
                                st["fspl_dl_db"],
                                int(st["visible"]),
                            ]
                        )
                    uw.writerow(urow)
                    if seq % 10 == 0:
                        ue_csv_files[uidx].flush()  # type: ignore[attr-defined]

            if csv_writer and serving_legacy is not None:
                lm0 = serving_legacy["link_metrics"]
                row = [
                    seq, epoch_ms, f"{t_elapsed:.2f}",
                    lm0["elevation_deg"], lm0["slant_range_m"], lm0["one_way_delay_us"],
                    lm0["doppler_shift_dl_hz"], lm0["doppler_shift_ul_hz"], lm0["fspl_dl_db"], lm0["isl_delay_ms"],
                    lm0.get("channel_profile", args.channel_profile),
                    lm0.get("los_state", "LOS"),
                    lm0.get("p_los", 1.0),
                    lm0.get("shadow_fading_db", 0.0),
                    lm0.get("clutter_loss_db", 0.0),
                    lm0.get("tdl_active", "NTN-TDL-D"),
                    lm0.get("in_warmup", 0),
                    round(serving_elev_deg, 3),
                ]
                for st in sats_out:
                    row.extend([st["elev_deg"], round(st["range_km"] * 1000.0, 3), st["doppler_dl_hz"], int(st["visible"])])
                csv_writer.writerow(row)
                if seq % 10 == 0:
                    csv_file.flush()

            if seq == 0 and args.print_first:
                for st in sats_out:
                    tag = "[INIT]" if st["index"] == 1 else f"[INIT-SAT{st['index']}]"
                    print(
                        f"{tag} id={st['id']} elev={st['elev_deg']:.2f}deg range={st['range_km']:.3f}km "
                        f"delay_us={st['delay_us']:.2f} doppler_dl={st['doppler_dl_hz']:.1f}Hz "
                        f"doppler_ul={st['doppler_ul_hz']:.1f}Hz vis={int(st['visible'])} "
                        f"pos=({st['pos_ecef'][0]},{st['pos_ecef'][1]},{st['pos_ecef'][2]}) "
                        f"vel=({st['vel_ecef'][0]},{st['vel_ecef'][1]},{st['vel_ecef'][2]})",
                        flush=True,
                    )
                for u_out in ues_out:
                    st0 = u_out["sats"][0]
                    print(
                        f"[INIT-UE{u_out['ue_idx']}] sat1_elev={st0['elev_deg']:.3f}deg "
                        f"sat1_range_km={st0['range_km']:.4f}km sat1_delay_us={st0['delay_us']:.3f} "
                        f"sat1_doppler_dl={st0['doppler_dl_hz']:.1f}Hz sat1_doppler_ul={st0['doppler_ul_hz']:.1f}Hz",
                        flush=True,
                    )
            elif seq % 10 == 0:
                s0 = sats_out[0]
                vis_str = ",".join(f"S{st['index']}:{st['elev_deg']:.1f}°({'V' if st['visible'] else 'R'})" for st in sats_out)
                if ues_out:
                    ue_dop_str = " ".join(f"ue{u_out['ue_idx']}_dop={u_out['sats'][0]['doppler_dl_hz']:+.1f}Hz" for u_out in ues_out)
                    print(
                        f"[TEL-M8 #{seq:04d}] t=+{t_elapsed:.1f}s sat1_elev={s0['elev_deg']:.2f}deg "
                        f"doppler_dl={s0['doppler_dl_hz']:+.1f}Hz {ue_dop_str} {vis_str} feeder={feeder_ms:.2f}ms",
                        flush=True,
                    )
                else:
                    print(
                        f"[TEL-M7 #{seq:04d}] t=+{t_elapsed:.1f}s sat1_elev={s0['elev_deg']:.2f}deg "
                        f"doppler_dl={s0['doppler_dl_hz']:+.1f}Hz {vis_str} feeder={feeder_ms:.2f}ms",
                        flush=True,
                    )

            seq += 1
            sleep_s = (t_wall0 + seq * dt_s) - time.monotonic()
            if sleep_s > 0:
                time.sleep(sleep_s)
    finally:
        for uf in ue_csv_files.values():
            uf.close()  # type: ignore[attr-defined]
        if csv_file:
            csv_file.close()
        pub.close()
        ctx.term()
    return 0


def propagate_walker_ecef_compat(t_s: float, orb: dict) -> tuple[np.ndarray, np.ndarray]:
    return propagate_analytic_ecef(
        t_s,
        float(orb["r_sat_m"]),
        float(orb["n_mean_rad_s"]),
        float(orb["inc_rad"]),
        float(orb["raan_rad"]),
        float(orb["u_start_rad"]),
    )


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
    ap.add_argument("--topology", type=Path, default=None, help="topology.json N-sat (Marco 7 Walker/TLE)")
    ap.add_argument("--ues", type=Path, default=None, help="ues.json Multi-UE 3D (Marco 8)")
    ap.add_argument("--ue-log-csv-dir", type=Path, default=None, help="Diretório para salvar m8_tel_ue{i}.csv por UE")
    ap.add_argument("--isl-delays-out", type=Path, default=None, help="JSON atualizado a 10 Hz com delays 3D reais dos ISLs")
    ap.add_argument("--min-elev-deg", type=float, default=None, help="Sobrescreve min_elev_deg da topology.json")
    ap.add_argument("--channel-profile", choices=["rural", "suburban", "urban", "dense-urban"], default="rural")
    ap.add_argument("--channel-seed", type=int, default=20903)
    ap.add_argument("--los-mode", choices=["auto", "los", "nlos"], default="auto")
    ap.add_argument("--los-warmup-s", type=float, default=18.0, help="Janela inicial forçada em LOS para attach (s)")
    ap.add_argument("--nlos-tdl", choices=["ntn-tdl-a", "ntn-tdl-c"], default="ntn-tdl-a")
    ap.add_argument("--log-csv", type=Path, default=None, help="Arquivo CSV opcional para salvar telemetria")
    ap.add_argument("--print-first", action="store_true", help="Imprime parâmetros iniciais para scripts de validação")
    args = ap.parse_args()

    if args.topology is not None:
        return run_topology_mode(args)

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
    tr_tracker = _Tr38811MarkovTracker(
        args.channel_profile, args.los_mode, args.nlos_tdl, args.channel_seed,
        los_warmup_s=args.los_warmup_s,
    )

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
