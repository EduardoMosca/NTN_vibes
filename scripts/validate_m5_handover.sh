#!/usr/bin/env bash
set -euo pipefail

# Validação do Marco 5 — Handover XnAP Real (Event A3, PCI=1 -> PCI=2) sobre ISL ns-3.43
#   - Same-frequency (n256, dl_arfcn=437000, ssb_arfcn=437090)
#   - channel_engine_cpp (--mode multi-leo --backend opencl --ho-gain-profile):
#       t_ue = 0..12s  -> w=(0.85, 0.15) (+15.1 dB em PCI=1 p/ attach limpo)
#       t_ue = 12..28s -> rampa cosseno suave até (0.15, 0.85) (+15.1 dB em PCI=2)
#       t_ue >= 28s    -> estabilidade pós-HO em PCI=2
#   - ping -i 0.1 (10 Hz) para medir Handover Interruption Time (HIT) com resolução de 100 ms.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BACKEND="${1:-opencl}"
PING_COUNT="${PING_COUNT:-500}"      # 500 x 0.1 s = ~50 s
HO_HOLD_S="${HO_HOLD_S:-12.0}"
HO_RAMP_S="${HO_RAMP_S:-16.0}"
BASE_ISL_MS="${BASE_ISL_MS:-10.0}"
AMP_ISL_MS="${AMP_ISL_MS:-4.0}"

RAN_IMAGE="localhost/ntn5g-ran-ubuntu24:latest"
NS3_IMAGE="localhost/ntn5g-ns3-ubuntu24:latest"
NS3_TAR="${PROJECT_ROOT}/build/ntn5g-ns3-ubuntu24.tar"
NS3_CTR="ntn5g-ns3-m5"
GNB1_CTR="ntn5g-gnb-m5-sat1"
GNB2_CTR="ntn5g-gnb-m5-sat2"
UE_CTR="ntn5g-ue-m5"
IPC_DIR="/tmp/ntn5g"
LOG_DIR="${PROJECT_ROOT}/logs"
mkdir -p "${LOG_DIR}" "${IPC_DIR}" && chmod 0777 "${IPC_DIR}"

CH_BIN="${PROJECT_ROOT}/build/channel_engine_cpp/channel_engine"
CH_LOG="${IPC_DIR}/channel_engine_m5.log"
TEL_LOG="${IPC_DIR}/telemetry_m5.log"
SIB_LOG="${IPC_DIR}/sib19_updater_m5.log"
TEL_RAW_CSV="${IPC_DIR}/m5_raw_tel.csv"
PING_LOG="${LOG_DIR}/m5_ping.log"
OUT_CSV="${LOG_DIR}/m5_handover_telemetry.csv"
ISL_STATE="${IPC_DIR}/isl_state.json"

TEL_PID=""
CH_PID=""
SIB_PID=""

if [[ "$(id -u)" -ne 0 ]]; then
  echo "ERRO: Execute em modo rootful: sudo $0 [opencl|cpu]"
  exit 1
fi

cleanup() {
  echo "=== [Cleanup] Encerrando processos do Marco 5 ==="
  for pid in "${SIB_PID}" "${CH_PID}" "${TEL_PID}"; do
    if [[ -n "${pid}" ]] && kill -0 "${pid}" 2>/dev/null; then
      kill "${pid}" 2>/dev/null || true
      wait "${pid}" 2>/dev/null || true
    fi
  done
  podman rm -f "${UE_CTR}" "${GNB1_CTR}" "${GNB2_CTR}" "${NS3_CTR}" >/dev/null 2>&1 || true
  ip rule del from 10.45.1.2 lookup 100 >/dev/null 2>&1 || true
  ip route flush table 100 >/dev/null 2>&1 || true
  "${SCRIPT_DIR}/setup_netns.sh" down >/dev/null 2>&1 || true
}
trap cleanup EXIT

rm -f "${IPC_DIR}"/*.ipc "${IPC_DIR}/gnb1_stdout.log" "${IPC_DIR}/gnb2_stdout.log" \
  "${IPC_DIR}/gnb_m5_sat1.log" "${IPC_DIR}/gnb_m5_sat2.log" "${IPC_DIR}/oaiue_stdout.log" \
  "${CH_LOG}" "${TEL_LOG}" "${SIB_LOG}" "${TEL_RAW_CSV}" "${PING_LOG}" "${ISL_STATE}"

if [[ -f "${NS3_TAR}" ]]; then
  podman load -i "${NS3_TAR}" >/dev/null
fi

echo "=== [1/7] Garantindo Open5GS 5GC (10.53.1.2) ==="
PODMAN_COMPOSE_PROVIDER=podman-compose podman compose \
  -f "${PROJECT_ROOT}/configs/open5gs/compose.yml" up -d --no-build 5gc
for i in $(seq 1 60); do
  if podman exec open5gs_5gc nc -z 127.0.0.20 7777 >/dev/null 2>&1; then break; fi
  sleep 1
done

echo "=== [2/7] Configurando ns-sat-1 (10.53.10.1) + ns-sat-2 (10.53.20.1) ==="
"${SCRIPT_DIR}/setup_netns.sh" up-multi

echo "=== [3/7] Iniciando ns-3.43 TapBridge dual-sat (tap-sat-1 + tap-sat-2 + tap-gw-1) ==="
podman rm -f "${NS3_CTR}" >/dev/null 2>&1 || true
podman run -d --name "${NS3_CTR}" \
  --network host \
  --privileged \
  --device /dev/net/tun:/dev/net/tun \
  -v "${IPC_DIR}:${IPC_DIR}" \
  "${NS3_IMAGE}" \
  --tap-sat=tap-sat-1 --tap-sat2=tap-sat-2 --tap-gw=tap-gw-1 \
  --base-isl-ms="${BASE_ISL_MS}" --amp-isl-ms="${AMP_ISL_MS}" --period-s=60 \
  --duration-s=220 --state-file="${ISL_STATE}"
sleep 2

echo "=== [4/7] Validando conectividade ISL entre ns-sat-1, ns-sat-2 e Open5GS ==="
ip netns exec ns-sat-1 ping -c 2 -W 2 10.53.20.1
ip netns exec ns-sat-1 ping -c 2 -W 2 10.53.1.2
ip netns exec ns-sat-2 ping -c 2 -W 2 10.53.1.2

echo "=== [5/7] Iniciando telemetria dual-sat + channel_engine_cpp (--ho-gain-profile) ==="
python3 "${PROJECT_ROOT}/orbital_hypatia_ns3/leo_telemetry_publisher.py" \
  --endpoint "ipc://${IPC_DIR}/orbital_telemetry.ipc" \
  --source analytic --multi-sat --sat-sep-s 120 \
  --interval-ms 100 --t-start-s 0 --duration-s 160 \
  --gnb-ws "ws://10.99.0.11:8001" --gnb2-ws "ws://10.99.0.12:8001" \
  --isl-state "${ISL_STATE}" --log-csv "${TEL_RAW_CSV}" --print-first \
  > "${TEL_LOG}" 2>&1 &
TEL_PID=$!
for i in $(seq 1 20); do
  if grep -q "\[INIT-SAT2\]" "${TEL_LOG}" 2>/dev/null; then break; fi
  sleep 0.2
done

EPOCH_UTC="$(date -u '+%Y-%m-%dT%H:%M:%S.000')"
RUN_START_ISO="$(date -u '+%Y-%m-%dT%H:%M:%SZ')"
INIT_LINE="$(grep "\[INIT\]" "${TEL_LOG}" | head -n 1)"
INIT2_LINE="$(grep "\[INIT-SAT2\]" "${TEL_LOG}" | head -n 1)"
INIT_DELAY_MS="$(python3 -c "import re; m=re.search(r'delay_us=([0-9.]+)', '${INIT_LINE}'); print(f'{float(m.group(1))/1000.0:.6f}')")"
INIT_POS="$(python3 -c "import re; m=re.search(r'pos=\(([^)]+)\)', '${INIT_LINE}'); print(m.group(1))")"
INIT_VEL="$(python3 -c "import re; m=re.search(r'vel=\(([^)]+)\)', '${INIT_LINE}'); print(m.group(1))")"
INIT2_POS="$(python3 -c "import re; m=re.search(r'pos=\(([^)]+)\)', '${INIT2_LINE}'); print(m.group(1))")"
INIT2_VEL="$(python3 -c "import re; m=re.search(r'vel=\(([^)]+)\)', '${INIT2_LINE}'); print(m.group(1))")"
IFS=',' read -r PX1 PY1 PZ1 <<< "${INIT_POS}"
IFS=',' read -r VX1 VY1 VZ1 <<< "${INIT_VEL}"
IFS=',' read -r PX2 PY2 PZ2 <<< "${INIT2_POS}"
IFS=',' read -r VX2 VY2 VZ2 <<< "${INIT2_VEL}"

python3 - <<PY
from pathlib import Path
for sat, px, py, pz, vx, vy, vz in [
    ("sat1", "${PX1}", "${PY1}", "${PZ1}", "${VX1}", "${VY1}", "${VZ1}"),
    ("sat2", "${PX2}", "${PY2}", "${PZ2}", "${VX2}", "${VY2}", "${VZ2}"),
]:
    txt = Path(f"${PROJECT_ROOT}/configs/ocudu/gnb_ntn_leo_m5_{sat}.yml").read_text()
    txt = txt.replace('epoch_timestamp: "2026-12-24T07:00:00.000"', 'epoch_timestamp: "${EPOCH_UTC}"')
    txt = txt.replace('pos_x: 4402751', f'pos_x: {px}')
    txt = txt.replace('pos_y: -4559182', f'pos_y: {py}')
    txt = txt.replace('pos_z: -2910651', f'pos_z: {pz}')
    txt = txt.replace('vel_x: 0', f'vel_x: {vx}')
    txt = txt.replace('vel_y: 0', f'vel_y: {vy}')
    txt = txt.replace('vel_z: 0', f'vel_z: {vz}')
    Path(f"${IPC_DIR}/gnb_m5_{sat}_rt.yml").write_text(txt)
PY

stdbuf -oL -eL "${CH_BIN}" \
  --mode multi-leo --backend "${BACKEND}" --realtime-pace \
  --ho-gain-profile --ho-hold-s "${HO_HOLD_S}" --ho-ramp-s "${HO_RAMP_S}" \
  --srate 7.68e6 --delay-ms "${INIT_DELAY_MS}" --max-delay-ms 12.0 \
  --telemetry "ipc://${IPC_DIR}/orbital_telemetry.ipc" \
  --kernel "${PROJECT_ROOT}/channel_engine_cpp/kernels/ntn_channel.cl" \
  --stats-ms 1000 > "${CH_LOG}" 2>&1 &
CH_PID=$!
sleep 1

echo "=== [6/7] Subindo gNB1 (PCI=1, Event A3) + gNB2 (PCI=2) + sib19_updater multi-sat ==="
podman run -d --name "${GNB1_CTR}" \
  --network="ns:/run/netns/ns-sat-1" \
  --cap-add=NET_ADMIN --cap-add=SYS_ADMIN --cap-add=SYS_NICE --cap-add=NET_RAW \
  -v "${PROJECT_ROOT}:/workspace" -v "${IPC_DIR}:${IPC_DIR}" "${RAN_IMAGE}" \
  bash -c "stdbuf -oL -eL /workspace/build/ocudu/apps/gnb/gnb -c ${IPC_DIR}/gnb_m5_sat1_rt.yml > ${IPC_DIR}/gnb1_stdout.log 2>&1"

podman run -d --name "${GNB2_CTR}" \
  --network="ns:/run/netns/ns-sat-2" \
  --cap-add=NET_ADMIN --cap-add=SYS_ADMIN --cap-add=SYS_NICE --cap-add=NET_RAW \
  -v "${PROJECT_ROOT}:/workspace" -v "${IPC_DIR}:${IPC_DIR}" "${RAN_IMAGE}" \
  bash -c "stdbuf -oL -eL /workspace/build/ocudu/apps/gnb/gnb -c ${IPC_DIR}/gnb_m5_sat2_rt.yml > ${IPC_DIR}/gnb2_stdout.log 2>&1"

for i in $(seq 1 30); do
  if grep -q "Waiting for request" "${IPC_DIR}/gnb_m5_sat1.log" 2>/dev/null && \
     grep -q "Waiting for request" "${IPC_DIR}/gnb_m5_sat2.log" 2>/dev/null; then
    echo "Ambos os gNBs M5 (PCI=1 <-> PCI=2 com Event A3) prontos (${i}s)!"
    break
  fi
  if [[ "${i}" -eq 30 ]]; then
    echo "ERRO: gNB1/gNB2 M5 não iniciaram em 30s (cheque parser YAML mobility/f1ap)."
    tail -n 25 "${IPC_DIR}/gnb1_stdout.log" || true
    tail -n 25 "${IPC_DIR}/gnb2_stdout.log" || true
    exit 1
  fi
  sleep 1
done

echo "--- Open5GS AMF (Number of gNBs) ---"
podman logs --since "${RUN_START_ISO}" open5gs_5gc 2>&1 | grep -E "gNB|Number of gNB|10\.53\.(10|20)" || true

python3 "${PROJECT_ROOT}/ran/sib19_updater.py" \
  --telemetry "ipc://${IPC_DIR}/orbital_telemetry.ipc" \
  --ws-url "ws://10.99.0.11:8001" --ws2-url "ws://10.99.0.12:8001" \
  --satellite-idx 0 --period-s 5.0 > "${SIB_LOG}" 2>&1 &
SIB_PID=$!

LIVE_DOPPLER_DL="$(python3 -c "
import re, pathlib
m = re.findall(r'doppler_dl=([+-]?[0-9.]+)Hz', pathlib.Path('${TEL_LOG}').read_text())
print(m[-1] if m else '0')
")"

podman run -d --name "${UE_CTR}" \
  --network host \
  --cap-add=NET_ADMIN --cap-add=SYS_ADMIN --cap-add=SYS_NICE --cap-add=NET_RAW \
  --device /dev/net/tun:/dev/net/tun --device /dev/dri:/dev/dri \
  -v "${PROJECT_ROOT}:/workspace" -v "${IPC_DIR}:${IPC_DIR}" "${RAN_IMAGE}" \
  bash -c "cd /workspace/openairinterface5g/cmake_targets/ran_build/build && ./nr-uesoftmodem \
    -O /workspace/configs/oai/oaiue_ntn_leo_n256.conf \
    --band 256 -C 2185000000 --CO -190000000 -r 25 --numerology 0 --ssb 60 \
    --cont-fo-comp 2 --initial-fo ${LIVE_DOPPLER_DL} \
    --uecap_file /workspace/configs/oai/uecap_ports1.xml \
    --device.name oai_zmqdevif \
    --zmq.[0].tx_channels ipc://${IPC_DIR}/ue1_ul_in.ipc \
    --zmq.[0].rx_channels ipc://${IPC_DIR}/ue1_dl_in.ipc \
    --log_config.global_log_options level,nocolor,time \
    > ${IPC_DIR}/oaiue_stdout.log 2>&1"

for i in $(seq 1 60); do
  if ip -4 addr show dev oaitun_ue1 2>/dev/null | grep -q "10.45.1.2"; then
    echo "Attach M5 concluído em ${i}s! oaitun_ue1 = 10.45.1.2"
    break
  fi
  sleep 1
done

if ! ip -4 addr show dev oaitun_ue1 2>/dev/null | grep -q "10.45.1.2"; then
  echo "ERRO: oaitun_ue1 não obteve 10.45.1.2 em 60s."
  tail -n 25 "${IPC_DIR}/oaiue_stdout.log" || true
  tail -n 15 "${CH_LOG}" || true
  exit 1
fi

sysctl -w net.ipv4.conf.all.rp_filter=0 >/dev/null
sysctl -w net.ipv4.conf.oaitun_ue1.rp_filter=0 >/dev/null
ip route replace default dev oaitun_ue1 table 100
ip rule del from 10.45.1.2 lookup 100 >/dev/null 2>&1 || true
ip rule add from 10.45.1.2 lookup 100 priority 100

echo "=== [7/7] Executando ping 10 Hz (${PING_COUNT} x 0.1 s) durante rampa Event A3 ==="
LC_ALL=C ping -D -I oaitun_ue1 -i 0.1 -c "${PING_COUNT}" 10.53.1.2 > "${PING_LOG}" 2>&1 || true
tail -n 5 "${PING_LOG}" || true

echo "--- Eventos XnAP / Handover (gNB1 source PCI=1) ---"
grep -E "MeasurementReport|Handover|handover|SNStatusTransfer|UEContextRelease|RRCReconfiguration|reconfigurationWithSync|Trigger" "${IPC_DIR}/gnb_m5_sat1.log" 2>/dev/null | head -n 40 || true
echo "--- Eventos XnAP / Handover (gNB2 target PCI=2) ---"
grep -E "Handover|handover|SNStatusTransfer|UEContextRelease|RRCReconfiguration|reconfigurationWithSync|PathSwitch" "${IPC_DIR}/gnb_m5_sat2.log" 2>/dev/null | head -n 40 || true
echo "--- Eventos Event A3 / HO / PCI (OAI UE) ---"
grep -E "Initial sync successful|phyCellID|eventA3|TA3|MeasurementReport|reconfigurationWithSync|RRCReconfigurationComplete|T304|handoverFailure" "${IPC_DIR}/oaiue_stdout.log" 2>/dev/null | head -n 40 || true

# Consolida logs/m5_handover_telemetry.csv e calcula HIT (Handover Interruption Time)
python3 - <<PY
import csv, math, re
from pathlib import Path

tel_rows = []
with open("${TEL_RAW_CSV}", encoding="utf-8") as f:
    for r in csv.DictReader(f):
        tel_rows.append(r)

ch_txt = Path("${CH_LOG}").read_text(errors="ignore") if Path("${CH_LOG}").exists() else ""
dl_loops = re.findall(r"dl_loop_us\(avg/max\)=([0-9]+)/", ch_txt)
dl_loop_avg = dl_loops[-1] if dl_loops else "0"

ue_txt = Path("${IPC_DIR}/oaiue_stdout.log").read_text(errors="ignore") if Path("${IPC_DIR}/oaiue_stdout.log").exists() else ""
pcis = re.findall(r"(?:Initial sync successful, PCI:|phyCellID\s+[0-9]+->)\s*([0-9]+)", ue_txt)
active_pci = pcis[-1] if pcis else "0"
print(f"PCIs detectados no OAI UE: {pcis}")

def ho_weights(elapsed_s: float, hold_s: float = float("${HO_HOLD_S}"), ramp_s: float = float("${HO_RAMP_S}"), hi: float = 0.85, lo: float = 0.15):
    if elapsed_s <= hold_s:
        alpha = 0.0
    elif ramp_s <= 0.0 or elapsed_s >= hold_s + ramp_s:
        alpha = 1.0
    else:
        alpha = 0.5 * (1.0 - math.cos(math.pi * (elapsed_s - hold_s) / ramp_s))
    w1 = (1.0 - alpha) * hi + alpha * lo
    w2 = (1.0 - alpha) * lo + alpha * hi
    return w1, w2

pings = []
for line in Path("${PING_LOG}").read_text(errors="ignore").splitlines():
    m = re.search(r"\[([0-9.]+)\].*icmp_seq=([0-9]+).*(?:time|tempo)=([0-9.]+)\s*ms", line)
    if m:
        pings.append((float(m.group(1)), int(m.group(2)), float(m.group(3))))

if len(pings) >= 2:
    gaps_ms = [(pings[i][0] - pings[i - 1][0]) * 1000.0 for i in range(1, len(pings))]
    max_gap_ms = max(gaps_ms)
    seqs = [p[1] for p in pings]
    missing = (max(seqs) - min(seqs) + 1) - len(seqs)
    print(f"HIT estimado (maior gap entre ICMP OK): {max_gap_ms:.1f} ms | seqs ausentes: {missing}")
else:
    print("Poucos pings recebidos para estimar HIT.")

t0_s = pings[0][0] if pings else 0.0
with open("${OUT_CSV}", "w", encoding="utf-8", newline="") as f:
    w = csv.writer(f)
    w.writerow([
        "timestamp", "sat1_elev_deg", "sat2_elev_deg",
        "w1", "w2", "delta_rsrp_db",
        "isl_delay_ms", "active_pci", "rtt_ms", "dl_loop_us",
    ])
    for ts_s, _seq, rtt_ms in pings:
        ts_ms = ts_s * 1000.0
        best = min(tel_rows, key=lambda r: abs(float(r["epoch_ms"]) - ts_ms)) if tel_rows else None
        # Aprox.: ping começa ~4 s após início do fluxo DL (t_ue ≈ ts_s - t0_s + 4.0)
        w1, w2 = ho_weights(ts_s - t0_s + 4.0)
        delta_db = 20.0 * math.log10(max(w2, 1e-6) / max(w1, 1e-6))
        if best:
            w.writerow([
                f"{ts_s:.3f}",
                best["elevation_deg"],
                best.get("sat2_elev_deg", ""),
                f"{w1:.3f}",
                f"{w2:.3f}",
                f"{delta_db:+.2f}",
                best["isl_delay_ms"],
                active_pci,
                f"{rtt_ms:.3f}",
                dl_loop_avg,
            ])
print(f"CSV consolidado salvo em ${OUT_CSV} ({len(pings)} linhas).")
PY

echo "--- channel_engine_cpp (sample_slip deve ser 0) ---"
tail -n 10 "${CH_LOG}" || true
echo "--- SIB19 Updater ---"
tail -n 8 "${SIB_LOG}" || true
echo "=== MARCO 5 FINALIZADO ==="
