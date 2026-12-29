#!/usr/bin/env python3
"""Gerador Multi-UE 3D Geográfico (Marco 8) — distribuição ENU Gaussiana -> WGS-84 / ECEF.

Emite em `--out-dir` (padrão `configs/generated/`):
  - `ues.json`: posições 3D exatas (lat, lon, alt_m c/ antena handheld +1.5 m TR 38.821),
    ECEF [x, y, z], credenciais determinísticas (IMSI/key/opc/amf/ip_hint), endpoints ZMQ IPC
    isolados por UE (`ue{i}_dl_in.ipc`, `ue{i}_ul_in.ipc`) e bloco `position0` do OAI UE.
  - `oaiue_ue{i}.conf`: arquivo de configuração OAI UE individual para cada UE 1..M.
  - `subscriber_db_m8.csv`: lista determinística de assinantes para provisionamento idempotente
    no MongoDB do Open5GS (sem alterar `configs/open5gs/subscriber_db.csv`).
"""

from __future__ import annotations

import argparse
import json
import math
from pathlib import Path
from typing import Any

import numpy as np

# Constantes WGS-84 e 3GPP TR 38.821
WGS84_A = 6378137.0
WGS84_F = 1.0 / 298.257223563
WGS84_E2 = WGS84_F * (2.0 - WGS84_F)
HANDHELD_ANT_HEIGHT_M = 1.5  # 3GPP TR 38.821 UE handheld antenna height

DEFAULT_UE_CENTER_LAT = -21.1775
DEFAULT_UE_CENTER_LON = -47.8103
DEFAULT_UE_ALT_M = 546.0
DEFAULT_UE_RADIUS_KM = 5.0
DEFAULT_UE_ALT_STD_M = 0.0
DEFAULT_UE_SEED = 42
DEFAULT_IPC_DIR = "/tmp/ntn5g"

DEFAULT_KEY = "00112233445566778899aabbccddeeff"
DEFAULT_OPC = "63bfa50ee6523365ff14c1f45f88737d"
DEFAULT_AMF = "9001"
DEFAULT_QCI = 9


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


def enu_basis(lat_deg: float, lon_deg: float) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Base ortonormal ENU local (east, north, up) expressa em coordenadas ECEF."""
    lat = math.radians(lat_deg)
    lon = math.radians(lon_deg)
    sin_lat, cos_lat = math.sin(lat), math.cos(lat)
    sin_lon, cos_lon = math.sin(lon), math.cos(lon)
    e_hat = np.array([-sin_lon, cos_lon, 0.0], dtype=np.float64)
    n_hat = np.array([-sin_lat * cos_lon, -sin_lat * sin_lon, cos_lat], dtype=np.float64)
    u_hat = np.array([cos_lat * cos_lon, cos_lat * sin_lon, sin_lat], dtype=np.float64)
    return e_hat, n_hat, u_hat


def render_oaiue_conf(ue: dict[str, Any]) -> str:
    pos = ue["position0"]
    return f"""# Configuração do OpenAirInterface 5G NR UE — Marco 8 (UE {ue['ue_idx']}: {ue['name']}, IP {ue['ip_hint']})
# Gerado automaticamente por ran/ue_gen.py (antena handheld +{ue['antenna_height_m']:.1f} m 3GPP TR 38.821)

uicc0 = {{
  imsi = "{ue['imsi']}";
  key  = "{ue['key']}";
  opc  = "{ue['opc']}";
  dnn  = "internet";
  nssai_sst = 1;
  pdu_sessions = ({{ dnn = "internet"; nssai_sst = 1; }});
}};

# Coordenadas WGS-84 ECEF: lat={ue['lat']:.6f}, lon={ue['lon']:.6f}, alt={ue['alt_m']:.3f} m
position0 = {{
  x = {pos['x']:.3f};
  y = {pos['y']:.3f};
  z = {pos['z']:.3f};
}};

thread-pool = "-1,-1,-1,-1,-1,-1,-1,-1";
"""


def render_subscriber_csv(ues: list[dict[str, Any]]) -> str:
    lines = [
        "# Subscriber database gerado automaticamente pelo Marco 8 (Multi-UE 3D)",
        "# Format: Name,IMSI,Key,OP_Type,OP/OPc,AMF,QCI,IP_alloc[,SST,SD]",
    ]
    for ue in ues:
        lines.append(
            f"{ue['name']},{ue['imsi']},{ue['key']},opc,{ue['opc']},{ue['amf']},{DEFAULT_QCI},{ue['ip_hint']}"
        )
    return "\n".join(lines) + "\n"


def generate_ues(
    num_ues: int = 1,
    center_lat_deg: float = DEFAULT_UE_CENTER_LAT,
    center_lon_deg: float = DEFAULT_UE_CENTER_LON,
    radius_km: float = DEFAULT_UE_RADIUS_KM,
    alt_m: float = DEFAULT_UE_ALT_M,
    alt_std_m: float = DEFAULT_UE_ALT_STD_M,
    seed: int = DEFAULT_UE_SEED,
    ipc_dir: str = DEFAULT_IPC_DIR,
    out_dir: Path | None = None,
) -> dict[str, Any]:
    if num_ues < 1 or num_ues > 16:
        raise ValueError(f"--num-ues deve estar em 1..16 (recebido {num_ues})")
    if radius_km < 0.0:
        raise ValueError(f"--ue-radius-km deve ser >= 0 (recebido {radius_km})")
    if alt_std_m < 0.0:
        raise ValueError(f"--ue-alt-std-m deve ser >= 0 (recebido {alt_std_m})")

    p0 = lla_to_ecef(center_lat_deg, center_lon_deg, alt_m)
    e_hat, n_hat, _u_hat = enu_basis(center_lat_deg, center_lon_deg)
    rng = np.random.default_rng(seed)

    sigma_m = (radius_km * 1000.0) / 2.0
    max_r_m = 2.0 * radius_km * 1000.0

    ues: list[dict[str, Any]] = []
    for ue_idx in range(1, num_ues + 1):
        if num_ues == 1 or radius_km <= 0.0:
            east_m = 0.0
            north_m = 0.0
            up_off_m = 0.0
        else:
            east_m = float(rng.normal(0.0, sigma_m))
            north_m = float(rng.normal(0.0, sigma_m))
            horiz_r = math.hypot(east_m, north_m)
            if horiz_r > max_r_m and horiz_r > 0.0:
                scale = max_r_m / horiz_r
                east_m *= scale
                north_m *= scale
            up_off_m = float(rng.normal(0.0, alt_std_m)) if alt_std_m > 0.0 else 0.0

        # Projeta deslocamento ENU horizontal sobre o elipsoide WGS-84.
        p_horiz = p0 + east_m * e_hat + north_m * n_hat
        lat_deg, lon_deg, _ = ecef_to_lla(p_horiz)
        ground_alt_m = max(0.0, alt_m + up_off_m)
        ue_alt_m = ground_alt_m + HANDHELD_ANT_HEIGHT_M
        ecef = lla_to_ecef(lat_deg, lon_deg, ue_alt_m)

        imsi = f"00101{ue_idx:010d}"
        ip_hint = f"10.45.1.{1 + ue_idx}"
        entry: dict[str, Any] = {
            "ue_idx": ue_idx,
            "name": f"ue{ue_idx:02d}",
            "imsi": imsi,
            "key": DEFAULT_KEY,
            "opc": DEFAULT_OPC,
            "amf": DEFAULT_AMF,
            "ip_hint": ip_hint,
            "enu_m": [round(east_m, 3), round(north_m, 3), round(up_off_m, 3)],
            "ground_alt_m": round(ground_alt_m, 3),
            "antenna_height_m": HANDHELD_ANT_HEIGHT_M,
            "lat": round(lat_deg, 7),
            "lon": round(lon_deg, 7),
            "alt_m": round(ue_alt_m, 3),
            "ecef_m": [round(float(ecef[0]), 3), round(float(ecef[1]), 3), round(float(ecef[2]), 3)],
            "zmq_ports": {
                "dl_in": f"ipc://{ipc_dir}/ue{ue_idx}_dl_in.ipc",
                "ul_in": f"ipc://{ipc_dir}/ue{ue_idx}_ul_in.ipc",
            },
            "position0": {
                "x": round(float(ecef[0]), 3),
                "y": round(float(ecef[1]), 3),
                "z": round(float(ecef[2]), 3),
            },
        }
        ues.append(entry)

    doc: dict[str, Any] = {
        "schema_version": "1.0",
        "num_ues": num_ues,
        "seed": seed,
        "center_lla": {
            "latitude_deg": center_lat_deg,
            "longitude_deg": center_lon_deg,
            "altitude_m": alt_m,
        },
        "radius_km": radius_km,
        "sigma_m": round(sigma_m, 3),
        "max_radius_m": round(max_r_m, 3),
        "alt_std_m": alt_std_m,
        "handheld_antenna_height_m": HANDHELD_ANT_HEIGHT_M,
        "ues": ues,
    }

    if out_dir is not None:
        out_dir.mkdir(parents=True, exist_ok=True)
        for old_conf in out_dir.glob("oaiue_ue*.conf"):
            old_conf.unlink()
        (out_dir / "ues.json").write_text(json.dumps(doc, indent=2), encoding="utf-8")
        for ue in ues:
            (out_dir / f"oaiue_ue{ue['ue_idx']}.conf").write_text(
                render_oaiue_conf(ue), encoding="utf-8"
            )
        (out_dir / "subscriber_db_m8.csv").write_text(
            render_subscriber_csv(ues), encoding="utf-8"
        )

    return doc


def main() -> int:
    ap = argparse.ArgumentParser(description="Gerador Multi-UE 3D Geográfico (Marco 8 — ENU -> WGS-84 / ECEF)")
    ap.add_argument("--num-ues", type=int, default=1)
    ap.add_argument("--ue-center-lat", type=float, default=DEFAULT_UE_CENTER_LAT)
    ap.add_argument("--ue-center-lon", type=float, default=DEFAULT_UE_CENTER_LON)
    ap.add_argument("--ue-radius-km", type=float, default=DEFAULT_UE_RADIUS_KM)
    ap.add_argument("--ue-alt-m", type=float, default=DEFAULT_UE_ALT_M)
    ap.add_argument("--ue-alt-std-m", type=float, default=DEFAULT_UE_ALT_STD_M)
    ap.add_argument("--ue-seed", type=int, default=DEFAULT_UE_SEED)
    ap.add_argument("--ipc-dir", type=str, default=DEFAULT_IPC_DIR)
    ap.add_argument("--out-dir", type=Path, default=Path("configs/generated"))
    args = ap.parse_args()

    doc = generate_ues(
        num_ues=args.num_ues,
        center_lat_deg=args.ue_center_lat,
        center_lon_deg=args.ue_center_lon,
        radius_km=args.ue_radius_km,
        alt_m=args.ue_alt_m,
        alt_std_m=args.ue_alt_std_m,
        seed=args.ue_seed,
        ipc_dir=args.ipc_dir,
        out_dir=args.out_dir,
    )
    print(
        f"[UE-GEN] num_ues={doc['num_ues']} center=({args.ue_center_lat:.4f},{args.ue_center_lon:.4f},{args.ue_alt_m:.1f}m) "
        f"radius={args.ue_radius_km:.2f}km sigma={doc['sigma_m']:.1f}m ant_h={HANDHELD_ANT_HEIGHT_M:.1f}m "
        f"seed={args.ue_seed} out_dir={args.out_dir}",
        flush=True,
    )
    for ue in doc["ues"]:
        e, n, u = ue["enu_m"]
        print(
            f"  UE{ue['ue_idx']} ({ue['name']}): imsi={ue['imsi']} ip={ue['ip_hint']} "
            f"ENU=({e:+.1f},{n:+.1f},{u:+.1f})m LLA=({ue['lat']:.6f},{ue['lon']:.6f},{ue['alt_m']:.2f}m)",
            flush=True,
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
