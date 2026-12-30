#!/usr/bin/env python3
"""Gerador de constelação LEO parametrizável N-sat (Marco 7) — modos Walker-Delta e TLE/SGP4.

Emite em `--out-dir` (padrão `configs/generated/`):
  - `topology.json`: grafo ISL, endereçamento L2/L3, VXLAN VNI, peers XnAP, parâmetros orbitais/TLE,
    perfil 3GPP TR 38.821 / TR 38.811 / Rel-19 (NR_NTN_Ph3 regenerativo) e flag `in_ue_window`.
  - `gnb_sat{i}.yml`: configuração OCUDU gNB para cada satélite 1..N com parâmetros validados
    (`n256`, 5 MHz, 15 kHz SCS, 7.68 Msps, `prach_config_index: 27`, `tx_gain: -12`,
    `ta_common: 0`, `si_period: 64`, `ntn_ul_sync_validity_dur: 5`).
  - `ho_plan.json`: sequência esperada de satélites visíveis e janelas aproximadas de transição
    para consumo pelo `ran/ho_trigger.py --ho-plan`.
"""

from __future__ import annotations

import argparse
import datetime as dt
import json
import math
import sys
from pathlib import Path
from typing import Any

import numpy as np

# Constantes WGS-84 e astrofísica
WGS84_A = 6378137.0
WGS84_F = 1.0 / 298.257223563
WGS84_E2 = WGS84_F * (2.0 - WGS84_F)
MU_EARTH = 3.986004418e14  # m^3/s^2
OMEGA_EARTH = 7.2921159e-5  # rad/s
C_LIGHT = 299792458.0  # m/s
J2_EARTH = 1.08262668e-3
MIN_ISL_LOS_ALT_M = 100_000.0  # R_earth + 100 km de margem atmosférica/geométrica

DEFAULT_DL_FREQ_HZ = 2185.0e6
DEFAULT_UL_FREQ_HZ = 1995.0e6
DEFAULT_UE_LAT = -21.1775
DEFAULT_UE_LON = -47.8103
DEFAULT_UE_ALT = 546.0
DEFAULT_IPC_DIR = "/tmp/ntn5g"

try:
    from sgp4.api import Satrec, jday  # type: ignore

    HAS_SGP4 = True
except ImportError:
    HAS_SGP4 = False


def lla_to_ecef(lat_deg: float, lon_deg: float, alt_m: float) -> np.ndarray:
    lat = math.radians(lat_deg)
    lon = math.radians(lon_deg)
    sin_lat, cos_lat = math.sin(lat), math.cos(lat)
    sin_lon, cos_lon = math.sin(lon), math.cos(lon)
    n_val = WGS84_A / math.sqrt(1.0 - WGS84_E2 * sin_lat * sin_lat)
    return np.array(
        [
            (n_val + alt_m) * cos_lat * cos_lon,
            (n_val + alt_m) * cos_lat * sin_lon,
            (n_val * (1.0 - WGS84_E2) + alt_m) * sin_lat,
        ],
        dtype=np.float64,
    )


def ecef_up_vector(lat_deg: float, lon_deg: float) -> np.ndarray:
    lat = math.radians(lat_deg)
    lon = math.radians(lon_deg)
    return np.array(
        [math.cos(lat) * math.cos(lon), math.cos(lat) * math.sin(lon), math.sin(lat)],
        dtype=np.float64,
    )


def ecef_to_lla(pos_ecef: np.ndarray) -> tuple[float, float, float]:
    """Converte posição ECEF (m) em (lat_deg, lon_deg, alt_m) via método de Bowring/WGS-84."""
    x, y, z = float(pos_ecef[0]), float(pos_ecef[1]), float(pos_ecef[2])
    lon = math.atan2(y, x)
    p = math.hypot(x, y)
    b = WGS84_A * (1.0 - WGS84_F)
    ep2 = (WGS84_A * WGS84_A - b * b) / (b * b)
    if p < 1e-6:
        lat = math.copysign(math.pi / 2.0, z)
        alt = abs(z) - b
        return math.degrees(lat), math.degrees(lon), alt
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
    return math.degrees(lat), math.degrees(lon), alt


def utc_to_jd(ts: dt.datetime) -> tuple[float, float]:
    """Converte datetime UTC em (jd, fr) julianos."""
    ts = ts.astimezone(dt.timezone.utc)
    if HAS_SGP4:
        return jday(
            ts.year, ts.month, ts.day, ts.hour, ts.minute, ts.second + ts.microsecond * 1e-6
        )
    y, m = ts.year, ts.month
    if m <= 2:
        y -= 1
        m += 12
    a = y // 100
    b = 2 - a + a // 4
    jd_day = int(365.25 * (y + 4716)) + int(30.6001 * (m + 1)) + ts.day + b - 1524.5
    fr = (ts.hour * 3600.0 + ts.minute * 60.0 + ts.second + ts.microsecond * 1e-6) / 86400.0
    return jd_day, fr


def gmst_rad_from_jd(jd_ut1: float) -> float:
    """Greenwich Mean Sidereal Time (IAU 1982) em radianos."""
    t_ut1 = (jd_ut1 - 2451545.0) / 36525.0
    gmst_sec = (
        67310.54841
        + (876600.0 * 3600.0 + 8640184.812866) * t_ut1
        + 0.093104 * (t_ut1 ** 2)
        - 6.2e-6 * (t_ut1 ** 3)
    )
    return math.radians((gmst_sec / 240.0) % 360.0)


def teme_to_ecef(r_teme_m: np.ndarray, v_teme_mps: np.ndarray, jd_ut1: float) -> tuple[np.ndarray, np.ndarray]:
    """Rotaciona estado TEME -> ECEF via GMST com correção de velocidade -omega_E x r."""
    theta = gmst_rad_from_jd(jd_ut1)
    c, s = math.cos(theta), math.sin(theta)
    rx = c * r_teme_m[0] + s * r_teme_m[1]
    ry = -s * r_teme_m[0] + c * r_teme_m[1]
    rz = r_teme_m[2]
    r_ecef = np.array([rx, ry, rz], dtype=np.float64)

    vx_rot = c * v_teme_mps[0] + s * v_teme_mps[1]
    vy_rot = -s * v_teme_mps[0] + c * v_teme_mps[1]
    vz_rot = v_teme_mps[2]
    # v_ecef = R_z(theta)*v_teme - omega_E x r_ecef = (vx_rot + w*ry, vy_rot - w*rx, vz_rot)
    v_ecef = np.array([vx_rot + OMEGA_EARTH * ry, vy_rot - OMEGA_EARTH * rx, vz_rot], dtype=np.float64)
    return r_ecef, v_ecef


def parse_tle_epoch_utc(line1: str) -> dt.datetime:
    epoch_yr_2d = int(line1[18:20])
    year = 2000 + epoch_yr_2d if epoch_yr_2d < 57 else 1900 + epoch_yr_2d
    day_of_year = float(line1[20:32])
    whole_day = int(day_of_year)
    frac_day = day_of_year - whole_day
    return dt.datetime(year, 1, 1, tzinfo=dt.timezone.utc) + dt.timedelta(
        days=whole_day - 1, seconds=frac_day * 86400.0
    )


def tle_line_checksum_ok(line: str) -> bool:
    if len(line) < 69:
        return False
    total = 0
    for ch in line[:68]:
        if ch.isdigit():
            total += int(ch)
        elif ch == "-":
            total += 1
    return (total % 10) == int(line[68])


def parse_tle_file(path: Path) -> list[dict[str, str]]:
    """Lê TLE de 3 linhas (nome + L1 + L2) ou 2 linhas (L1 + L2)."""
    raw_lines = [ln.strip() for ln in path.read_text(encoding="utf-8").splitlines() if ln.strip() and not ln.strip().startswith("#")]
    sats: list[dict[str, str]] = []
    idx = 0
    while idx < len(raw_lines):
        ln = raw_lines[idx]
        if ln.startswith("1 ") and idx + 1 < len(raw_lines) and raw_lines[idx + 1].startswith("2 "):
            l1, l2 = ln, raw_lines[idx + 1]
            name = f"SAT-{l1[2:7].strip()}"
            idx += 2
        elif idx + 2 < len(raw_lines) and raw_lines[idx + 1].startswith("1 ") and raw_lines[idx + 2].startswith("2 "):
            name, l1, l2 = ln, raw_lines[idx + 1], raw_lines[idx + 2]
            idx += 3
        else:
            idx += 1
            continue
        if not tle_line_checksum_ok(l1) or not tle_line_checksum_ok(l2):
            raise ValueError(f"Checksum TLE inválido para '{name}':\n  {l1}\n  {l2}")
        sats.append({"name": name, "line1": l1, "line2": l2})
    if not sats:
        raise ValueError(f"Nenhum satélite TLE válido encontrado em {path}")
    return sats


def _keplerian_j2_fallback_teme(line1: str, line2: str, dt_s: float) -> tuple[np.ndarray, np.ndarray]:
    """Fallback Kepleriano + secular J2 (usado apenas se python3-sgp4 não estiver instalado)."""
    inc = math.radians(float(line2[8:16]))
    raan0 = math.radians(float(line2[17:25]))
    ecc = float("0." + line2[26:33].strip())
    argp0 = math.radians(float(line2[34:42]))
    ma0 = math.radians(float(line2[43:51]))
    n_rev_day = float(line2[52:63])
    n = n_rev_day * 2.0 * math.pi / 86400.0
    a = (MU_EARTH / (n * n)) ** (1.0 / 3.0)

    # Taxas seculares J2
    p_latus = a * (1.0 - ecc * ecc)
    j2_fac = -1.5 * J2_EARTH * ((WGS84_A / p_latus) ** 2) * n
    raan_dot = j2_fac * math.cos(inc)
    argp_dot = -0.5 * j2_fac * (5.0 * math.cos(inc) ** 2 - 1.0)

    raan = raan0 + raan_dot * dt_s
    argp = argp0 + argp_dot * dt_s
    ma = (ma0 + n * dt_s) % (2.0 * math.pi)

    # Resolve equação de Kepler E - e sin(E) = M
    ea = ma
    for _ in range(8):
        ea = ea - (ea - ecc * math.sin(ea) - ma) / (1.0 - ecc * math.cos(ea))

    cos_e, sin_e = math.cos(ea), math.sin(ea)
    r_orb = a * (1.0 - ecc * cos_e)
    nu = math.atan2(math.sqrt(max(0.0, 1.0 - ecc * ecc)) * sin_e, cos_e - ecc)
    u = argp + nu

    # Velocidade perifocal -> TEME
    r_pqw = np.array([a * (cos_e - ecc), a * math.sqrt(max(0.0, 1.0 - ecc * ecc)) * sin_e, 0.0])
    v_fac = math.sqrt(MU_EARTH * a) / max(r_orb, 1.0)
    v_pqw = np.array([-v_fac * sin_e, v_fac * math.sqrt(max(0.0, 1.0 - ecc * ecc)) * cos_e, 0.0])

    co, so = math.cos(raan), math.sin(raan)
    cw, sw = math.cos(argp), math.sin(argp)
    ci, si = math.cos(inc), math.sin(inc)
    rot = np.array(
        [
            [co * cw - so * sw * ci, -co * sw - so * cw * ci, so * si],
            [so * cw + co * sw * ci, -so * sw + co * cw * ci, -co * si],
            [sw * si, cw * si, ci],
        ],
        dtype=np.float64,
    )
    _ = u
    return rot @ r_pqw, rot @ v_pqw


def propagate_tle_ecef(line1: str, line2: str, ts_utc: dt.datetime) -> tuple[np.ndarray, np.ndarray]:
    jd, fr = utc_to_jd(ts_utc)
    if HAS_SGP4:
        sat = Satrec.twoline2rv(line1, line2)
        err, r_km, v_kms = sat.sgp4(jd, fr)
        if err != 0:
            raise RuntimeError(f"SGP4 erro {err} ao propagar {line1[:12]}")
        r_teme_m = np.array(r_km, dtype=np.float64) * 1000.0
        v_teme_mps = np.array(v_kms, dtype=np.float64) * 1000.0
    else:
        ep = parse_tle_epoch_utc(line1)
        dt_s = (ts_utc - ep).total_seconds()
        r_teme_m, v_teme_mps = _keplerian_j2_fallback_teme(line1, line2, dt_s)
    return teme_to_ecef(r_teme_m, v_teme_mps, jd + fr)


def build_walker_plane0_params(
    ue_lat_deg: float, ue_lon_deg: float, altitude_km: float, inclination_deg: float
) -> tuple[float, float, float, float, float]:
    """Calcula parâmetros circulares para o plano orbital 0 cruzar o zênite do UE em t=0."""
    r_sat = WGS84_A + altitude_km * 1000.0
    n_mean = math.sqrt(MU_EARTH / (r_sat ** 3))
    lat_r = math.radians(ue_lat_deg)
    lon_r = math.radians(ue_lon_deg)
    inc_r = math.radians(max(inclination_deg, abs(ue_lat_deg) + 5.0))
    sin_u0 = max(-1.0, min(1.0, math.sin(lat_r) / math.sin(inc_r)))
    u0 = math.asin(sin_u0)
    delta_lon = math.atan2(math.sin(u0) * math.cos(inc_r), math.cos(u0))
    raan0 = lon_r - delta_lon
    return r_sat, n_mean, inc_r, raan0, u0


def propagate_walker_ecef(
    t_s: float, r_sat: float, n_mean: float, inc_r: float, raan_r: float, u_start_r: float
) -> tuple[np.ndarray, np.ndarray]:
    """Propaga satélite Walker-Delta circular em referencial rotacionante (aprox. ECEF)."""
    u = u_start_r + n_mean * t_s
    cu, su = math.cos(u), math.sin(u)
    ci, si = math.cos(inc_r), math.sin(inc_r)
    theta = raan_r - OMEGA_EARTH * t_s
    co, so = math.cos(theta), math.sin(theta)

    px = r_sat * (co * cu - so * su * ci)
    py = r_sat * (so * cu + co * su * ci)
    pz = r_sat * (su * si)

    v_orb = r_sat * n_mean
    vx_eci = v_orb * (-co * su - so * cu * ci)
    vy_eci = v_orb * (-so * su + co * cu * ci)
    vz_eci = v_orb * (cu * si)

    return (
        np.array([px, py, pz], dtype=np.float64),
        np.array([vx_eci + OMEGA_EARTH * py, vy_eci - OMEGA_EARTH * px, vz_eci], dtype=np.float64),
    )


def compute_link_metrics(
    sat_pos: np.ndarray,
    sat_vel: np.ndarray,
    ue_ecef: np.ndarray,
    ue_up: np.ndarray,
    dl_freq_hz: float = DEFAULT_DL_FREQ_HZ,
    ul_freq_hz: float = DEFAULT_UL_FREQ_HZ,
) -> dict[str, float]:
    rho = sat_pos - ue_ecef
    slant_range_m = float(np.linalg.norm(rho))
    rho_hat = rho / max(slant_range_m, 1.0)
    radial_vel_mps = float(np.dot(sat_vel, rho_hat))
    elev_deg = math.degrees(math.asin(max(-1.0, min(1.0, float(np.dot(rho_hat, ue_up))))))
    delay_us = (slant_range_m / C_LIGHT) * 1.0e6
    doppler_dl_hz = -(radial_vel_mps / C_LIGHT) * dl_freq_hz
    doppler_ul_hz = -(radial_vel_mps / C_LIGHT) * ul_freq_hz
    fspl = 20.0 * math.log10(max(slant_range_m, 1.0)) + 20.0 * math.log10(dl_freq_hz) - 147.55
    atm = 0.04 / math.sin(math.radians(max(elev_deg, 5.0)))
    return {
        "elevation_deg": elev_deg,
        "slant_range_m": slant_range_m,
        "one_way_delay_us": delay_us,
        "doppler_dl_hz": doppler_dl_hz,
        "doppler_ul_hz": doppler_ul_hz,
        "fspl_dl_db": fspl,
        "atmospheric_loss_db": atm,
    }


def tr38821_metadata(altitude_km: float, validity_dur_s: int = 40) -> dict[str, Any]:
    """Parâmetros de referência 3GPP TR 38.821 / TR 38.811 / Rel-19 (NR_NTN_Ph3)."""
    is_leo1200 = altitude_km >= 900.0
    band_profile = "LEO-1200" if is_leo1200 else "LEO-600"
    return {
        "standard": "3GPP Rel-19 (NR_NTN_Ph3) / TR 38.821 / TR 38.811",
        "architecture": "regenerative_gnb_onboard",
        "orbit_profile": band_profile,
        "altitude_km": altitude_km,
        "target_elevation_deg": 30.0,
        "ntn_ul_sync_validity_dur": validity_dur_s,
        "band": "n256",
        "dl_freq_mhz": 2185.0,
        "ul_freq_mhz": 1995.0,
        "bandwidth_mhz": 5,
        "scs_khz": 15,
        "sample_rate_msps": 7.68,
        "satellite_payload_set1": {
            "eirp_density_dbw_mhz": 34.0,
            "tx_rx_antenna": "Bessel circular aperture",
            "g_over_t_db_k": 1.1 if not is_leo1200 else -1.5,
        },
        "satellite_payload_set2": {
            "eirp_density_dbw_mhz": 28.0,
            "tx_rx_antenna": "Bessel circular aperture",
            "g_over_t_db_k": -4.9 if not is_leo1200 else -7.5,
        },
        "ue_handheld": {
            "tx_power_dbm": 23.0,
            "antenna_gain_dbi": 0.0,
            "noise_figure_db": 7.0,
            "polarization_loss_db": 3.0,
        },
    }


# Grade RF normativa banda n256 (15 kHz SCS, dl_arfcn=437000 = 2185 MHz DL / 1995 MHz UL)
# Auditada contra ocudu/lib/ran/band_helper.cpp (get_ssb_coreset0_freq_location) e OAI nr-ue.c.
WIDEBAND_N256_TABLE: dict[int, dict[str, Any]] = {
    5: {
        "bandwidth_mhz": 5,
        "n_rb": 25,
        "srate_mhz": 7.68,
        "srate_hz": 7_680_000.0,
        "dl_arfcn": 437000,
        "dl_freq_hz": 2_185_000_000,
        "ul_offset_hz": -190_000_000,
        "point_a_hz": 2_182_750_000,
        "gscn": 5464,
        "ssb_arfcn": 437090,
        "ssb_freq_hz": 2_185_450_000,
        "offset_to_point_a": 5,
        "k_ssb": 0,
        "oai_ssb": 60,
        "coreset0_index": None,
    },
    10: {
        "bandwidth_mhz": 10,
        "n_rb": 52,
        "srate_mhz": 15.36,
        "srate_hz": 15_360_000.0,
        "dl_arfcn": 437000,
        "dl_freq_hz": 2_185_000_000,
        "ul_offset_hz": -190_000_000,
        "point_a_hz": 2_180_320_000,
        "gscn": 5458,
        "ssb_arfcn": 436610,
        "ssb_freq_hz": 2_183_050_000,
        "offset_to_point_a": 5,
        "k_ssb": 2,
        "oai_ssb": 62,
        "coreset0_index": 2,
    },
    20: {
        "bandwidth_mhz": 20,
        "n_rb": 106,
        "srate_mhz": 30.72,
        "srate_hz": 30_720_000.0,
        "dl_arfcn": 437000,
        "dl_freq_hz": 2_185_000_000,
        "ul_offset_hz": -190_000_000,
        "point_a_hz": 2_175_460_000,
        "gscn": 5446,
        "ssb_arfcn": 435650,
        "ssb_freq_hz": 2_178_250_000,
        "offset_to_point_a": 5,
        "k_ssb": 6,
        "oai_ssb": 66,
        "coreset0_index": 2,
    },
}


def get_wideband_n256_params(bandwidth_mhz: int) -> dict[str, Any]:
    if bandwidth_mhz not in WIDEBAND_N256_TABLE:
        raise ValueError(f"--bandwidth-mhz inválido ({bandwidth_mhz}); escolha 5, 10 ou 20")
    return dict(WIDEBAND_N256_TABLE[bandwidth_mhz])


def render_ocudu_yaml(
    sat: dict[str, Any],
    all_sats_by_idx: dict[int, dict[str, Any]],
    epoch_utc_str: str,
    ipc_dir: str,
    validity_dur: int = 40,
    log_prefix: str = "gnb_m7_sat",
    si_window_length: int = 5,
    sib2_period: int = 16,
    bandwidth_mhz: int = 5,
) -> str:
    """Renderiza gnb_sat{i}.yml preservando todos os parâmetros validados de M5/M6 (+ wideband M10)."""
    wb = get_wideband_n256_params(bandwidth_mhz)
    srate_sci = f"{wb['srate_hz']/1e6:.2f}e6"
    srate_mhz = f"{wb['srate_mhz']:.2f}"
    dl_arfcn = wb["dl_arfcn"]
    ssb_arfcn = wb["ssb_arfcn"]
    cset0_line = f"      coreset0_index: {wb['coreset0_index']}\n" if wb["coreset0_index"] is not None else ""
    idx = sat["index"]
    pci = sat["pci"]
    gnb_id = sat["gnb_id"]
    nci_hex = f"0x{sat['nci']:x}"
    ip = sat["ip"]
    mgmt_ip = sat["mgmt_ip"]
    ep = sat["init_ephemeris_ecef"]

    xnap_peers = sat["xnap_peers"]
    peer_conns = "\n".join(
        f"          - peer_addrs:\n              - {all_sats_by_idx[p]['ip']}"
        for p in xnap_peers
    )
    if not peer_conns:
        peer_conns = "          []"

    # Mantém em mobility.cells apenas vizinhos com visada na janela do UE (evita medir relay inalcançável).
    vis_peers = [p for p in xnap_peers if all_sats_by_idx[p].get("in_ue_window", True)]
    if vis_peers:
        ncells_ref = "\n".join(
            f"          - nr_cell_id: 0x{all_sats_by_idx[p]['nci']:x}\n            report_configs: [2]"
            for p in vis_peers
        )
        ncells_block_header = f"        ncells:\n{ncells_ref}\n"
    else:
        ncells_block_header = ""
    ncells_defs = []
    for p in vis_peers:
        nb = all_sats_by_idx[p]
        lat = round(DEFAULT_UE_LAT + 0.05 * (nb["index"] - 1), 4)
        lon = round(DEFAULT_UE_LON + 0.05 * (nb["index"] - 1), 4)
        ncells_defs.append(
            f"""      - nr_cell_id: 0x{nb['nci']:x}
        gnb_id_bit_length: 22
        pci: {nb['pci']}
        plmn: "00101"
        tac: 7
        band: 256
        ssb_arfcn: {ssb_arfcn}
        ssb_scs: 15
        ssb_period: 10
        ssb_offset: 0
        ssb_duration: 5
        ntn:
          satellite_idx: 0
          reference_location:
            latitude: {lat}
            longitude: {lon}
          polarization:
            dl: lhcp
            ul: rhcp"""
        )
    ncells_block = ("\n".join(ncells_defs) + "\n") if ncells_defs else ""

    return f"""# Marco 7 — OCUDU gNB {idx} ({sat['sat_id']}, {ip}/24, PCI={pci}, gnb_id={gnb_id}, nci={nci_hex})
# Gerado automaticamente por ran/constellation_gen.py | in_ue_window={str(sat['in_ue_window']).lower()}
gnb_id: {gnb_id}

cu_cp:
  amf:
    addrs: 10.53.1.2
    port: 38412
    bind_addrs: {ip}
    supported_tracking_areas:
      - tac: 7
        plmn_list:
          - plmn: "00101"
            tai_slice_support_list:
              - sst: 1
  xnap:
    gateways:
      - bind_addrs:
          - {ip}
        connections:
{peer_conns}
  f1ap:
    ref_time_reporting:
      enabled: true
      event_type: periodic
      periodicity_rf: 128
  mobility:
    trigger_handover_from_measurements: true
    ntn_update_period_ms: 1000
    cells:
      - nr_cell_id: {nci_hex}
        periodic_report_cfg_id: 1
{ncells_block_header}{ncells_block}    report_configs:
      - report_cfg_id: 1
        report_type: periodical
        report_interval_ms: 1024
      - report_cfg_id: 2
        report_type: event_triggered
        event_triggered_report_type: a3
        meas_trigger_quantity: rsrp
        meas_trigger_quantity_offset_db: 3
        hysteresis_db: 0
        time_to_trigger_ms: 100
        report_interval_ms: 1024
  inactivity_timer: 7200
  request_pdu_session_timeout: 15
  rrc:
    rrc_procedure_guard_time_ms: 12800

cu_up:
  ngu:
    socket:
      - bind_addr: {ip}

ru_sdr:
  device_driver: zmq
  device_args: tx_port=ipc://{ipc_dir}/sat{idx}_dl_in.ipc,rx_port=ipc://{ipc_dir}/sat{idx}_ul_out.ipc,base_srate={srate_sci}
  clock: default
  sync: default
  srate: {srate_mhz}
  tx_gain: -12
  rx_gain: 0

ntn:
  satellites:
    - satellite_idx: 0
      epoch_timestamp: "{epoch_utc_str}"
      propagator_type: rk4
      ephemeris_info_ecef:
        pos_x: {round(ep['pos_x_m'], 3)}
        pos_y: {round(ep['pos_y_m'], 3)}
        pos_z: {round(ep['pos_z_m'], 3)}
        vel_x: {round(ep['vel_x_mps'], 3)}
        vel_y: {round(ep['vel_y_mps'], 3)}
        vel_z: {round(ep['vel_z_mps'], 3)}
      ta_info:
        ta_common: 0
        ta_common_drift: 0
        ta_common_drift_variant: 0

cell_cfg:
  pci: {pci}
  dl_arfcn: {dl_arfcn}
  band: 256
  channel_bandwidth_MHz: {bandwidth_mhz}
  common_scs: 15
  plmn: "00101"
  tac: 7
  nof_antennas_dl: 1
  nof_antennas_ul: 1
  ntn:
    satellite_idx: 0
    cell_specific_koffset: 30
    ntn_ul_sync_validity_dur: {validity_dur}
    use_state_vector: true
  sib:
    si_window_length: {si_window_length}
    si_sched_info:
      - si_period: {sib2_period}
        sib_mapping: 2
      - si_period: 64
        sib_mapping: 19
        si_window_position: 2
    sib2:
  ssb:
    ssb_period: 10
  prach:
    prach_config_index: 27
    max_msg3_harq_retx: 0
    zero_correlation_zone: 0
  pdcch:
    common:
{cset0_line}      ss1_n_candidates: [0, 0, 3, 0, 0]
    dedicated:
      ss2_n_candidates: [0, 0, 3, 0, 0]
  pdsch:
    mcs_table: qam256
    nof_harqs: 32
    max_nof_harq_retxs: 4
    harq_feedback_disabled: false
  pusch:
    mcs_table: qam256
    nof_harqs: 32
    max_nof_harq_retxs: 4
    harq_mode_b: false
  pucch:
    sr_period_ms: 80
    resource_set_size: 7
    nof_cell_res_set_configs: 1
    f1_nof_cyclic_shifts: 1
    f1_enable_occ: true
    nof_cell_sr_res: 7
    nof_cell_csi_res: 7
  csi:
    csi_rs_period: 80

log:
  filename: {ipc_dir}/{log_prefix}{idx}.log
  all_level: warning
  radio_level: info
  phy_level: info
  rrc_level: info
  xnap_level: info
  ngap_level: info
  cu_level: info
  ntn_level: debug

metrics:
  autostart_stdout_metrics: true
  enable_json: false

pcap:
  mac_enable: false
  ngap_enable: false

remote_control:
  enabled: true
  bind_addr: {mgmt_ip}
  port: 8001
"""


def isl_segment_min_altitude_m(p1: np.ndarray, p2: np.ndarray) -> float:
    """Menor altitude do segmento 3D [p1, p2] em relação à superfície esférica WGS84_A (m)."""
    d = p2 - p1
    l2 = float(np.dot(d, d))
    if l2 < 1e-9:
        return float(np.linalg.norm(p1)) - WGS84_A
    t = max(0.0, min(1.0, -float(np.dot(p1, d)) / l2))
    closest = p1 + t * d
    return float(np.linalg.norm(closest)) - WGS84_A


def build_isl_graph(sats: list[dict[str, Any]], init_pos_map: dict[int, np.ndarray]) -> list[dict[str, Any]]:
    """Constrói grafo ISL conectado (intra-plano + inter-plano) com linha de visada livre (> R_earth + 100 km)."""
    edges_seen: set[tuple[int, int]] = set()
    isl_links: list[dict[str, Any]] = []
    adj: dict[int, set[int]] = {int(s["index"]): set() for s in sats}

    def add_edge(u: int, v: int, link_type: str) -> bool:
        if u == v:
            return False
        a, b = (u, v) if u < v else (v, u)
        if (a, b) in edges_seen:
            return True
        min_alt_m = isl_segment_min_altitude_m(init_pos_map[a], init_pos_map[b])
        if min_alt_m <= MIN_ISL_LOS_ALT_M:
            return False
        edges_seen.add((a, b))
        adj[a].add(b)
        adj[b].add(a)
        dist_m = float(np.linalg.norm(init_pos_map[a] - init_pos_map[b]))
        delay_ms = max(1.0, (dist_m / C_LIGHT) * 1.0e3)
        isl_links.append(
            {
                "edge_id": len(isl_links) + 1,
                "u": a,
                "v": b,
                "type": link_type,
                "init_distance_km": round(dist_m / 1000.0, 3),
                "init_delay_ms": round(delay_ms, 3),
                "min_los_alt_km": round(min_alt_m / 1000.0, 1),
                "subnet": f"10.60.{len(isl_links) + 1}.0/30",
            }
        )
        return True

    planes: dict[int, list[dict[str, Any]]] = {}
    for s in sats:
        planes.setdefault(int(s["plane"]), []).append(s)
    plane_ids = sorted(planes.keys())

    # Intra-plano: cadeia entre satélites do mesmo plano (LOS livre)
    for p_id in plane_ids:
        members = sorted(planes[p_id], key=lambda x: x["slot_in_plane"])
        for i in range(len(members) - 1):
            add_edge(members[i]["index"], members[i + 1]["index"], "intra_plane")

    # Inter-plano: cross-links entre planos adjacentes priorizando pares padrão com LOS livre
    for k in range(len(plane_ids) - 1):
        p_a = sorted(planes[plane_ids[k]], key=lambda x: x["slot_in_plane"])
        p_b = sorted(planes[plane_ids[k + 1]], key=lambda x: x["slot_in_plane"])
        added_any = False
        if add_edge(p_a[-1]["index"], p_b[0]["index"], "inter_plane"):
            added_any = True
        if len(p_a) >= 2 and len(p_b) >= 2 and add_edge(p_a[0]["index"], p_b[0]["index"], "inter_plane"):
            added_any = True
        if not added_any:
            candidates: list[tuple[float, float, int, int]] = []
            for sa in p_a:
                for sb in p_b:
                    ia, ib = int(sa["index"]), int(sb["index"])
                    alt_m = isl_segment_min_altitude_m(init_pos_map[ia], init_pos_map[ib])
                    if alt_m > MIN_ISL_LOS_ALT_M:
                        dist_m = float(np.linalg.norm(init_pos_map[ia] - init_pos_map[ib]))
                        candidates.append((dist_m, -alt_m, ia, ib))
            if candidates:
                candidates.sort()
                _, _, ia, ib = candidates[0]
                add_edge(ia, ib, "inter_plane")

    # Garante conectividade total usando somente arestas com LOS desobstruída.
    all_nodes = [int(s["index"]) for s in sats]
    while len(all_nodes) >= 2:
        visited: set[int] = set()
        stack = [all_nodes[0]]
        while stack:
            cur = stack.pop()
            if cur in visited:
                continue
            visited.add(cur)
            stack.extend(adj[cur] - visited)
        if len(visited) == len(all_nodes):
            break
        remaining = [n for n in all_nodes if n not in visited]
        best_pair: tuple[float, int, int] | None = None
        for u in visited:
            for v in remaining:
                alt_m = isl_segment_min_altitude_m(init_pos_map[u], init_pos_map[v])
                if alt_m > MIN_ISL_LOS_ALT_M:
                    dist_m = float(np.linalg.norm(init_pos_map[u] - init_pos_map[v]))
                    if best_pair is None or dist_m < best_pair[0]:
                        best_pair = (dist_m, u, v)
        if best_pair is None:
            raise RuntimeError(
                f"Não foi possível conectar o grafo ISL com LOS livre (> R_earth + {MIN_ISL_LOS_ALT_M/1000:.0f} km); "
                f"componentes desconectados: {sorted(visited)} vs {sorted(remaining)}"
            )
        add_edge(best_pair[1], best_pair[2], "inter_plane")

    return isl_links


def make_sat_base_entry(idx: int, sat_id: str, plane: int, slot_in_plane: int, ipc_dir: str) -> dict[str, Any]:
    gnb_id = 410 + idx
    subnet_octet = 10 * idx
    return {
        "index": idx,
        "sat_id": sat_id,
        "pci": idx,
        "gnb_id": gnb_id,
        "gnb_id_lsb": gnb_id & 0xFF,
        "nci": gnb_id << 14,
        "plane": plane,
        "slot_in_plane": slot_in_plane,
        "subnet_octet": subnet_octet,
        "ip": f"10.53.{subnet_octet}.1",
        "gw_ip": f"10.53.{subnet_octet}.254",
        "underlay_ip": f"172.30.0.{10 + idx}",
        "mgmt_ip": f"10.99.0.{10 + idx}",
        "ws_url": f"ws://10.99.0.{10 + idx}:8001",
        "vni": 100 + idx,
        "tap_dev": f"tap-sat-{idx}",
        "dl_ipc": f"ipc://{ipc_dir}/sat{idx}_dl_in.ipc",
        "ul_ipc": f"ipc://{ipc_dir}/sat{idx}_ul_out.ipc",
    }


def generate_walker_sats(args: argparse.Namespace, ue_ecef: np.ndarray, ue_up: np.ndarray) -> tuple[list[dict[str, Any]], dict[int, np.ndarray]]:
    n_sats = args.num_sats
    if n_sats < 1 or n_sats > 24:
        raise ValueError(f"--num-sats deve estar em 1..24 (recebido {n_sats})")
    planes = args.planes if args.planes > 0 else (2 if n_sats >= 4 else 1)
    planes = min(planes, n_sats)

    r_sat, n_mean, inc_r, raan0, u0 = build_walker_plane0_params(
        args.ue_lat, args.ue_lon, args.altitude_km, args.inclination_deg
    )

    # Para P >= 2, reserva 3 satélites no plano 0 se N >= 5 (cadeia visível 1->2->3)
    # e o restante em planos deslocados em RAAN (+110°) fora da visada inicial do UE (relays ISL).
    if planes == 1:
        counts = [n_sats]
    elif planes == 2 and n_sats >= 4:
        p0_count = min(3, n_sats - 1)
        counts = [p0_count, n_sats - p0_count]
    else:
        base, rem = divmod(n_sats, planes)
        counts = [base + (1 if p < rem else 0) for p in range(planes)]

    sats: list[dict[str, Any]] = []
    init_pos_map: dict[int, np.ndarray] = {}
    sample_ts = np.arange(0.0, args.window_s + 0.1, 1.0)
    idx = 1

    for p in range(planes):
        if p == 0:
            raan_r = raan0
        else:
            # Planos adjacentes realistas (+22° RAAN por plano) garantindo relays fora da visada do UE
            # (elev entre -25° e -5°) com linha de visada ISL livre acima de R_earth + 100 km.
            raan_offset_deg = 22.0 * p
            raan_r = raan0 + math.radians(raan_offset_deg)

        for k in range(counts[p]):
            if p == 0:
                t_off_s = k * args.sat_sep_s
                u_start = u0 + n_mean * (args.t_start_s - t_off_s)
            else:
                phase_deg = 16.0 + k * 16.0 + args.f_phase * (p - 1) * 4.0
                u_start = u0 + math.radians(phase_deg)

            pos0, vel0 = propagate_walker_ecef(0.0, r_sat, n_mean, inc_r, raan_r, u_start)
            init_pos_map[idx] = pos0

            max_elev = -90.0
            vis_start: float | None = None
            vis_end: float | None = None
            for t in sample_ts:
                pt, vt = propagate_walker_ecef(float(t), r_sat, n_mean, inc_r, raan_r, u_start)
                lm = compute_link_metrics(pt, vt, ue_ecef, ue_up)
                e = lm["elevation_deg"]
                if e > max_elev:
                    max_elev = e
                if e >= args.min_elev_deg:
                    if vis_start is None:
                        vis_start = float(t)
                    vis_end = float(t)

            in_vis = max_elev >= args.min_elev_deg
            entry = make_sat_base_entry(idx, f"LEO-SAT-{idx:02d}", p, k, args.ipc_dir)
            entry.update(
                {
                    "role": "serving_capable" if in_vis else "isl_relay_only",
                    "in_ue_window": bool(in_vis),
                    "max_elev_deg": round(max_elev, 2),
                    "vis_start_s": vis_start,
                    "vis_end_s": vis_end,
                    "init_ephemeris_ecef": {
                        "pos_x_m": round(float(pos0[0]), 3),
                        "pos_y_m": round(float(pos0[1]), 3),
                        "pos_z_m": round(float(pos0[2]), 3),
                        "vel_x_mps": round(float(vel0[0]), 3),
                        "vel_y_mps": round(float(vel0[1]), 3),
                        "vel_z_mps": round(float(vel0[2]), 3),
                    },
                    "orbit": {
                        "type": "walker_circular",
                        "r_sat_m": r_sat,
                        "n_mean_rad_s": n_mean,
                        "inc_rad": inc_r,
                        "raan_rad": raan_r,
                        "u_start_rad": u_start,
                        "plane": p,
                        "slot_in_plane": k,
                    },
                }
            )
            sats.append(entry)
            idx += 1

    return sats, init_pos_map


def generate_tle_sats(
    args: argparse.Namespace, ue_ecef: np.ndarray, ue_up: np.ndarray, epoch_utc: dt.datetime
) -> tuple[list[dict[str, Any]], dict[int, np.ndarray], dt.datetime]:
    tle_path = Path(args.tle_file)
    if not tle_path.exists():
        raise FileNotFoundError(f"Arquivo TLE não encontrado: {tle_path}")
    raw_sats = parse_tle_file(tle_path)
    if not args.epoch_utc:
        epoch_utc = parse_tle_epoch_utc(raw_sats[0]["line1"])

    if not HAS_SGP4:
        print(
            "AVISO: pacote 'sgp4' ausente neste ambiente; usando propagador Kepleriano+J2 aproximado "
            "(no Docker ntn-channel o sgp4 oficial está instalado).",
            file=sys.stderr,
        )

    evaluated = []
    sample_ts = np.arange(0.0, args.window_s + 0.1, 1.0)
    for raw in raw_sats:
        ts0 = epoch_utc
        pos0, vel0 = propagate_tle_ecef(raw["line1"], raw["line2"], ts0)
        max_elev = -90.0
        vis_start: float | None = None
        vis_end: float | None = None
        for t in sample_ts:
            pt, vt = propagate_tle_ecef(raw["line1"], raw["line2"], epoch_utc + dt.timedelta(seconds=float(t)))
            lm = compute_link_metrics(pt, vt, ue_ecef, ue_up)
            e = lm["elevation_deg"]
            if e > max_elev:
                max_elev = e
            if e >= args.min_elev_deg:
                if vis_start is None:
                    vis_start = float(t)
                vis_end = float(t)
        inc_deg = float(raw["line2"][8:16])
        raan_deg = float(raw["line2"][17:25])
        evaluated.append(
            {
                "raw": raw,
                "pos0": pos0,
                "vel0": vel0,
                "max_elev": max_elev,
                "vis_start": vis_start,
                "vis_end": vis_end,
                "in_vis": max_elev >= args.min_elev_deg,
                "inc_deg": inc_deg,
                "raan_deg": raan_deg,
            }
        )

    max_sats = args.max_sats if args.max_sats > 0 else len(evaluated)
    visible = [e for e in evaluated if e["in_vis"]]
    relays = [e for e in evaluated if not e["in_vis"]]
    # Prioriza satélites visíveis + relays ISL até max_sats
    selected = (visible[: max(1, min(len(visible), max_sats - (1 if relays and max_sats > 1 else 0)))] + relays)[:max_sats]
    if len(selected) > 24:
        raise ValueError("Máximo de 24 satélites suportado pela tabela de sub-redes 10.53.<10*i>.0/24.")

    # Agrupa planos por RAAN arredondada em bins de 15° (separa planos adjacentes a +22°).
    raan_bins: dict[int, int] = {}
    sats: list[dict[str, Any]] = []
    init_pos_map: dict[int, np.ndarray] = {}
    for i, item in enumerate(selected, start=1):
        rbin = int(round((item["raan_deg"] % 360.0) / 15.0))
        if rbin not in raan_bins:
            raan_bins[rbin] = len(raan_bins)
        plane_id = raan_bins[rbin]
        entry = make_sat_base_entry(i, item["raw"]["name"], plane_id, i - 1, args.ipc_dir)
        init_pos_map[i] = item["pos0"]
        entry.update(
            {
                "role": "serving_capable" if item["in_vis"] else "isl_relay_only",
                "in_ue_window": bool(item["in_vis"]),
                "max_elev_deg": round(item["max_elev"], 2),
                "vis_start_s": item["vis_start"],
                "vis_end_s": item["vis_end"],
                "init_ephemeris_ecef": {
                    "pos_x_m": round(float(item["pos0"][0]), 3),
                    "pos_y_m": round(float(item["pos0"][1]), 3),
                    "pos_z_m": round(float(item["pos0"][2]), 3),
                    "vel_x_mps": round(float(item["vel0"][0]), 3),
                    "vel_y_mps": round(float(item["vel0"][1]), 3),
                    "vel_z_mps": round(float(item["vel0"][2]), 3),
                },
                "orbit": {
                    "type": "tle_sgp4",
                    "line1": item["raw"]["line1"],
                    "line2": item["raw"]["line2"],
                    "epoch_utc": epoch_utc.strftime("%Y-%m-%dT%H:%M:%S.000Z"),
                    "propagator": "sgp4" if HAS_SGP4 else "kepler_j2_fallback",
                },
            }
        )
        sats.append(entry)

    return sats, init_pos_map, epoch_utc


def main() -> int:
    ap = argparse.ArgumentParser(description="Gerador de constelação LEO N-sat (Walker-Delta ou TLE/SGP4) — Marco 7")
    ap.add_argument("--mode", choices=["walker", "tle"], required=True)
    # Walker-Delta
    ap.add_argument("--num-sats", type=int, default=5)
    ap.add_argument("--planes", type=int, default=0, help="0 = automático (2 planos se N >= 4)")
    ap.add_argument("--f-phase", type=int, default=1)
    ap.add_argument("--altitude-km", type=float, default=600.0)
    ap.add_argument("--inclination-deg", type=float, default=53.0)
    ap.add_argument("--sat-sep-s", type=float, default=14.0)
    ap.add_argument("--t-start-s", type=float, default=35.0)
    # TLE/SGP4
    ap.add_argument("--tle-file", type=str, default="")
    ap.add_argument("--max-sats", type=int, default=5)
    # Comuns
    ap.add_argument("--epoch-utc", type=str, default="")
    ap.add_argument("--window-s", type=float, default=90.0)
    ap.add_argument("--min-elev-deg", type=float, default=10.0)
    ap.add_argument("--validity-dur", type=int, default=40, help="ntn_ul_sync_validity_dur em segundos (enum TS 38.331)")
    ap.add_argument("--si-window-length", type=int, default=5, help="si_window_length em slots (padrão 5; M9 usa 160 para garantir margem SIB19 >= 16 frames)")
    ap.add_argument("--sib2-period", type=int, default=16, help="si_period do SIB2 em radio frames (padrão 16; usar 32 com si_window_length=160)")
    ap.add_argument("--bandwidth-mhz", type=int, choices=[5, 10, 20], default=5, help="Largura de banda NR banda n256 (5, 10 ou 20 MHz; padrão 5)")
    ap.add_argument("--ue-lat", type=float, default=DEFAULT_UE_LAT)
    ap.add_argument("--ue-lon", type=float, default=DEFAULT_UE_LON)
    ap.add_argument("--ue-alt", type=float, default=DEFAULT_UE_ALT)
    ap.add_argument("--log-prefix", type=str, default="gnb_m7_sat", help="Prefixo dos arquivos de log do gNB")
    # Multi-UE 3D (Marco 8)
    ap.add_argument("--num-ues", type=int, default=1)
    ap.add_argument("--ue-center-lat", type=float, default=None)
    ap.add_argument("--ue-center-lon", type=float, default=None)
    ap.add_argument("--ue-radius-km", type=float, default=5.0)
    ap.add_argument("--ue-alt-m", type=float, default=None)
    ap.add_argument("--ue-alt-std-m", type=float, default=0.0)
    ap.add_argument("--ue-seed", type=int, default=42)
    ap.add_argument("--ipc-dir", type=str, default=DEFAULT_IPC_DIR)
    ap.add_argument("--out-dir", type=Path, default=Path("configs/generated"))
    args = ap.parse_args()

    if args.ue_center_lat is not None:
        args.ue_lat = args.ue_center_lat
    if args.ue_center_lon is not None:
        args.ue_lon = args.ue_center_lon
    if args.ue_alt_m is not None:
        args.ue_alt = args.ue_alt_m

    valid_durs = {5, 10, 15, 20, 25, 30, 35, 40, 45, 50, 55, 60, 120, 180, 240, 900}
    if args.validity_dur not in valid_durs:
        ap.error(f"--validity-dur inválido ({args.validity_dur}); use um valor TS 38.331 em {sorted(valid_durs)}")

    if args.mode == "tle" and not args.tle_file:
        ap.error("--tle-file é obrigatório quando --mode tle")

    if args.epoch_utc:
        epoch_utc = dt.datetime.fromisoformat(args.epoch_utc.replace("Z", "+00:00")).astimezone(dt.timezone.utc)
    else:
        epoch_utc = dt.datetime.now(dt.timezone.utc)

    ue_ecef = lla_to_ecef(args.ue_lat, args.ue_lon, args.ue_alt)
    ue_up = ecef_up_vector(args.ue_lat, args.ue_lon)

    if args.mode == "walker":
        sats, init_pos_map = generate_walker_sats(args, ue_ecef, ue_up)
    else:
        sats, init_pos_map, epoch_utc = generate_tle_sats(args, ue_ecef, ue_up, epoch_utc)

    # Invariante obrigatória do OCUDU (I-RNTI): gnb_id & 0xff único entre todos os N satélites.
    lsbs = [s["gnb_id_lsb"] for s in sats]
    if len(lsbs) != len(set(lsbs)):
        raise RuntimeError(f"Colisão de gnb_id & 0xff detectada: {lsbs}")

    isl_links = build_isl_graph(sats, init_pos_map)

    # Deriva xnap_peers a partir do grafo ISL + cadeia de handover visível
    xnap_adj: dict[int, set[int]] = {s["index"]: set() for s in sats}
    for link in isl_links:
        xnap_adj[link["u"]].add(link["v"])
        xnap_adj[link["v"]].add(link["u"])
    vis_sats = [s for s in sats if s["in_ue_window"]]
    relay_sats = [s for s in sats if not s["in_ue_window"]]
    for i in range(len(vis_sats) - 1):
        a, b = vis_sats[i]["index"], vis_sats[i + 1]["index"]
        xnap_adj[a].add(b)
        xnap_adj[b].add(a)

    all_sats_by_idx = {s["index"]: s for s in sats}
    for s in sats:
        s["xnap_peers"] = sorted(xnap_adj[s["index"]])

    # Escolhe satélite gateway preferencialmente entre os relays (força rota multi-hop ISL real).
    # Se o satélite gateway não tiver visada do UE (elev < 10°), posiciona um NTN-GW regional
    # sob a pegada do satélite no ponto médio da janela (evita atraso não-físico atravessando a Terra).
    gw_sat = relay_sats[-1] if relay_sats else sats[-1]
    gw_pos0 = init_pos_map[gw_sat["index"]]
    gw_ep0 = gw_sat["init_ephemeris_ecef"]
    gw_vel0 = np.array([gw_ep0["vel_x_mps"], gw_ep0["vel_y_mps"], gw_ep0["vel_z_mps"]], dtype=np.float64)
    gw_init_lm = compute_link_metrics(gw_pos0, gw_vel0, ue_ecef, ue_up)
    if gw_init_lm["elevation_deg"] >= 10.0:
        gw_lat, gw_lon, gw_alt = float(args.ue_lat), float(args.ue_lon), float(args.ue_alt)
        gw_ecef = ue_ecef
        colocated_with_ue = True
    else:
        t_mid = min(40.0, 0.45 * float(args.window_s))
        orb = gw_sat["orbit"]
        if orb["type"] == "tle_sgp4":
            gw_pos_mid, _ = propagate_tle_ecef(orb["line1"], orb["line2"], epoch_utc + dt.timedelta(seconds=t_mid))
        else:
            gw_pos_mid, _ = propagate_walker_ecef(
                t_mid,
                float(orb["r_sat_m"]),
                float(orb["n_mean_rad_s"]),
                float(orb["inc_rad"]),
                float(orb["raan_rad"]),
                float(orb["u_start_rad"]),
            )
        gw_lat, gw_lon, _ = ecef_to_lla(gw_pos_mid)
        gw_alt = 0.0
        gw_ecef = lla_to_ecef(gw_lat, gw_lon, gw_alt)
        colocated_with_ue = False
    gw_dist_m = float(np.linalg.norm(gw_pos0 - gw_ecef))
    feeder_delay_ms = max(1.5, (gw_dist_m / C_LIGHT) * 1.0e3)

    out_dir: Path = args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)
    epoch_str = epoch_utc.strftime("%Y-%m-%dT%H:%M:%S.000")

    for old_yml in out_dir.glob("gnb_sat*.yml"):
        old_yml.unlink()

    wb_params = get_wideband_n256_params(args.bandwidth_mhz)
    for s in sats:
        yml_path = out_dir / f"gnb_sat{s['index']}.yml"
        yml_path.write_text(
            render_ocudu_yaml(
                s,
                all_sats_by_idx,
                epoch_str,
                args.ipc_dir,
                validity_dur=args.validity_dur,
                log_prefix=args.log_prefix,
                si_window_length=args.si_window_length,
                sib2_period=args.sib2_period,
                bandwidth_mhz=args.bandwidth_mhz,
            ),
            encoding="utf-8",
        )

    _self_dir = str(Path(__file__).resolve().parent)
    if _self_dir not in sys.path:
        sys.path.insert(0, _self_dir)
    import ue_gen  # type: ignore

    ue_doc = ue_gen.generate_ues(
        num_ues=args.num_ues,
        center_lat_deg=args.ue_lat,
        center_lon_deg=args.ue_lon,
        radius_km=args.ue_radius_km,
        alt_m=args.ue_alt,
        alt_std_m=args.ue_alt_std_m,
        seed=args.ue_seed,
        ipc_dir=args.ipc_dir,
        out_dir=out_dir,
    )

    topology = {
        "schema_version": "1.0",
        "mode": args.mode,
        "num_sats": len(sats),
        "num_ues": args.num_ues,
        "ues_file": "ues.json",
        "epoch_utc": epoch_utc.strftime("%Y-%m-%dT%H:%M:%S.000Z"),
        "window_s": args.window_s,
        "min_elev_deg": args.min_elev_deg,
        "ue_position_lla": {
            "latitude_deg": args.ue_lat,
            "longitude_deg": args.ue_lon,
            "altitude_m": args.ue_alt,
        },
        "tr38821_profile": tr38821_metadata(args.altitude_km, validity_dur_s=args.validity_dur),
        "wideband": wb_params,
        "feeder_link": {
            "sat_index": gw_sat["index"],
            "sat_id": gw_sat["sat_id"],
            "colocated_with_ue": colocated_with_ue,
            "gw_position_lla": {
                "latitude_deg": round(gw_lat, 6),
                "longitude_deg": round(gw_lon, 6),
                "altitude_m": round(gw_alt, 3),
            },
            "gw_position_ecef": [round(float(gw_ecef[0]), 3), round(float(gw_ecef[1]), 3), round(float(gw_ecef[2]), 3)],
            "init_distance_km": round(gw_dist_m / 1000.0, 3),
            "init_delay_ms": round(feeder_delay_ms, 3),
            "subnet": "10.61.0.0/30",
        },
        "satellites": sats,
        "isl_links": isl_links,
    }
    (out_dir / "topology.json").write_text(json.dumps(topology, indent=2), encoding="utf-8")

    # Monta ho_plan.json com a sequência visível (ex.: 1->2->3) e delays estimados
    ho_hops = []
    chain_parts = []
    trig_files = []
    per_ue_trig_templates = []
    for k in range(len(vis_sats) - 1):
        src, dst = vis_sats[k], vis_sats[k + 1]
        delay_s = 10.0 if k == 0 else 18.0
        trig_path = f"{args.ipc_dir}/ho_ramp_start" if k == 0 else f"{args.ipc_dir}/ho_ramp_start_{k + 1}"
        ue_trig_tpl = (
            f"{args.ipc_dir}/ho_ramp_start_ue{{ue}}"
            if k == 0
            else f"{args.ipc_dir}/ho_ramp_start_ue{{ue}}_{k + 1}"
        )
        chain_parts.append(f"{src['pci']}->{dst['pci']}")
        trig_files.append(trig_path)
        per_ue_trig_templates.append(ue_trig_tpl)
        ho_hops.append(
            {
                "hop": k + 1,
                "serving_index": src["index"],
                "serving_pci": src["pci"],
                "serving_sat_id": src["sat_id"],
                "target_index": dst["index"],
                "target_pci": dst["pci"],
                "target_sat_id": dst["sat_id"],
                "serving_ws_url": src["ws_url"],
                "target_gnb_log": f"{args.ipc_dir}/{args.log_prefix}{dst['index']}.log",
                "trigger_file": trig_path,
                "approx_delay_s": delay_s,
            }
        )

    ho_plan = {
        "schema_version": "1.0",
        "mode": args.mode,
        "num_sats": len(sats),
        "num_ues": args.num_ues,
        "ues_file": "ues.json",
        "visible_sats": [s["index"] for s in vis_sats],
        "relay_only_sats": [s["index"] for s in relay_sats],
        "ho_chain_indices": [s["index"] for s in vis_sats],
        "chain": ",".join(chain_parts),
        "ws_urls": ",".join(f"{s['pci']}={s['ws_url']}" for s in sats),
        "gnb_logs": ",".join(f"{s['pci']}={args.ipc_dir}/{args.log_prefix}{s['index']}.log" for s in sats),
        "trigger_files": ",".join(trig_files),
        "hop_delays": ",".join(str(h["approx_delay_s"]) for h in ho_hops),
        "wideband": wb_params,
        "hops": ho_hops,
    }
    if args.num_ues > 1:
        ho_plan["per_ue_trigger_files"] = ",".join(per_ue_trig_templates)
    (out_dir / "ho_plan.json").write_text(json.dumps(ho_plan, indent=2), encoding="utf-8")

    print(
        f"[CONSTELLATION-GEN] mode={args.mode} num_sats={len(sats)} num_ues={ue_doc['num_ues']} "
        f"visible={[s['index'] for s in vis_sats]} relay_only={[s['index'] for s in relay_sats]} "
        f"isl_links={len(isl_links)} gw_sat={gw_sat['index']} ({gw_sat['sat_id']}) "
        f"out_dir={out_dir}",
        flush=True,
    )
    for s in sats:
        print(
            f"  SAT{s['index']} ({s['sat_id']}): PCI={s['pci']} gnb_id={s['gnb_id']} (lsb={s['gnb_id_lsb']}) "
            f"ip={s['ip']} vni={s['vni']} max_elev={s['max_elev_deg']:.2f}deg role={s['role']} "
            f"xnap_peers={s['xnap_peers']}",
            flush=True,
        )
    if args.num_ues > 1:
        for ue in ue_doc["ues"]:
            e, n, u = ue["enu_m"]
            print(
                f"  UE{ue['ue_idx']} ({ue['name']}): imsi={ue['imsi']} ip={ue['ip_hint']} "
                f"ENU=({e:+.1f},{n:+.1f},{u:+.1f})m LLA=({ue['lat']:.6f},{ue['lon']:.6f},{ue['alt_m']:.2f}m)",
                flush=True,
            )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
