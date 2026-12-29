#!/usr/bin/env python3
"""Disparo determinístico de Handover XnAP via WebSocket remote_control do OCUDU (Marco 5).

Fluxo:
  1. Extrai o C-RNTI ativo do UE em gnb_m5_sat1.log (fallback: oaiue_stdout.log).
  2. Aguarda `--delay-s` segundos de tráfego estável em PCI=1 com w=(0.85, 0.15).
  3. Envia {"cmd": "trigger_handover", ...} para ws://10.99.0.11:8001 ainda com w=(0.85, 0.15)
     para garantir entrega limpa de HandoverRequest/Ack -> RRCReconfiguration pelo PCI=1.
  4. Aguarda `--ramp-lead-ms` (padrão 180 ms) e cria atomicamente `--trigger-file` para
     o channel_engine_cpp iniciar a rampa curta (0.8 s) até w=(0.15, 0.85).
"""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import re
import sys
import time
from pathlib import Path

import websockets


_RE_PERIODIC_SLOT = re.compile(r"Run periodic config update task\b.*?\bslot=(\d+)\.(\d+)")
_RE_SIB19_EPOCH = re.compile(r"SIB19 msg update,\s*NTN serving cell=\S+:.*?\bepoch_slot=(\d+)\.(\d+)")


def parse_target_epoch_pair(lines: list[str], min_lead_frames: int) -> tuple[int, int] | None:
    """Retorna (cur_sfn, ep_sfn) do último par válido (ep_sfn >= cur_sfn + lead e < 1016)."""
    cur_sfn: int | None = None
    best: tuple[int, int] | None = None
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
            if ep_sfn >= cur_sfn + min_lead_frames and ep_sfn < 1016:
                best = (cur_sfn, ep_sfn)
            cur_sfn = None
    return best


async def wait_for_future_target_epoch(
    gnb2_log: Path,
    min_lead_frames: int,
    timeout_s: float = 15.0,
    min_fallback_frames: int = 20,
    phase_wait_s: float = 6.0,
) -> tuple[int, int] | None:
    """Aguarda um SIB19 msg update fresco no gNB alvo com epoch_slot futuro seguro (sem wrap-around).

    Verificado em `ocudu/lib/ntn/ntn_configuration_manager_impl.cpp:407,856-865` e
    `ocudu/lib/du/du_high/du_manager/procedures/du_mac_ntn_param_update_procedure.cpp:66-71`:
    o `epoch_time` embutido no `HandoverRequestAcknowledge` é atualizado exclusivamente pelo timer
    periódico do OCUDU a cada `si_period_rf * 10 = 640 ms` (64 frames). Assim, dormir após o log
    não avança o `epoch_sfn`; por isso, quando `phase < min_lead_frames` (< 20 frames / 200 ms),
    aguardamos até `min(timeout_s, phase_wait_s)` por eventual deriva cruzando a virada `0 -> +64`.
    Se o timer permanecer travado na mesma fase curta após `phase_wait_s`, disparamos imediatamente
    no próximo `SIB19 msg update` fresco futuro (máxima margem possível, sem dormir além do epoch).
    """
    start_pos = gnb2_log.stat().st_size if gnb2_log.exists() else 0
    t_start = time.monotonic()
    deadline = t_start + timeout_s
    wait_limit = min(timeout_s, max(0.0, phase_wait_s))
    cur_sfn: int | None = None
    partial = ""
    seen_phases: list[int] = []
    warned_short_phase = False

    while time.monotonic() < deadline:
        if gnb2_log.exists():
            size = gnb2_log.stat().st_size
            if size < start_pos:
                start_pos = 0
                cur_sfn = None
                partial = ""
            if size > start_pos:
                with gnb2_log.open("r", encoding="utf-8", errors="ignore") as f:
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
                        phase = (ep_sfn - cur_sfn) % 1024
                        seen_phases.append(phase)
                        # Aceita imediatamente apenas par fresco com margem >= min_lead_frames (sem wrap-around).
                        if ep_sfn >= cur_sfn + min_lead_frames and ep_sfn < 1016:
                            return (cur_sfn, ep_sfn)
                        if (
                            ep_sfn > cur_sfn
                            and ep_sfn < 1016
                            and (phase >= min_fallback_frames or (time.monotonic() - t_start) >= wait_limit)
                        ):
                            if phase >= min_fallback_frames:
                                print(
                                    f"[HO-TRIGGER] Fase fixa SIB19 em {gnb2_log.name} é +{phase} frames "
                                    f"(>= fallback {min_fallback_frames}); disparando alinhado sem aguardar timeout.",
                                    flush=True,
                                )
                            else:
                                print(
                                    f"AVISO: [HO-TRIGGER] Timer periódico de 640 ms do OCUDU em {gnb2_log.name} "
                                    f"permaneceu travado em +{phase} frames após {wait_limit:.1f}s; "
                                    f"disparando no instante exato do update fresco ({cur_sfn}->{ep_sfn}).",
                                    flush=True,
                                )
                            return (cur_sfn, ep_sfn)
                        if not warned_short_phase and ep_sfn > cur_sfn:
                            print(
                                f"AVISO: [HO-TRIGGER] Fase SIB19 em {gnb2_log.name} é +{phase} frames "
                                f"(< {min_lead_frames}); aguardando até {wait_limit:.1f}s por deriva cruzando 0->+64.",
                                flush=True,
                            )
                            warned_short_phase = True
                        cur_sfn = None
        await asyncio.sleep(0.01)
    return None


_RE_UE_RNTI = re.compile(r"\[UE\s+\d+\]\s+RNTI\s+0x([0-9a-fA-F]+)")


def find_ue_rnti_from_ue_log(ue_log: Path, start_offset: int = 0) -> int | None:
    """Extrai o C-RNTI não-zero mais recente a partir do log próprio do OAI UE."""
    if not ue_log.exists():
        return None
    size = ue_log.stat().st_size
    off = start_offset if 0 <= start_offset <= size else 0
    with ue_log.open("r", encoding="utf-8", errors="ignore") as f:
        f.seek(off)
        txt = f.read()
    for m in reversed(_RE_UE_RNTI.findall(txt)):
        val = int(m, 16)
        if val != 0:
            return val
    return None


def _gnb_confirmed_rnti(gnb_log: Path | None, rnti: int) -> bool:
    if gnb_log is None or not gnb_log.exists():
        return False
    txt = gnb_log.read_text(encoding="utf-8", errors="ignore")
    pat = re.compile(
        rf"c-rnti=0x0*{rnti:x}:\s*DCCH UL rrc(?:Reconfiguration|Reestablishment|Setup)Complete",
        re.IGNORECASE,
    )
    return pat.search(txt) is not None


async def wait_for_ue_on_pci(
    ue_log: Path,
    gnb_log: Path | None,
    pci: int,
    min_ue_log_offset: int = 0,
    timeout_s: float = 6.0,
) -> int | None:
    """Aguarda confirmação de que o UE específico sincronizou/concluiu RRC no PCI destino."""
    deadline = time.monotonic() + timeout_s
    pat_sync = re.compile(rf"Initial sync successful,\s*PCI:\s*{pci}\b")
    while time.monotonic() < deadline:
        if ue_log.exists():
            size = ue_log.stat().st_size
            off = min_ue_log_offset if 0 <= min_ue_log_offset <= size else 0
            with ue_log.open("r", encoding="utf-8", errors="ignore") as f:
                f.seek(off)
                txt = f.read()
            rnti = find_ue_rnti_from_ue_log(ue_log, start_offset=off)
            if rnti is not None and _gnb_confirmed_rnti(gnb_log, rnti):
                return rnti
            if gnb_log is None and pat_sync.search(txt) and rnti is not None:
                return rnti
        await asyncio.sleep(0.05)
    if gnb_log is not None:
        return None
    return find_ue_rnti_from_ue_log(ue_log, start_offset=min_ue_log_offset)


_RE_UE_RECONFIG_SYNC = re.compile(r"Processing\s+reconfigurationWithSync\b", re.IGNORECASE)
_RE_UE_RECONFIG_COMPLETE = re.compile(r"Generating\s+RRCReconfigurationComplete\b", re.IGNORECASE)


async def wait_for_ue_reconfig_event(
    ue_log: Path,
    start_offset: int,
    old_rnti: int,
    timeout_ms: float = 120.0,
) -> tuple[float, str]:
    """Aguarda o OAI UE decodificar RRCReconfiguration/reconfigurationWithSync (polling 2 ms).

    Sinais verificados em `openairinterface5g/openair2/RRC/NR_UE/rrc_UE.c`:
      - linha 1151: `Processing reconfigurationWithSync` (primário)
      - linha 2817: `Generating RRCReconfigurationComplete` (backup)
      - linha 1107: mudança de RNTI para `newUE_Identity` (backup)
    Retorna `(event_ms, reason)` onde `reason` é `"event=ue_rrc_reconfig"` ou `"fallback"`.
    """
    t0 = time.monotonic()
    timeout_s = max(0.0, timeout_ms / 1000.0)
    deadline = t0 + timeout_s
    pos = max(0, start_offset)
    buf = ""

    while time.monotonic() < deadline:
        if ue_log.exists():
            size = ue_log.stat().st_size
            if size < pos:
                pos = 0
                buf = ""
            if size > pos:
                with ue_log.open("r", encoding="utf-8", errors="ignore") as f:
                    f.seek(pos)
                    buf += f.read()
                    pos = f.tell()
                if _RE_UE_RECONFIG_SYNC.search(buf) or _RE_UE_RECONFIG_COMPLETE.search(buf):
                    return ((time.monotonic() - t0) * 1000.0, "event=ue_rrc_reconfig")
                for m in _RE_UE_RNTI.findall(buf):
                    val = int(m, 16)
                    if val != 0 and val != old_rnti:
                        return ((time.monotonic() - t0) * 1000.0, "event=ue_rrc_reconfig")
        await asyncio.sleep(0.002)

    return ((time.monotonic() - t0) * 1000.0, "fallback")


async def wait_for_rrc_reconfig_or_lead(
    gnb_src_log: Path | None,
    rnti: int,
    start_offset: int,
    ramp_lead_ms: float,
    air_margin_ms: float = 10.0,
) -> float:
    """Aguarda `DCCH DL rrcReconfiguration` no gNB origem (polling 2 ms) com teto em `ramp_lead_ms`.

    Se a mensagem aparecer antes do teto, aguarda `min(air_margin_ms, restante)` para garantir
    entrega DL sobre o ar antes de iniciar a rampa RF; retorna o tempo efetivo esperado (ms).
    """
    t0 = time.monotonic()
    lead_s = max(0.0, ramp_lead_ms / 1000.0)
    deadline = t0 + lead_s
    if gnb_src_log is None or not gnb_src_log.exists() or lead_s <= 0.0:
        if lead_s > 0.0:
            await asyncio.sleep(lead_s)
        return (time.monotonic() - t0) * 1000.0

    pat = re.compile(rf"c-rnti=0x0*{rnti:x}:\s*DCCH DL rrcReconfiguration\b", re.IGNORECASE)
    pos = start_offset
    buf = ""
    while time.monotonic() < deadline:
        size = gnb_src_log.stat().st_size
        if size < pos:
            pos = 0
            buf = ""
        if size > pos:
            with gnb_src_log.open("r", encoding="utf-8", errors="ignore") as f:
                f.seek(pos)
                buf += f.read()
                pos = f.tell()
            if pat.search(buf):
                rem_s = max(0.0, deadline - time.monotonic())
                wait_s = min(max(0.0, air_margin_ms / 1000.0), rem_s)
                if wait_s > 0.0:
                    await asyncio.sleep(wait_s)
                return (time.monotonic() - t0) * 1000.0
        await asyncio.sleep(0.002)
    return (time.monotonic() - t0) * 1000.0


def find_rnti(gnb_log: Path, ue_log: Path) -> int | None:
    if gnb_log.exists():
        txt = gnb_log.read_text(encoding="utf-8", errors="ignore")
        matches = re.findall(r"c-rnti=0x([0-9a-fA-F]+)", txt)
        if matches:
            return int(matches[-1], 16)
    if ue_log.exists():
        txt = ue_log.read_text(encoding="utf-8", errors="ignore")
        matches = re.findall(r"RNTI\s+0x([0-9a-fA-F]+).*NR_RRCSetup", txt)
        if matches:
            return int(matches[-1], 16)
    return None


def parse_kv_map(spec: str) -> dict[int, str]:
    out: dict[int, str] = {}
    for item in spec.split(","):
        item = item.strip()
        if not item:
            continue
        k, v = item.split("=", 1)
        out[int(k.strip())] = v.strip()
    return out


def parse_chain(spec: str) -> list[tuple[int, int]]:
    hops: list[tuple[int, int]] = []
    for item in spec.split(","):
        item = item.strip()
        if not item:
            continue
        src, dst = item.split("->", 1)
        hops.append((int(src.strip()), int(dst.strip())))
    return hops


async def wait_for_rnti_after_reconfig(gnb_log: Path, timeout_s: float = 20.0) -> int | None:
    """Aguarda rrcReconfigurationComplete no gNB de origem pós-HO e retorna o C-RNTI mais recente."""
    deadline = time.monotonic() + timeout_s
    pat = re.compile(r"c-rnti=0x([0-9a-fA-F]+):\s*DCCH UL rrc(?:Reconfiguration|Reestablishment)Complete")
    while time.monotonic() < deadline:
        if gnb_log.exists():
            txt = gnb_log.read_text(encoding="utf-8", errors="ignore")
            matches = pat.findall(txt)
            if matches:
                return int(matches[-1], 16)
        await asyncio.sleep(0.05)
    return None


def latest_active_rnti(gnb_log: Path, fallback: int) -> int:
    """Atualiza C-RNTI caso tenha ocorrido re-establishment durante a janela de espera."""
    if not gnb_log.exists():
        return fallback
    txt = gnb_log.read_text(encoding="utf-8", errors="ignore")
    matches = re.findall(r"c-rnti=0x([0-9a-fA-F]+):\s*DCCH UL rrc(?:Reconfiguration|Reestablishment|Setup)Complete", txt)
    if matches:
        return int(matches[-1], 16)
    return fallback


async def execute_one_hop(
    serving_pci: int,
    target_pci: int,
    ws_url: str,
    gnb_log: Path,
    gnb2_log: Path | None,
    ue_log: Path,
    plmn: str,
    tac: int,
    delay_s: float,
    ramp_lead_ms: float,
    epoch_lead_frames: int,
    epoch_timeout_s: float,
    min_fallback_frames: int,
    phase_wait_s: float,
    rnti_timeout_s: float,
    trigger_file: Path,
    wait_reconfig: bool = False,
    event_driven: bool = False,
    event_timeout_ms: float = 120.0,
) -> dict | None:
    if wait_reconfig:
        rnti = await wait_for_rnti_after_reconfig(gnb_log, timeout_s=rnti_timeout_s)
    else:
        deadline = time.monotonic() + rnti_timeout_s
        rnti = None
        while time.monotonic() < deadline:
            rnti = find_rnti(gnb_log, ue_log)
            if rnti is not None and rnti != 0:
                break
            await asyncio.sleep(0.1)

    if rnti is None or rnti == 0:
        print(
            f"ERRO: [HO-TRIGGER] C-RNTI do UE não encontrado em {gnb_log} (PCI={serving_pci}).",
            file=sys.stderr,
            flush=True,
        )
        return None

    print(
        f"[HO-TRIGGER] PCI={serving_pci}->{target_pci}: UE C-RNTI=0x{rnti:04x} ({rnti}). "
        f"Aguardando {delay_s:.1f}s em PCI={serving_pci}...",
        flush=True,
    )
    await asyncio.sleep(delay_s)

    target_cur_sfn: int | None = None
    target_epoch_sfn: int | None = None
    if gnb2_log is not None:
        aligned = await wait_for_future_target_epoch(
            gnb2_log,
            epoch_lead_frames,
            timeout_s=epoch_timeout_s,
            min_fallback_frames=min_fallback_frames,
            phase_wait_s=phase_wait_s,
        )
        if aligned is not None:
            target_cur_sfn, target_epoch_sfn = aligned
            print(
                f"[HO-TRIGGER] Alinhado ao SIB19 do PCI={target_pci}: cur_sfn={target_cur_sfn}, "
                f"epoch_sfn={target_epoch_sfn} (+{target_epoch_sfn - target_cur_sfn} frames)",
                flush=True,
            )
        else:
            print(
                f"ERRO: [HO-TRIGGER] Timeout ({epoch_timeout_s:.1f}s) aguardando SIB19 futuro válido em "
                f"PCI={target_pci} ({gnb2_log}); abortando HO para evitar epoch_sfn no passado.",
                file=sys.stderr,
                flush=True,
            )
            return None

    # Garante C-RNTI mais recente caso tenha mudado durante delay_s / alinhamento.
    fresh_rnti = latest_active_rnti(gnb_log, rnti)
    if fresh_rnti != rnti:
        print(f"[HO-TRIGGER] C-RNTI atualizado em PCI={serving_pci}: 0x{rnti:04x} -> 0x{fresh_rnti:04x}", flush=True)
        rnti = fresh_rnti

    cmd = {
        "cmd": "trigger_handover",
        "serving_pci": serving_pci,
        "rnti": rnti,
        "target_pci": target_pci,
        "plmn": plmn,
        "tac": tac,
    }

    t_trigger = time.time()
    ue_log_offset = ue_log.stat().st_size if ue_log.exists() else 0
    print(f"[HO-TRIGGER] t={t_trigger:.3f} Enviando para {ws_url}: {json.dumps(cmd)}", flush=True)
    async with websockets.connect(ws_url, ping_interval=None, open_timeout=3) as ws:
        await ws.send(json.dumps(cmd))
        try:
            reply_raw = await asyncio.wait_for(ws.recv(), timeout=3.0)
        except asyncio.TimeoutError:
            reply_raw = '{"error":"timeout aguardando resposta"}'

    t_reply = time.time()
    print(f"[HO-TRIGGER] t={t_reply:.3f} ({(t_reply - t_trigger)*1000:.1f} ms) reply={reply_raw}", flush=True)

    try:
        reply_obj = json.loads(reply_raw)
    except json.JSONDecodeError:
        reply_obj = {"error": f"invalid json: {reply_raw}"}

    if "error" in reply_obj:
        print(f"ERRO: [HO-TRIGGER] OCUDU rejeitou trigger_handover: {reply_obj['error']}", file=sys.stderr, flush=True)
        return None

    trigger_reason = "fixed_lead"
    event_ms = ramp_lead_ms
    if event_driven:
        event_ms, trigger_reason = await wait_for_ue_reconfig_event(
            ue_log, ue_log_offset, old_rnti=rnti, timeout_ms=event_timeout_ms
        )
    else:
        await asyncio.sleep(ramp_lead_ms / 1000.0)
    t_ramp = time.time()

    ev = {
        "rnti": rnti,
        "rnti_hex": f"0x{rnti:04x}",
        "serving_pci": serving_pci,
        "target_pci": target_pci,
        "t_trigger": t_trigger,
        "t_reply": t_reply,
        "t_ramp_start": t_ramp,
        "ramp_lead_ms": round(event_ms, 1),
        "event_ms": round(event_ms, 1),
        "trigger_reason": trigger_reason,
        "target_cur_sfn": target_cur_sfn,
        "target_epoch_sfn": target_epoch_sfn,
        "reply": reply_obj,
    }

    tmp_path = trigger_file.with_suffix(".tmp")
    tmp_path.write_text(json.dumps(ev), encoding="utf-8")
    os.replace(tmp_path, trigger_file)
    print(
        f"[HO-TRIGGER] t={t_ramp:.3f} Trigger file criado ({trigger_file}) "
        f"+{(t_ramp - t_trigger)*1000:.1f} ms após trigger_handover "
        f"(event_ms={event_ms:.1f} ms, reason={trigger_reason}).",
        flush=True,
    )
    return ev


async def run_multi_ue(
    args: argparse.Namespace,
    hops: list[tuple[int, int]],
    ws_map: dict[int, str],
    log_map: dict[int, Path],
    ue_log_map: dict[int, Path],
    trig_templates: list[str],
    hop_delays: list[float],
) -> int:
    if len(trig_templates) < len(hops):
        print("ERRO: --trigger-template tem menos entradas que --chain.", file=sys.stderr, flush=True)
        return 2

    ue_ids = sorted(ue_log_map.keys())
    print(
        f"[HO-TRIGGER] Modo Multi-UE ativo: UEs={ue_ids}, chain={hops}, "
        f"ue_stagger_s={args.ue_stagger_s:.1f}s",
        flush=True,
    )

    all_events: list[dict] = []
    by_ue: dict[str, list[dict]] = {str(u): [] for u in ue_ids}
    ue_offsets: dict[int, int] = {u: 0 for u in ue_ids}
    ue_rntis: dict[int, int | None] = {u: None for u in ue_ids}
    ue_serving_pci: dict[int, int] = {u: hops[0][0] for u in ue_ids}
    ue_prev_rnti: dict[int, int | None] = {u: None for u in ue_ids}
    ue_confirmed_on_serving: dict[int, bool] = {u: True for u in ue_ids}

    for idx, (src_pci, dst_pci) in enumerate(hops):
        delay_s = hop_delays[idx] if idx < len(hop_delays) else args.delay_s
        print(
            f"[HO-TRIGGER] Salto #{idx + 1} (PCI={src_pci}->{dst_pci}): "
            f"aguardando {delay_s:.1f}s antes de iniciar UEs {ue_ids}...",
            flush=True,
        )
        await asyncio.sleep(delay_s)

        for u_pos, ue_idx in enumerate(ue_ids):
            ue_log = ue_log_map[ue_idx]
            gnb_src_log = log_map.get(src_pci)
            if idx == 0:
                deadline = time.monotonic() + args.rnti_timeout_s
                rnti = None
                while time.monotonic() < deadline:
                    rnti = find_ue_rnti_from_ue_log(ue_log)
                    if rnti is not None:
                        break
                    await asyncio.sleep(0.1)
            else:
                if not ue_confirmed_on_serving[ue_idx] or ue_serving_pci[ue_idx] != src_pci:
                    print(
                        f"ERRO: [HO-TRIGGER] UE{ue_idx} não concluiu o salto anterior para PCI={src_pci} "
                        f"(serving_atual={ue_serving_pci[ue_idx]}, confirmado={ue_confirmed_on_serving[ue_idx]}); "
                        f"abortando salto #{idx + 1} para evitar C-RNTI obsoleto.",
                        file=sys.stderr,
                        flush=True,
                    )
                    return 2
                rnti = ue_rntis[ue_idx]
                if rnti is None:
                    rnti = await wait_for_ue_on_pci(
                        ue_log, gnb_src_log, src_pci,
                        min_ue_log_offset=ue_offsets[ue_idx],
                        timeout_s=args.rnti_timeout_s,
                    )
                if rnti is None or not _gnb_confirmed_rnti(gnb_src_log, rnti):
                    print(
                        f"ERRO: [HO-TRIGGER] UE{ue_idx} C-RNTI={f'0x{rnti:04x}' if rnti else 'None'} "
                        f"não está confirmado em PCI={src_pci} ({gnb_src_log}); "
                        f"abortando salto #{idx + 1} para evitar C-RNTI obsoleto.",
                        file=sys.stderr,
                        flush=True,
                    )
                    return 2

            if rnti is None or rnti == 0:
                print(
                    f"ERRO: [HO-TRIGGER] UE{ue_idx} C-RNTI não encontrado em {ue_log} (PCI={src_pci}).",
                    file=sys.stderr,
                    flush=True,
                )
                return 2

            gnb2_log = log_map.get(dst_pci)
            target_cur_sfn: int | None = None
            target_epoch_sfn: int | None = None
            if gnb2_log is not None:
                aligned = await wait_for_future_target_epoch(
                    gnb2_log,
                    args.epoch_lead_frames,
                    timeout_s=args.epoch_timeout_s,
                    min_fallback_frames=args.min_fallback_frames,
                    phase_wait_s=args.phase_wait_s,
                )
                if aligned is not None:
                    target_cur_sfn, target_epoch_sfn = aligned
                    print(
                        f"[HO-TRIGGER] UE{ue_idx} alinhado ao SIB19 do PCI={target_cur_sfn}->{target_epoch_sfn} "
                        f"(+{target_epoch_sfn - target_cur_sfn} frames) para PCI={dst_pci}",
                        flush=True,
                    )
                else:
                    print(
                        f"ERRO: [HO-TRIGGER] Timeout ({args.epoch_timeout_s:.1f}s) aguardando SIB19 futuro válido "
                        f"em PCI={dst_pci} ({gnb2_log}) para UE{ue_idx}.",
                        file=sys.stderr,
                        flush=True,
                    )
                    return 2

            # Atualiza C-RNTI mais recente no log próprio do UE antes do disparo.
            fresh_rnti = find_ue_rnti_from_ue_log(ue_log)
            if fresh_rnti is not None and fresh_rnti != rnti:
                print(
                    f"[HO-TRIGGER] UE{ue_idx} C-RNTI atualizado: 0x{rnti:04x} -> 0x{fresh_rnti:04x}",
                    flush=True,
                )
                rnti = fresh_rnti

            ue_log_offset = ue_log.stat().st_size if ue_log.exists() else 0
            gnb_src_offset = gnb_src_log.stat().st_size if (gnb_src_log is not None and gnb_src_log.exists()) else 0
            ws_url = ws_map[src_pci]
            cmd = {
                "cmd": "trigger_handover",
                "serving_pci": src_pci,
                "rnti": rnti,
                "target_pci": dst_pci,
                "plmn": args.plmn,
                "tac": args.tac,
            }
            t_trigger = time.time()
            print(
                f"[HO-TRIGGER] [HOP #{idx + 1} UE{ue_idx}] t={t_trigger:.3f} -> {ws_url}: {json.dumps(cmd)}",
                flush=True,
            )
            async with websockets.connect(ws_url, ping_interval=None, open_timeout=3) as ws:
                await ws.send(json.dumps(cmd))
                try:
                    reply_raw = await asyncio.wait_for(ws.recv(), timeout=3.0)
                except asyncio.TimeoutError:
                    reply_raw = '{"error":"timeout aguardando resposta"}'
            t_reply = time.time()
            print(
                f"[HO-TRIGGER] [HOP #{idx + 1} UE{ue_idx}] t={t_reply:.3f} "
                f"({(t_reply - t_trigger)*1000:.1f} ms) reply={reply_raw}",
                flush=True,
            )
            try:
                reply_obj = json.loads(reply_raw)
            except json.JSONDecodeError:
                reply_obj = {"error": f"invalid json: {reply_raw}"}
            if "error" in reply_obj:
                print(
                    f"ERRO: [HO-TRIGGER] OCUDU rejeitou trigger_handover para UE{ue_idx}: {reply_obj['error']}",
                    file=sys.stderr,
                    flush=True,
                )
                return 2

            event_ms, trigger_reason = await wait_for_ue_reconfig_event(
                ue_log, ue_log_offset, old_rnti=rnti, timeout_ms=args.event_timeout_ms
            )
            t_ramp = time.time()
            trig_path = Path(trig_templates[idx].replace("{ue}", str(ue_idx)))
            ev = {
                "hop": idx + 1,
                "ue_idx": ue_idx,
                "rnti": rnti,
                "rnti_hex": f"0x{rnti:04x}",
                "serving_pci": src_pci,
                "target_pci": dst_pci,
                "t_trigger": t_trigger,
                "t_reply": t_reply,
                "t_ramp_start": t_ramp,
                "ramp_lead_ms": round(event_ms, 1),
                "event_ms": round(event_ms, 1),
                "trigger_reason": trigger_reason,
                "target_cur_sfn": target_cur_sfn,
                "target_epoch_sfn": target_epoch_sfn,
                "reply": reply_obj,
            }
            tmp_path = trig_path.with_suffix(".tmp")
            tmp_path.write_text(json.dumps(ev), encoding="utf-8")
            os.replace(tmp_path, trig_path)
            print(
                f"[HO-TRIGGER] [HOP #{idx + 1} UE{ue_idx}] t={t_ramp:.3f} Trigger criado ({trig_path}) "
                f"+{(t_ramp - t_trigger)*1000:.1f} ms (event_ms={event_ms:.1f} ms, reason={trigger_reason})",
                flush=True,
            )

            ue_offsets[ue_idx] = ue_log_offset
            ue_prev_rnti[ue_idx] = rnti
            new_rnti = await wait_for_ue_on_pci(
                ue_log, gnb2_log, dst_pci, min_ue_log_offset=ue_log_offset, timeout_s=6.0
            )
            if new_rnti is not None:
                ue_rntis[ue_idx] = new_rnti
                ue_serving_pci[ue_idx] = dst_pci
                ue_confirmed_on_serving[ue_idx] = True
                ev["target_rnti"] = new_rnti
                ev["target_rnti_hex"] = f"0x{new_rnti:04x}"
                ev["ho_confirmed"] = True
            else:
                ue_rntis[ue_idx] = None
                ue_confirmed_on_serving[ue_idx] = False
                ev["ho_confirmed"] = False
                print(
                    f"ERRO: [HO-TRIGGER] UE{ue_idx} não concluiu HO #{idx + 1} para PCI={dst_pci} em 6.0s.",
                    file=sys.stderr,
                    flush=True,
                )

            all_events.append(ev)
            by_ue[str(ue_idx)].append(ev)
            if args.events_json:
                args.events_json.write_text(
                    json.dumps({"chain": args.chain, "hops": all_events, "by_ue": by_ue}, indent=2),
                    encoding="utf-8",
                )

            if u_pos + 1 < len(ue_ids) and args.ue_stagger_s > 0.0:
                await asyncio.sleep(args.ue_stagger_s)
    return 0


async def run(args: argparse.Namespace) -> int:
    plan_data: dict = {}
    if args.ho_plan:
        plan_path = Path(args.ho_plan)
        plan_data = json.loads(plan_path.read_text(encoding="utf-8"))
        if not args.chain:
            args.chain = str(plan_data.get("chain", ""))
        if not args.ws_urls:
            args.ws_urls = str(plan_data.get("ws_urls", ""))
        if not args.gnb_logs:
            args.gnb_logs = str(plan_data.get("gnb_logs", ""))
        if not args.trigger_files:
            args.trigger_files = str(plan_data.get("trigger_files", ""))
        if not args.trigger_template and plan_data.get("per_ue_trigger_files"):
            args.trigger_template = str(plan_data.get("per_ue_trigger_files", ""))
        if not args.hop_delays:
            args.hop_delays = str(plan_data.get("hop_delays", ""))
        if not args.chain:
            print(f"[HO-TRIGGER] ho_plan {plan_path} não possui saltos de handover.", flush=True)
            return 0

    ue_log_map: dict[int, Path] = {}
    if args.ue_logs:
        ue_log_map = {k: Path(v) for k, v in parse_kv_map(args.ue_logs).items()}
    elif args.ues_json:
        ues_doc = json.loads(Path(args.ues_json).read_text(encoding="utf-8"))
        for raw_u in ues_doc.get("ues", []):
            uidx = int(raw_u["ue_idx"])
            ue_log_map[uidx] = Path(f"/tmp/ntn5g/oaiue_ue{uidx}_stdout.log")

    if args.chain:
        hops = parse_chain(args.chain)
        ws_map = parse_kv_map(args.ws_urls)
        log_map = {k: Path(v) for k, v in parse_kv_map(args.gnb_logs).items()}
        hop_delays = [float(x.strip()) for x in args.hop_delays.split(",") if x.strip()]

        if len(ue_log_map) >= 2:
            tpl_src = args.trigger_template or args.trigger_files
            trig_templates = [p.strip() for p in tpl_src.split(",") if p.strip()]
            return await run_multi_ue(args, hops, ws_map, log_map, ue_log_map, trig_templates, hop_delays)

        trig_files = [Path(p.strip()) for p in args.trigger_files.split(",") if p.strip()]
        if len(trig_files) < len(hops):
            print("ERRO: --trigger-files tem menos entradas que --chain.", file=sys.stderr, flush=True)
            return 2

        hop_events: list[dict] = []
        for idx, (src_pci, dst_pci) in enumerate(hops):
            delay_s = hop_delays[idx] if idx < len(hop_delays) else args.delay_s
            ev = await execute_one_hop(
                serving_pci=src_pci,
                target_pci=dst_pci,
                ws_url=ws_map[src_pci],
                gnb_log=log_map[src_pci],
                gnb2_log=log_map.get(dst_pci),
                ue_log=args.ue_log,
                plmn=args.plmn,
                tac=args.tac,
                delay_s=delay_s,
                ramp_lead_ms=args.ramp_lead_ms,
                epoch_lead_frames=args.epoch_lead_frames,
                epoch_timeout_s=args.epoch_timeout_s,
                min_fallback_frames=args.min_fallback_frames,
                phase_wait_s=args.phase_wait_s,
                rnti_timeout_s=args.rnti_timeout_s,
                trigger_file=trig_files[idx],
                wait_reconfig=(idx > 0),
                event_driven=args.event_driven,
                event_timeout_ms=args.event_timeout_ms,
            )
            if ev is None:
                return 2
            ev["hop"] = idx + 1
            hop_events.append(ev)
            if args.events_json:
                args.events_json.write_text(
                    json.dumps({"chain": args.chain, "hops": hop_events}, indent=2),
                    encoding="utf-8",
                )
        return 0

    gnb2_path = Path(args.gnb2_log) if args.gnb2_log else None
    ev = await execute_one_hop(
        serving_pci=args.serving_pci,
        target_pci=args.target_pci,
        ws_url=args.ws_url,
        gnb_log=args.gnb_log,
        gnb2_log=gnb2_path,
        ue_log=args.ue_log,
        plmn=args.plmn,
        tac=args.tac,
        delay_s=args.delay_s,
        ramp_lead_ms=args.ramp_lead_ms,
        epoch_lead_frames=args.epoch_lead_frames,
        epoch_timeout_s=args.epoch_timeout_s,
        min_fallback_frames=args.min_fallback_frames,
        phase_wait_s=args.phase_wait_s,
        rnti_timeout_s=args.rnti_timeout_s,
        trigger_file=args.trigger_file,
        wait_reconfig=False,
        event_driven=args.event_driven,
        event_timeout_ms=args.event_timeout_ms,
    )
    if ev is None:
        return 2
    if args.events_json:
        args.events_json.write_text(json.dumps(ev, indent=2), encoding="utf-8")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Disparo XnAP trigger_handover sincronizado com rampa DL (M5/M6).")
    ap.add_argument("--ws-url", default="ws://10.99.0.11:8001")
    ap.add_argument("--gnb-log", type=Path, default=Path("/tmp/ntn5g/gnb_m5_sat1.log"))
    ap.add_argument("--gnb2-log", default="/tmp/ntn5g/gnb_m5_sat2.log", help="Log do gNB2 alvo (vazio desabilita alinhamento)")
    ap.add_argument("--epoch-lead-frames", type=int, default=20, help="Folga mínima de frames até epoch_slot do alvo")
    ap.add_argument("--min-fallback-frames", type=int, default=20, help="Fallback imediato se fase fixa SIB19 estiver em >= N frames")
    ap.add_argument("--phase-wait-s", type=float, default=6.0, help="Espera máxima por deriva 0->+64 antes de usar update fresco com fase curta (s)")
    ap.add_argument("--epoch-timeout-s", type=float, default=15.0, help="Timeout aguardando SIB19 futuro válido no alvo (s)")
    ap.add_argument("--ue-log", type=Path, default=Path("/tmp/ntn5g/oaiue_stdout.log"))
    ap.add_argument("--serving-pci", type=int, default=1)
    ap.add_argument("--target-pci", type=int, default=2)
    ap.add_argument("--plmn", default="00101")
    ap.add_argument("--tac", type=int, default=7)
    ap.add_argument("--delay-s", type=float, default=8.0, help="Tempo de tráfego estável antes do HO (s)")
    ap.add_argument("--ramp-lead-ms", type=float, default=180.0, help="Atraso após trigger_handover antes da rampa (ms)")
    ap.add_argument("--rnti-timeout-s", type=float, default=20.0)
    ap.add_argument("--trigger-file", type=Path, default=Path("/tmp/ntn5g/ho_ramp_start"))
    ap.add_argument("--events-json", type=Path, default=Path("/tmp/ntn5g/ho_events.json"))
    # Modo cadeia (Marco 6: ex.: --chain 1->2,2->3)
    ap.add_argument("--chain", default="", help="Cadeia de handovers, ex.: 1->2,2->3")
    ap.add_argument("--ws-urls", default="", help="Mapa PCI=ws_url, ex.: 1=ws://10.99.0.11:8001,2=ws://10.99.0.12:8001,3=ws://10.99.0.13:8001")
    ap.add_argument("--gnb-logs", default="", help="Mapa PCI=log_path")
    ap.add_argument("--trigger-files", default="", help="Lista de trigger files separados por vírgula")
    ap.add_argument("--hop-delays", default="", help="Lista de delays por salto em segundos separados por vírgula")
    ap.add_argument("--ho-plan", default="", help="ho_plan.json gerado por ran/constellation_gen.py (Marco 7)")
    # Modo Multi-UE (Marco 8)
    ap.add_argument("--ues-json", default="", help="ues.json gerado por ran/ue_gen.py (Marco 8)")
    ap.add_argument("--ue-logs", default="", help="Mapa ue_idx=log_path, ex.: 1=/tmp/ntn5g/oaiue_ue1_stdout.log,2=...")
    ap.add_argument("--ue-stagger-s", type=float, default=2.5, help="Intervalo entre handovers de UEs consecutivos no mesmo salto (s)")
    ap.add_argument("--trigger-template", default="", help="Lista CSV de templates de trigger com {ue}")
    ap.add_argument("--event-driven", action="store_true", help="Dispara rampa ao detectar RRCReconfiguration/reconfigurationWithSync no log do UE (sempre ativo em Multi-UE)")
    ap.add_argument("--event-timeout-ms", type=float, default=120.0, help="Fallback máximo após reply WS aguardando evento do UE (ms)")
    args = ap.parse_args()
    return asyncio.run(run(args))


if __name__ == "__main__":
    raise SystemExit(main())
