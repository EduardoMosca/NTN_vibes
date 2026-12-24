#!/usr/bin/env python3
"""Atualizador ao vivo de SIB19 no OCUDU gNB via WebSocket (:8001).

Assina `ntn.telemetry.v1` em `ipc:///tmp/ntn5g/orbital_telemetry.ipc` e envia
periodicamente o comando `ntn_config_update` (verificado em
`ocudu/apps/helpers/ntn/ntn_config_update_remote_command.cpp`) sem derrubar a célula.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import signal
import sys
import time

import zmq

try:
    import websockets
except ImportError:
    print(
        "ERRO: pacote 'python-websockets' não instalado. Instale com: sudo pacman -S --needed python-websockets",
        file=sys.stderr,
    )
    raise

running = True


def _handle_sig(_signum: int, _frame: object) -> None:
    global running
    running = False


def build_ocudu_update(payload: dict, satellite_idx: int, use_neighbor: bool = False) -> dict:
    if use_neighbor:
        sat = payload["neighbor_satellites"][0]
        ep = sat["ephemeris_ecef"]
    else:
        sat = payload["serving_satellite"]
        ep = sat["ephemeris_ecef"]
    return {
        "cmd": "ntn_config_update",
        "satellites": [
            {
                "satellite_idx": satellite_idx,
                "epoch_timestamp": int(payload["epoch_ms"]),
                "ephemeris_info": {
                    "position_velocity": {
                        "position_x": float(ep["pos_x_m"]),
                        "position_y": float(ep["pos_y_m"]),
                        "position_z": float(ep["pos_z_m"]),
                        "velocity_vx": float(ep["vel_x_mps"]),
                        "velocity_vy": float(ep["vel_y_mps"]),
                        "velocity_vz": float(ep["vel_z_mps"]),
                    }
                },
            }
        ],
    }


async def run_updater(
    telemetry_ep: str,
    ws_url: str,
    ws2_url: str | None,
    satellite_idx: int,
    update_period_s: float,
) -> int:
    ctx = zmq.Context()
    sub = ctx.socket(zmq.SUB)
    sub.setsockopt(zmq.LINGER, 0)
    sub.setsockopt(zmq.SUBSCRIBE, b"ntn.telemetry.v1")
    sub.connect(telemetry_ep)

    poller = zmq.Poller()
    poller.register(sub, zmq.POLLIN)

    targets = [(ws_url, False)]
    if ws2_url:
        targets.append((ws2_url, True))

    print(
        f"[SIB19-UPDATER] SUB {telemetry_ep} -> {[t[0] for t in targets]} "
        f"(sat_idx={satellite_idx}, period={update_period_s}s)",
        flush=True,
    )

    last_sent = 0.0
    updates = 0
    latest_payload = None

    async def send_one(url: str, payload: dict, is_neighbor: bool) -> None:
        if is_neighbor and not payload.get("neighbor_satellites"):
            return
        msg = build_ocudu_update(payload, satellite_idx, use_neighbor=is_neighbor)
        async with websockets.connect(url, ping_interval=None, open_timeout=3) as ws:
            await ws.send(json.dumps(msg))
            try:
                reply = await asyncio.wait_for(ws.recv(), timeout=2.0)
            except asyncio.TimeoutError:
                reply = "<timeout>"
        tag = "SAT2" if is_neighbor else "SAT1"
        print(f"[SIB19 {tag} #{updates:03d}] url={url} reply={reply}", flush=True)

    try:
        while running:
            events = dict(poller.poll(timeout=50))
            if sub in events:
                while True:
                    try:
                        parts = sub.recv_multipart(flags=zmq.NOBLOCK)
                        if len(parts) == 2:
                            latest_payload = json.loads(parts[1].decode("utf-8"))
                    except zmq.Again:
                        break

            now = time.monotonic()
            if latest_payload is not None and (now - last_sent >= update_period_s or last_sent == 0.0):
                updates += 1
                last_sent = now
                for url, is_nb in targets:
                    try:
                        await send_one(url, latest_payload, is_nb)
                    except Exception as exc:
                        print(f"[SIB19-UPDATER] Erro em {url}: {exc}", flush=True)
            await asyncio.sleep(0.05)
    finally:
        sub.close()
        ctx.term()

    return 0


def main() -> int:
    signal.signal(signal.SIGINT, _handle_sig)
    signal.signal(signal.SIGTERM, _handle_sig)

    ap = argparse.ArgumentParser(description="Atualizador dinâmico de SIB19 via WebSocket do OCUDU")
    ap.add_argument("--telemetry", default="ipc:///tmp/ntn5g/orbital_telemetry.ipc")
    ap.add_argument("--ws-url", default="ws://127.0.0.1:8001")
    ap.add_argument("--ws2-url", default=None, help="Segundo gNB WebSocket (Marco 4, ex.: ws://10.99.0.12:8001)")
    ap.add_argument("--satellite-idx", type=int, default=0)
    ap.add_argument("--period-s", type=float, default=5.0)
    args = ap.parse_args()

    return asyncio.run(run_updater(args.telemetry, args.ws_url, args.ws2_url, args.satellite_idx, args.period_s))


if __name__ == "__main__":
    raise SystemExit(main())
