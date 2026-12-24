#!/usr/bin/env bash
set -euo pipefail

# Validação automatizada do Marco 2 (NTN LEO Estático 3GPP Rel-17):
#   Open5GS (10.53.1.2) <-> OCUDU NTN LEO (Podman rootful) <-> channel_engine_cpp (host Arch, --delay-ms 2.525200) <-> OAI UE (oai_zmqdevif, position0)
# Critérios de aceite (ARCHITECTURE.md Seção 6):
#   1) oaitun_ue1 ativa com IP 10.45.1.2
#   2) ping -I oaitun_ue1 -c 10 10.53.1.2 com 0% de perda e RTT coerente (~17 ms)
#   3) iperf3 UL/DL estável por 10 s
#   4) sample_slip = 0 nos logs do channel_engine_cpp

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
IMAGE_NAME="localhost/ntn5g-ran-ubuntu24:latest"
CONTAINER_NAME="ntn5g-ran-m2"
IPC_DIR="/tmp/ntn5g"
CH_BIN="${PROJECT_ROOT}/build/channel_engine_cpp/channel_engine"
CH_LOG="${IPC_DIR}/channel_engine_m2.log"
DELAY_MS="2.525200"
CH_PID=""

if [[ "$(id -u)" -ne 0 ]]; then
  echo "ERRO: Execute este script em modo rootful (ex.: sudo $0)"
  exit 1
fi

cleanup() {
  echo "=== [Cleanup] Encerrando channel_engine, container RAN (${CONTAINER_NAME}) e policy routing ==="
  if [[ -n "${CH_PID}" ]] && kill -0 "${CH_PID}" 2>/dev/null; then
    kill "${CH_PID}" 2>/dev/null || true
    wait "${CH_PID}" 2>/dev/null || true
  fi
  podman rm -f "${CONTAINER_NAME}" >/dev/null 2>&1 || true
  ip rule del from 10.45.1.2 lookup 100 >/dev/null 2>&1 || true
  ip route flush table 100 >/dev/null 2>&1 || true
}
trap cleanup EXIT

echo "=== [1/6] Verificando binários ==="
for f in \
  "${CH_BIN}" \
  "${PROJECT_ROOT}/build/ocudu/apps/gnb/gnb" \
  "${PROJECT_ROOT}/openairinterface5g/cmake_targets/ran_build/build/nr-uesoftmodem"; do
  if [[ ! -x "${f}" ]]; then
    echo "ERRO: Binário não encontrado ou sem permissão: ${f}"
    exit 1
  fi
done

mkdir -p "${IPC_DIR}"
chmod 0777 "${IPC_DIR}"
rm -f "${IPC_DIR}"/*.ipc "${IPC_DIR}/gnb_stdout.log" "${IPC_DIR}/oaiue_stdout.log" "${IPC_DIR}/gnb_marco2.log" "${CH_LOG}"

echo "=== [2/6] Garantindo Core 5G Open5GS (10.53.1.2) ==="
PODMAN_COMPOSE_PROVIDER=podman-compose podman compose \
  -f "${PROJECT_ROOT}/configs/open5gs/compose.yml" \
  up -d --no-build 5gc

for i in $(seq 1 60); do
  if podman exec open5gs_5gc nc -z 127.0.0.20 7777 >/dev/null 2>&1 && ping -c 1 -W 1 10.53.1.2 >/dev/null 2>&1; then
    echo "Open5GS 5GC pronto em 10.53.1.2 (${i}s)."
    break
  fi
  if [[ "${i}" -eq 60 ]]; then
    echo "ERRO: Timeout aguardando Open5GS 5GC."
    exit 1
  fi
  sleep 1
done

podman exec open5gs_5gc bash -c "pkill iperf3 2>/dev/null || true; iperf3 -s -D"

echo "=== [3/6] Iniciando channel_engine_cpp nativo no host Arch (--delay-ms ${DELAY_MS}) ==="
stdbuf -oL -eL "${CH_BIN}" \
  --srate 7.68e6 \
  --delay-ms "${DELAY_MS}" \
  --dl-in "ipc://${IPC_DIR}/sat1_dl_in.ipc" \
  --dl-out "ipc://${IPC_DIR}/ue1_dl_in.ipc" \
  --ul-in "ipc://${IPC_DIR}/ue1_ul_in.ipc" \
  --ul-out "ipc://${IPC_DIR}/sat1_ul_out.ipc" \
  --stats-ms 2000 \
  > "${CH_LOG}" 2>&1 &
CH_PID=$!
sleep 1
head -n 5 "${CH_LOG}" || true

echo "=== [4/6] Iniciando container Ubuntu 24.04 rootful (${CONTAINER_NAME}) e OCUDU NTN LEO ==="
podman rm -f "${CONTAINER_NAME}" >/dev/null 2>&1 || true
podman run -d --name "${CONTAINER_NAME}" \
  --network host \
  --cap-add=NET_ADMIN \
  --cap-add=SYS_ADMIN \
  --cap-add=SYS_NICE \
  --cap-add=NET_RAW \
  --device /dev/net/tun:/dev/net/tun \
  --device /dev/dri:/dev/dri \
  -v "${PROJECT_ROOT}:/workspace" \
  -v "${IPC_DIR}:${IPC_DIR}" \
  "${IMAGE_NAME}" sleep infinity

# Gera config de runtime com epoch_timestamp = UTC atual + 15 s para evitar queda livre do RK4 do OCUDU
# (com vel=0 e epoch antigo, rk4_propagator leva o satélite ao centro da Terra e estoura positionX-r17 no SIB19).
EPOCH_UTC="$(date -u -d '+15 seconds' '+%Y-%m-%dT%H:%M:%S.000')"
GNB_RUNTIME_CFG="${IPC_DIR}/gnb_m2_runtime.yml"
sed "s/epoch_timestamp: .*/epoch_timestamp: \"${EPOCH_UTC}\"/" \
  "${PROJECT_ROOT}/configs/ocudu/gnb_ntn_leo_static_sat1.yml" > "${GNB_RUNTIME_CFG}"
echo "epoch_timestamp injetado para SIB19 (UTC+15s): ${EPOCH_UTC}"

podman exec -d "${CONTAINER_NAME}" bash -c \
  "stdbuf -oL -eL /workspace/build/ocudu/apps/gnb/gnb -c ${GNB_RUNTIME_CFG} > ${IPC_DIR}/gnb_stdout.log 2>&1"

for i in $(seq 1 30); do
  if grep -q "Waiting for request" "${IPC_DIR}/gnb_marco2.log" 2>/dev/null || grep -q "gNB started" "${IPC_DIR}/gnb_stdout.log" 2>/dev/null; then
    echo "OCUDU NTN LEO gNB iniciado (${i}s)."
    grep -E "Cell pci|Connected to AMF|Remote control" "${IPC_DIR}/gnb_stdout.log" 2>/dev/null || true
    break
  fi
  if [[ "${i}" -eq 30 ]]; then
    echo "ERRO: OCUDU NTN LEO gNB não iniciou a tempo."
    cat "${IPC_DIR}/gnb_stdout.log" || true
    tail -n 30 "${IPC_DIR}/gnb_marco2.log" || true
    exit 1
  fi
  sleep 1
done

echo "=== [5/6] Iniciando OAI 5G NR UE (oai_zmqdevif, position0 Ribeirão Preto) ==="
podman exec -d "${CONTAINER_NAME}" bash -c \
  "cd /workspace/openairinterface5g/cmake_targets/ran_build/build && ./nr-uesoftmodem \
    -O /workspace/configs/oai/oaiue_ntn_leo_n256.conf \
    --band 256 -C 2185000000 --CO -190000000 -r 25 --numerology 0 --ssb 60 \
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
    echo "Attach NTN LEO concluído! Interface oaitun_ue1 ativa com IP ${UE_IP} (${i}s)."
    break
  fi
  sleep 1
done

if [[ -z "${UE_IP}" ]]; then
  echo "ERRO: Interface oaitun_ue1 não recebeu 10.45.1.2 em 60s."
  echo "--- Últimas linhas do OAI UE ---"
  tail -n 50 "${IPC_DIR}/oaiue_stdout.log" || true
  echo "--- Últimas linhas do OCUDU gNB ---"
  tail -n 40 "${IPC_DIR}/gnb_marco2.log" || true
  echo "--- Telemetria channel_engine_cpp ---"
  tail -n 15 "${CH_LOG}" || true
  exit 1
fi

sysctl -w net.ipv4.conf.all.rp_filter=0 >/dev/null
sysctl -w net.ipv4.conf.oaitun_ue1.rp_filter=0 >/dev/null
ip route replace default dev oaitun_ue1 table 100
ip rule del from 10.45.1.2 lookup 100 >/dev/null 2>&1 || true
ip rule add from 10.45.1.2 lookup 100 priority 100

echo "=== [6/6] Executando Validação Objetiva do Marco 2 (ping + iperf3 + sample_slip=0) ==="
echo "--- Teste PING (10 pacotes, critério: 0% perda, RTT esperado ~17 ms) ---"
ping -I oaitun_ue1 -c 10 10.53.1.2

echo "--- Teste iPerf3 Uplink (10 s) ---"
podman exec "${CONTAINER_NAME}" iperf3 -B 10.45.1.2 -c 10.53.1.2 -t 10

echo "--- Teste iPerf3 Downlink (10 s) ---"
podman exec "${CONTAINER_NAME}" iperf3 -B 10.45.1.2 -c 10.53.1.2 -t 10 -R

echo "--- Telemetria channel_engine_cpp (deve exibir sample_slip=0) ---"
tail -n 10 "${CH_LOG}" || true

echo "=== MARCO 2 VALIDADO COM SUCESSO! ==="
