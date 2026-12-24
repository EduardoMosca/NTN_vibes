#!/usr/bin/env bash
set -euo pipefail

# Validação da Subfase 3A — Passagem LEO Dinâmica + channel_engine_cpp (Farrow + Doppler + OpenCL) + SIB19 ao vivo
# Uso: sudo ./scripts/validate_m3a.sh [opencl|cpu]

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BACKEND="${1:-opencl}"
DURATION_S="${DURATION_S:-45}"
IMAGE_NAME="localhost/ntn5g-ran-ubuntu24:latest"
CONTAINER_NAME="ntn5g-ran-m3a"
IPC_DIR="/tmp/ntn5g"
LOG_DIR="${PROJECT_ROOT}/logs"
mkdir -p "${LOG_DIR}" "${IPC_DIR}"
chmod 0777 "${IPC_DIR}"

CH_BIN="${PROJECT_ROOT}/build/channel_engine_cpp/channel_engine"
CH_LOG="${IPC_DIR}/channel_engine_m3a.log"
TEL_LOG="${IPC_DIR}/telemetry_m3a.log"
SIB_LOG="${IPC_DIR}/sib19_updater_m3a.log"
TEL_CSV="${LOG_DIR}/m3a_telemetry.csv"
PING_LOG="${LOG_DIR}/m3a_ping.log"

TEL_PID=""
CH_PID=""
SIB_PID=""

if [[ "$(id -u)" -ne 0 ]]; then
  echo "ERRO: Execute em modo rootful: sudo $0 [opencl|cpu]"
  exit 1
fi

cleanup() {
  echo "=== [Cleanup] Encerrando processos da Subfase 3A ==="
  for pid in "${SIB_PID}" "${CH_PID}" "${TEL_PID}"; do
    if [[ -n "${pid}" ]] && kill -0 "${pid}" 2>/dev/null; then
      kill "${pid}" 2>/dev/null || true
      wait "${pid}" 2>/dev/null || true
    fi
  done
  podman rm -f "${CONTAINER_NAME}" >/dev/null 2>&1 || true
  ip rule del from 10.45.1.2 lookup 100 >/dev/null 2>&1 || true
  ip route flush table 100 >/dev/null 2>&1 || true
}
trap cleanup EXIT

rm -f "${IPC_DIR}"/*.ipc "${IPC_DIR}/gnb_stdout.log" "${IPC_DIR}/oaiue_stdout.log" \
  "${IPC_DIR}/gnb_marco3a.log" "${CH_LOG}" "${TEL_LOG}" "${SIB_LOG}" "${PING_LOG}"

echo "=== [1/6] Garantindo Open5GS 5GC (10.53.1.2) ==="
PODMAN_COMPOSE_PROVIDER=podman-compose podman compose \
  -f "${PROJECT_ROOT}/configs/open5gs/compose.yml" up -d --no-build 5gc
for i in $(seq 1 60); do
  if podman exec open5gs_5gc nc -z 127.0.0.20 7777 >/dev/null 2>&1 && ping -c 1 -W 1 10.53.1.2 >/dev/null 2>&1; then
    echo "Open5GS pronto (${i}s)."
    break
  fi
  sleep 1
done

echo "=== [2/6] Iniciando publicador orbital LEO (100 ms, t=-45s..+75s, elev > 20°) ==="
python3 "${PROJECT_ROOT}/orbital_hypatia_ns3/leo_telemetry_publisher.py" \
  --endpoint "ipc://${IPC_DIR}/orbital_telemetry.ipc" \
  --source analytic \
  --interval-ms 100 \
  --t-start-s -45 \
  --duration-s 120 \
  --log-csv "${TEL_CSV}" \
  --print-first \
  > "${TEL_LOG}" 2>&1 &
TEL_PID=$!

for i in $(seq 1 20); do
  if grep -q "\[INIT\]" "${TEL_LOG}" 2>/dev/null; then
    break
  fi
  sleep 0.2
done
cat "${TEL_LOG}" | head -n 5

# Extrai estado inicial para injetar no OCUDU e no OAI UE
INIT_LINE="$(grep "\[INIT\]" "${TEL_LOG}" | head -n 1)"
INIT_DELAY_MS="$(python3 -c "import re; m=re.search(r'delay_us=([0-9.]+)', '${INIT_LINE}'); print(f'{float(m.group(1))/1000.0:.6f}')")"
INIT_DOPPLER_DL="$(python3 -c "import re; m=re.search(r'doppler_dl=([+-]?[0-9.]+)Hz', '${INIT_LINE}'); print(m.group(1))")"
INIT_POS="$(python3 -c "import re; m=re.search(r'pos=\(([^)]+)\)', '${INIT_LINE}'); print(m.group(1))")"
INIT_VEL="$(python3 -c "import re; m=re.search(r'vel=\(([^)]+)\)', '${INIT_LINE}'); print(m.group(1))")"
IFS=',' read -r PX PY PZ <<< "${INIT_POS}"
IFS=',' read -r VX VY VZ <<< "${INIT_VEL}"
EPOCH_UTC="$(date -u '+%Y-%m-%dT%H:%M:%S.000')"

GNB_RUNTIME_CFG="${IPC_DIR}/gnb_m3a_runtime.yml"
python3 - <<PY
from pathlib import Path
txt = Path("${PROJECT_ROOT}/configs/ocudu/gnb_ntn_leo_dynamic_sat1.yml").read_text()
txt = txt.replace('epoch_timestamp: "2026-12-24T07:00:00.000"', 'epoch_timestamp: "${EPOCH_UTC}"')
txt = txt.replace('pos_x: 4402751', 'pos_x: ${PX}')
txt = txt.replace('pos_y: -4559182', 'pos_y: ${PY}')
txt = txt.replace('pos_z: -2910651', 'pos_z: ${PZ}')
txt = txt.replace('vel_x: 0', 'vel_x: ${VX}')
txt = txt.replace('vel_y: 0', 'vel_y: ${VY}')
txt = txt.replace('vel_z: 0', 'vel_z: ${VZ}')
Path("${GNB_RUNTIME_CFG}").write_text(txt)
PY

echo "=== [3/6] Iniciando channel_engine_cpp (--mode leo --backend ${BACKEND} --delay-ms ${INIT_DELAY_MS}) ==="
stdbuf -oL -eL "${CH_BIN}" \
  --mode leo \
  --backend "${BACKEND}" \
  --srate 7.68e6 \
  --delay-ms "${INIT_DELAY_MS}" \
  --max-delay-ms 12.0 \
  --telemetry "ipc://${IPC_DIR}/orbital_telemetry.ipc" \
  --kernel "${PROJECT_ROOT}/channel_engine_cpp/kernels/ntn_channel.cl" \
  --stats-ms 2000 \
  > "${CH_LOG}" 2>&1 &
CH_PID=$!
sleep 1
head -n 6 "${CH_LOG}" || true

echo "=== [4/6] Subindo OCUDU gNB (WebSocket :8001) + sib19_updater.py ==="
podman rm -f "${CONTAINER_NAME}" >/dev/null 2>&1 || true
podman run -d --name "${CONTAINER_NAME}" \
  --network host \
  --cap-add=NET_ADMIN --cap-add=SYS_ADMIN --cap-add=SYS_NICE --cap-add=NET_RAW \
  --device /dev/net/tun:/dev/net/tun --device /dev/dri:/dev/dri \
  -v "${PROJECT_ROOT}:/workspace" -v "${IPC_DIR}:${IPC_DIR}" \
  "${IMAGE_NAME}" sleep infinity

podman exec -d "${CONTAINER_NAME}" bash -c \
  "stdbuf -oL -eL /workspace/build/ocudu/apps/gnb/gnb -c ${GNB_RUNTIME_CFG} > ${IPC_DIR}/gnb_stdout.log 2>&1"

for i in $(seq 1 30); do
  if grep -q "Waiting for request" "${IPC_DIR}/gnb_marco3a.log" 2>/dev/null; then
    echo "OCUDU gNB pronto (${i}s)."
    break
  fi
  sleep 1
done

python3 "${PROJECT_ROOT}/ran/sib19_updater.py" \
  --telemetry "ipc://${IPC_DIR}/orbital_telemetry.ipc" \
  --ws-url "ws://127.0.0.1:8001" \
  --satellite-idx 0 \
  --period-s 5.0 \
  > "${SIB_LOG}" 2>&1 &
SIB_PID=$!

# Sincroniza --initial-fo com o Doppler real MAIS RECENTE imediatamente antes de iniciar o OAI UE
LIVE_DOPPLER_DL="$(python3 -c "
import re, pathlib
txt = pathlib.Path('${TEL_LOG}').read_text()
m = re.findall(r'doppler_dl=([+-]?[0-9.]+)Hz', txt)
print(m[-1] if m else '${INIT_DOPPLER_DL}')
")"
echo "=== [5/6] Iniciando OAI UE (--cont-fo-comp 2 --initial-fo ${LIVE_DOPPLER_DL}) ==="
podman exec -d "${CONTAINER_NAME}" bash -c \
  "cd /workspace/openairinterface5g/cmake_targets/ran_build/build && ./nr-uesoftmodem \
    -O /workspace/configs/oai/oaiue_ntn_leo_n256.conf \
    --band 256 -C 2185000000 --CO -190000000 -r 25 --numerology 0 --ssb 60 \
    --cont-fo-comp 2 --initial-fo ${LIVE_DOPPLER_DL} \
    --uecap_file /workspace/configs/oai/uecap_ports1.xml \
    --device.name oai_zmqdevif \
    --zmq.[0].tx_channels ipc://${IPC_DIR}/ue1_ul_in.ipc \
    --zmq.[0].rx_channels ipc://${IPC_DIR}/ue1_dl_in.ipc \
    --log_config.global_log_options level,nocolor,time \
    > ${IPC_DIR}/oaiue_stdout.log 2>&1"

UE_IP=""
for i in $(seq 1 60); do
  if ip -4 addr show dev oaitun_ue1 2>/dev/null | grep -q "10.45.1.2"; then
    UE_IP="10.45.1.2"
    echo "Attach LEO dinâmico concluído em ${i}s! oaitun_ue1 = ${UE_IP}"
    break
  fi
  sleep 1
done

if [[ -z "${UE_IP}" ]]; then
  echo "ERRO: oaitun_ue1 não obteve 10.45.1.2 em 60s."
  echo "--- OCUDU gNB (RACH/PUSCH/RRC/NGAP) ---"
  grep -E "PRACH|PUSCH|RRC|NGAP|PDU|Release|timeout|crc=" "${IPC_DIR}/gnb_marco3a.log" 2>/dev/null | tail -n 30 || true
  echo "--- OAI UE (RACH/NAS) ---"
  tail -n 30 "${IPC_DIR}/oaiue_stdout.log" || true
  echo "--- Open5GS AMF (tail) ---"
  podman logs --tail 20 open5gs_5gc 2>/dev/null || true
  echo "--- SIB19 Updater ---"
  tail -n 15 "${SIB_LOG}" || true
  echo "--- channel_engine_cpp ---"
  tail -n 15 "${CH_LOG}" || true
  exit 1
fi

sysctl -w net.ipv4.conf.all.rp_filter=0 >/dev/null
sysctl -w net.ipv4.conf.oaitun_ue1.rp_filter=0 >/dev/null
ip route replace default dev oaitun_ue1 table 100
ip rule del from 10.45.1.2 lookup 100 >/dev/null 2>&1 || true
ip rule add from 10.45.1.2 lookup 100 priority 100

echo "=== [6/6] Passagem LEO contínua (${DURATION_S} s) — ping 1 Hz + SIB19 ao vivo ==="
ping -I oaitun_ue1 -i 1 -c "${DURATION_S}" 10.53.1.2 | tee "${PING_LOG}"

echo "--- Atualizações SIB19 enviadas via WebSocket :8001 ---"
cat "${SIB_LOG}" | tail -n 15 || true
echo "--- Telemetria channel_engine_cpp (sample_slip deve ser 0) ---"
tail -n 15 "${CH_LOG}" || true
echo "CSV salvo em: ${TEL_CSV} | Ping salvo em: ${PING_LOG}"
echo "=== SUBFASE 3A CONCLUÍDA ==="
