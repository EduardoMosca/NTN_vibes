#!/usr/bin/env bash
set -euo pipefail

# Validação completa do Marco 3 (Subfase 3B):
#   - Open5GS 5GC (10.53.1.2)
#   - ns-3.43 TapBridge (3-hop LEO ISL dinâmico a cada 100 ms: tap-sat-1 <-> tap-gw-1)
#   - OCUDU gNB DENTRO de `ns-sat-1` (N2/N3: 10.53.10.1 via ISL, WS SIB19: 10.99.0.11:8001)
#   - channel_engine_cpp nativo no host Arch (OpenCL 3.0 Intel Arc, --mode leo, --realtime-pace)
#   - sib19_updater.py -> ws://10.99.0.11:8001
#   - OAI 5G NR UE (--cont-fo-comp 2, oaitun_ue1 = 10.45.1.2)
#   - Salva logs/m3_telemetry.csv (timestamp, elevation_deg, slant_range_m, doppler_dl_hz, isl_delay_ms, rtt_ms, dl_loop_us)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BACKEND="${1:-opencl}"
DURATION_S="${DURATION_S:-45}"
BASE_ISL_MS="${BASE_ISL_MS:-10.0}"
AMP_ISL_MS="${AMP_ISL_MS:-4.0}"

RAN_IMAGE="localhost/ntn5g-ran-ubuntu24:latest"
NS3_IMAGE="localhost/ntn5g-ns3-ubuntu24:latest"
NS3_TAR="${PROJECT_ROOT}/build/ntn5g-ns3-ubuntu24.tar"
NS3_CTR="ntn5g-ns3-m3"
GNB_CTR="ntn5g-gnb-sat1"
UE_CTR="ntn5g-ue-m3"
IPC_DIR="/tmp/ntn5g"
LOG_DIR="${PROJECT_ROOT}/logs"
mkdir -p "${LOG_DIR}" "${IPC_DIR}" && chmod 0777 "${IPC_DIR}"

CH_BIN="${PROJECT_ROOT}/build/channel_engine_cpp/channel_engine"
CH_LOG="${IPC_DIR}/channel_engine_m3.log"
TEL_LOG="${IPC_DIR}/telemetry_m3.log"
SIB_LOG="${IPC_DIR}/sib19_updater_m3.log"
TEL_RAW_CSV="${IPC_DIR}/m3_raw_tel.csv"
PING_LOG="${LOG_DIR}/m3_ping.log"
OUT_CSV="${LOG_DIR}/m3_telemetry.csv"
ISL_STATE="${IPC_DIR}/isl_state.json"

TEL_PID=""
CH_PID=""
SIB_PID=""

if [[ "$(id -u)" -ne 0 ]]; then
  echo "ERRO: Execute em modo rootful: sudo $0 [opencl|cpu]"
  exit 1
fi

cleanup() {
  echo "=== [Cleanup] Encerrando processos do Marco 3B ==="
  for pid in "${SIB_PID}" "${CH_PID}" "${TEL_PID}"; do
    if [[ -n "${pid}" ]] && kill -0 "${pid}" 2>/dev/null; then
      kill "${pid}" 2>/dev/null || true
      wait "${pid}" 2>/dev/null || true
    fi
  done
  podman rm -f "${UE_CTR}" "${GNB_CTR}" "${NS3_CTR}" >/dev/null 2>&1 || true
  ip rule del from 10.45.1.2 lookup 100 >/dev/null 2>&1 || true
  ip route flush table 100 >/dev/null 2>&1 || true
  "${SCRIPT_DIR}/setup_netns.sh" down >/dev/null 2>&1 || true
}
trap cleanup EXIT

rm -f "${IPC_DIR}"/*.ipc "${IPC_DIR}/gnb_stdout.log" "${IPC_DIR}/oaiue_stdout.log" \
  "${IPC_DIR}/gnb_marco3b.log" "${CH_LOG}" "${TEL_LOG}" "${SIB_LOG}" "${TEL_RAW_CSV}" \
  "${PING_LOG}" "${ISL_STATE}"

if ! podman image exists "${NS3_IMAGE}"; then
  if [[ -f "${NS3_TAR}" ]]; then
    podman load -i "${NS3_TAR}"
  else
    echo "ERRO: Imagem ${NS3_IMAGE} não encontrada."
    exit 1
  fi
fi

echo "=== [1/7] Garantindo Open5GS 5GC (10.53.1.2) ==="
PODMAN_COMPOSE_PROVIDER=podman-compose podman compose \
  -f "${PROJECT_ROOT}/configs/open5gs/compose.yml" up -d --no-build 5gc
for i in $(seq 1 60); do
  if podman exec open5gs_5gc nc -z 127.0.0.20 7777 >/dev/null 2>&1 && ping -c 1 -W 1 10.53.1.2 >/dev/null 2>&1; then
    echo "Open5GS pronto (${i}s)."
    break
  fi
  sleep 1
done

echo "=== [2/7] Configurando namespace ns-sat-1 + bridges + taps ==="
"${SCRIPT_DIR}/setup_netns.sh" up

echo "=== [3/7] Iniciando ns-3.43 TapBridge (3-hop ISL dinâmico, passo 100 ms) ==="
podman rm -f "${NS3_CTR}" >/dev/null 2>&1 || true
podman run -d --name "${NS3_CTR}" \
  --network host \
  --privileged \
  --device /dev/net/tun:/dev/net/tun \
  -v "${IPC_DIR}:${IPC_DIR}" \
  "${NS3_IMAGE}" \
  --tap-sat=tap-sat-1 --tap-gw=tap-gw-1 \
  --base-isl-ms="${BASE_ISL_MS}" --amp-isl-ms="${AMP_ISL_MS}" --period-s=60 \
  --duration-s="$((DURATION_S + 120))" --state-file="${ISL_STATE}"
sleep 2

echo "=== [4/7] Iniciando publicador orbital LEO (ntn.telemetry.v1 + isl_delay_ms) ==="
python3 "${PROJECT_ROOT}/orbital_hypatia_ns3/leo_telemetry_publisher.py" \
  --endpoint "ipc://${IPC_DIR}/orbital_telemetry.ipc" \
  --source analytic \
  --interval-ms 100 \
  --t-start-s -45 \
  --duration-s "$((DURATION_S + 90))" \
  --gnb-ws "ws://10.99.0.11:8001" \
  --isl-state "${ISL_STATE}" \
  --log-csv "${TEL_RAW_CSV}" \
  --print-first \
  > "${TEL_LOG}" 2>&1 &
TEL_PID=$!
for i in $(seq 1 20); do
  if grep -q "\[INIT\]" "${TEL_LOG}" 2>/dev/null; then break; fi
  sleep 0.2
done
head -n 3 "${TEL_LOG}" || true

INIT_LINE="$(grep "\[INIT\]" "${TEL_LOG}" | head -n 1)"
INIT_DELAY_MS="$(python3 -c "import re; m=re.search(r'delay_us=([0-9.]+)', '${INIT_LINE}'); print(f'{float(m.group(1))/1000.0:.6f}')")"
INIT_POS="$(python3 -c "import re; m=re.search(r'pos=\(([^)]+)\)', '${INIT_LINE}'); print(m.group(1))")"
INIT_VEL="$(python3 -c "import re; m=re.search(r'vel=\(([^)]+)\)', '${INIT_LINE}'); print(m.group(1))")"
IFS=',' read -r PX PY PZ <<< "${INIT_POS}"
IFS=',' read -r VX VY VZ <<< "${INIT_VEL}"
EPOCH_UTC="$(date -u '+%Y-%m-%dT%H:%M:%S.000')"

GNB_RUNTIME_CFG="${IPC_DIR}/gnb_m3b_runtime.yml"
python3 - <<PY
from pathlib import Path
txt = Path("${PROJECT_ROOT}/configs/ocudu/gnb_ntn_leo_m3b_sat1.yml").read_text()
txt = txt.replace('epoch_timestamp: "2026-12-24T07:00:00.000"', 'epoch_timestamp: "${EPOCH_UTC}"')
txt = txt.replace('pos_x: 4402751', 'pos_x: ${PX}')
txt = txt.replace('pos_y: -4559182', 'pos_y: ${PY}')
txt = txt.replace('pos_z: -2910651', 'pos_z: ${PZ}')
txt = txt.replace('vel_x: 0', 'vel_x: ${VX}')
txt = txt.replace('vel_y: 0', 'vel_y: ${VY}')
txt = txt.replace('vel_z: 0', 'vel_z: ${VZ}')
Path("${GNB_RUNTIME_CFG}").write_text(txt)
PY

echo "=== [5/7] Iniciando channel_engine_cpp (--mode leo --backend ${BACKEND} --realtime-pace) ==="
stdbuf -oL -eL "${CH_BIN}" \
  --mode leo \
  --backend "${BACKEND}" \
  --realtime-pace \
  --srate 7.68e6 \
  --delay-ms "${INIT_DELAY_MS}" \
  --max-delay-ms 12.0 \
  --telemetry "ipc://${IPC_DIR}/orbital_telemetry.ipc" \
  --kernel "${PROJECT_ROOT}/channel_engine_cpp/kernels/ntn_channel.cl" \
  --stats-ms 1000 \
  > "${CH_LOG}" 2>&1 &
CH_PID=$!
sleep 1
head -n 6 "${CH_LOG}" || true

echo "=== [6/7] Iniciando OCUDU gNB DENTRO de ns-sat-1 + sib19_updater.py (ws://10.99.0.11:8001) ==="
podman rm -f "${GNB_CTR}" "${UE_CTR}" >/dev/null 2>&1 || true
podman run -d --name "${GNB_CTR}" \
  --network="ns:/run/netns/ns-sat-1" \
  --cap-add=NET_ADMIN --cap-add=SYS_ADMIN --cap-add=SYS_NICE --cap-add=NET_RAW \
  -v "${PROJECT_ROOT}:/workspace" -v "${IPC_DIR}:${IPC_DIR}" \
  "${RAN_IMAGE}" \
  bash -c "stdbuf -oL -eL /workspace/build/ocudu/apps/gnb/gnb -c ${GNB_RUNTIME_CFG} > ${IPC_DIR}/gnb_stdout.log 2>&1"

for i in $(seq 1 30); do
  if grep -q "Waiting for request" "${IPC_DIR}/gnb_marco3b.log" 2>/dev/null; then
    echo "OCUDU gNB (em ns-sat-1) conectado ao AMF via ns-3 ISL (${i}s)."
    break
  fi
  if [[ "${i}" -eq 30 ]]; then
    echo "ERRO: OCUDU gNB em ns-sat-1 não iniciou a tempo."
    cat "${IPC_DIR}/gnb_stdout.log" || true
    podman logs --tail 20 "${NS3_CTR}" || true
    exit 1
  fi
  sleep 1
done

python3 "${PROJECT_ROOT}/ran/sib19_updater.py" \
  --telemetry "ipc://${IPC_DIR}/orbital_telemetry.ipc" \
  --ws-url "ws://10.99.0.11:8001" \
  --satellite-idx 0 \
  --period-s 5.0 \
  > "${SIB_LOG}" 2>&1 &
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
  -v "${PROJECT_ROOT}:/workspace" -v "${IPC_DIR}:${IPC_DIR}" \
  "${RAN_IMAGE}" \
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

UE_IP=""
for i in $(seq 1 60); do
  if ip -4 addr show dev oaitun_ue1 2>/dev/null | grep -q "10.45.1.2"; then
    UE_IP="10.45.1.2"
    echo "Attach Marco 3B (N2/N3 via ns-3 ISL!) concluído em ${i}s! oaitun_ue1 = ${UE_IP}"
    break
  fi
  sleep 1
done

if [[ -z "${UE_IP}" ]]; then
  echo "ERRO: oaitun_ue1 não obteve 10.45.1.2 em 60s."
  grep -E "NG Setup|PRACH|PUSCH|RRC|NGAP|PDU|Release" "${IPC_DIR}/gnb_marco3b.log" 2>/dev/null | tail -n 30 || true
  tail -n 25 "${IPC_DIR}/oaiue_stdout.log" || true
  tail -n 15 "${SIB_LOG}" || true
  tail -n 15 "${CH_LOG}" || true
  podman logs --tail 15 "${NS3_CTR}" || true
  exit 1
fi

sysctl -w net.ipv4.conf.all.rp_filter=0 >/dev/null
sysctl -w net.ipv4.conf.oaitun_ue1.rp_filter=0 >/dev/null
ip route replace default dev oaitun_ue1 table 100
ip rule del from 10.45.1.2 lookup 100 >/dev/null 2>&1 || true
ip rule add from 10.45.1.2 lookup 100 priority 100

echo "=== [7/7] Passagem LEO (${DURATION_S} s) — RF OpenCL + ns-3 ISL dinâmico + SIB19 ao vivo ==="
LC_ALL=C ping -D -I oaitun_ue1 -i 1 -c "${DURATION_S}" 10.53.1.2 | tee "${PING_LOG}"

# Consolida logs/m3_telemetry.csv: timestamp, elevation_deg, slant_range_m, doppler_dl_hz, isl_delay_ms, rtt_ms, dl_loop_us
python3 - <<PY
import csv, re
from pathlib import Path

tel_rows = []
with open("${TEL_RAW_CSV}", encoding="utf-8") as f:
    for r in csv.DictReader(f):
        tel_rows.append(r)

dl_loops = re.findall(r"dl_loop_us\(avg/max\)=([0-9]+)/", Path("${CH_LOG}").read_text())
dl_loop_avg = dl_loops[-1] if dl_loops else "0"

pings = []
for line in Path("${PING_LOG}").read_text().splitlines():
    m = re.search(r"\[([0-9.]+)\].*(?:time|tempo)=([0-9.]+)\s*ms", line)
    if m:
        pings.append((float(m.group(1)) * 1000.0, float(m.group(2))))

with open("${OUT_CSV}", "w", encoding="utf-8", newline="") as f:
    w = csv.writer(f)
    w.writerow(["timestamp", "elevation_deg", "slant_range_m", "doppler_dl_hz", "isl_delay_ms", "rtt_ms", "dl_loop_us"])
    for ts_ms, rtt_ms in pings:
        best = min(tel_rows, key=lambda r: abs(float(r["epoch_ms"]) - ts_ms)) if tel_rows else None
        if best:
            w.writerow([
                f"{ts_ms/1000.0:.3f}",
                best["elevation_deg"],
                best["slant_range_m"],
                best["doppler_dl_hz"],
                best["isl_delay_ms"],
                f"{rtt_ms:.3f}",
                dl_loop_avg,
            ])
print(f"CSV consolidado salvo em ${OUT_CSV} ({len(pings)} linhas).")
PY

echo "--- SIB19 Updater ---"
tail -n 10 "${SIB_LOG}" || true
echo "--- ns-3 ISL ---"
podman logs --tail 10 "${NS3_CTR}" || true
echo "--- channel_engine_cpp ---"
tail -n 10 "${CH_LOG}" || true
echo "=== MARCO 3 (SUBFASE 3B) CONCLUÍDO ==="
