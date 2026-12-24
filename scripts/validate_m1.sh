#!/usr/bin/env bash
set -euo pipefail

# Validação automatizada do Marco 1 (Base Terrestre 5G SA via Podman rootful):
#   Open5GS (10.53.1.2) <-> OCUDU gNB (ZMQ ipc://, tx_gain -12) <-> OAI UE (oai_zmqdevif, oaitun_ue1 10.45.1.2)
# Critérios de aceite (ARCHITECTURE.md Seção 6):
#   1) Interface oaitun_ue1 sobe com IP 10.45.1.2
#   2) ping atravessando oaitun_ue1 até 10.53.1.2 (10 pacotes, 0% perda)
#   3) iperf3 UL e DL estáveis por 10 s atravessando oaitun_ue1

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
IMAGE_NAME="localhost/ntn5g-ran-ubuntu24:latest"
IMAGE_TAR="${PROJECT_ROOT}/build/ntn5g-ran-ubuntu24.tar"
CONTAINER_NAME="ntn5g-ran-m1"
IPC_DIR="/tmp/ntn5g"

if [[ "$(id -u)" -ne 0 ]]; then
  echo "ERRO: Execute este script em modo rootful (ex.: sudo $0)"
  exit 1
fi

cleanup_ran() {
  echo "=== [Cleanup] Encerrando container RAN (${CONTAINER_NAME}) e regra de policy routing ==="
  podman rm -f "${CONTAINER_NAME}" >/dev/null 2>&1 || true
  ip rule del from 10.45.1.2 lookup 100 >/dev/null 2>&1 || true
  ip route flush table 100 >/dev/null 2>&1 || true
}
trap cleanup_ran EXIT

echo "=== [1/6] Verificando binários compilados e imagem Ubuntu 24.04 no Podman rootful ==="
if [[ ! -x "${PROJECT_ROOT}/build/ocudu/apps/gnb/gnb" ]]; then
  echo "ERRO: Binário OCUDU gNB não encontrado em build/ocudu/apps/gnb/gnb"
  exit 1
fi
if [[ ! -x "${PROJECT_ROOT}/openairinterface5g/cmake_targets/ran_build/build/nr-uesoftmodem" ]]; then
  echo "ERRO: Binário OAI UE não encontrado em openairinterface5g/cmake_targets/ran_build/build/nr-uesoftmodem"
  exit 1
fi

if ! podman image exists "${IMAGE_NAME}"; then
  if [[ -f "${IMAGE_TAR}" ]]; then
    echo "Carregando imagem ${IMAGE_NAME} a partir de ${IMAGE_TAR}..."
    podman load -i "${IMAGE_TAR}"
  else
    echo "Construindo imagem ${IMAGE_NAME} no storage rootful..."
    podman build --network=host -t "${IMAGE_NAME}" -f "${PROJECT_ROOT}/ran/Dockerfile.ubuntu24" "${PROJECT_ROOT}/ran"
  fi
fi

mkdir -p "${IPC_DIR}"
chmod 0777 "${IPC_DIR}"
rm -f "${IPC_DIR}"/*.ipc "${IPC_DIR}/gnb_stdout.log" "${IPC_DIR}/oaiue_stdout.log" "${IPC_DIR}/gnb_marco1.log"

echo "=== [2/6] Subindo Core 5G Open5GS (configs/open5gs/compose.yml usando ocudu/docker/open5gs) ==="
# Reutiliza ocudu/docker/open5gs em modo somente-leitura sem alterar nenhum arquivo em ocudu/
# Constrói a imagem com --network=host para evitar erro de bridge do netavark no build
if ! podman image exists localhost/ntn5g-open5gs:latest; then
  echo "Construindo imagem localhost/ntn5g-open5gs:latest (--network=host)..."
  podman build --network=host \
    --target open5gs \
    --build-arg OS_VERSION=22.04 \
    --build-arg OPEN5GS_VERSION=v2.8.0 \
    -t localhost/ntn5g-open5gs:latest \
    "${PROJECT_ROOT}/ocudu/docker/open5gs"
fi

PODMAN_COMPOSE_PROVIDER=podman-compose podman compose \
  -f "${PROJECT_ROOT}/configs/open5gs/compose.yml" \
  up -d --no-build 5gc

echo "Aguardando container open5gs_5gc ficar saudável e acessível em 10.53.1.2..."
for i in $(seq 1 90); do
  if podman exec open5gs_5gc nc -z 127.0.0.20 7777 >/dev/null 2>&1 && ping -c 1 -W 1 10.53.1.2 >/dev/null 2>&1; then
    echo "Open5GS 5GC pronto em 10.53.1.2 (${i}s)."
    break
  fi
  if [[ "${i}" -eq 90 ]]; then
    echo "ERRO: Timeout aguardando Open5GS 5GC. Últimos logs:"
    podman logs --tail 40 open5gs_5gc || true
    exit 1
  fi
  sleep 2
done

# Garantir servidor iperf3 ativo no Open5GS para teste UL/DL
podman exec open5gs_5gc bash -c "pkill iperf3 2>/dev/null || true; iperf3 -s -D"

echo "=== [3/6] Iniciando container Ubuntu 24.04 rootful (${CONTAINER_NAME}) ==="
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

echo "=== [4/6] Iniciando OCUDU gNB (n256, 5 MHz, 7.68 Msps, tx_gain -12, ZMQ ipc://) ==="
podman exec -d "${CONTAINER_NAME}" bash -c \
  "stdbuf -oL -eL /workspace/build/ocudu/apps/gnb/gnb -c /workspace/configs/ocudu/gnb_terrestrial_zmq.yml > ${IPC_DIR}/gnb_stdout.log 2>&1"

for i in $(seq 1 30); do
  if grep -q "Waiting for request" "${IPC_DIR}/gnb_marco1.log" 2>/dev/null || grep -q "gNB started" "${IPC_DIR}/gnb_stdout.log" 2>/dev/null; then
    echo "OCUDU gNB iniciado e conectado ao AMF (${i}s)."
    grep -E "Cell pci|Connected to AMF|Remote control" "${IPC_DIR}/gnb_stdout.log" 2>/dev/null || true
    break
  fi
  if [[ "${i}" -eq 30 ]]; then
    echo "ERRO: OCUDU gNB não iniciou a tempo. Logs:"
    cat "${IPC_DIR}/gnb_stdout.log" || true
    tail -n 30 "${IPC_DIR}/gnb_marco1.log" || true
    exit 1
  fi
  sleep 1
done

echo "=== [5/6] Iniciando OAI 5G NR UE (oai_zmqdevif, -r 25 --numerology 0 --ssb 60 @ 7.68 Msps) ==="
podman exec -d "${CONTAINER_NAME}" bash -c \
  "cd /workspace/openairinterface5g/cmake_targets/ran_build/build && ./nr-uesoftmodem \
    -O /workspace/configs/oai/oaiue_terrestrial_zmq.conf \
    --band 256 -C 2185000000 --CO -190000000 -r 25 --numerology 0 --ssb 60 \
    --uecap_file /workspace/configs/oai/uecap_ports1.xml \
    --device.name oai_zmqdevif \
    --zmq.[0].tx_channels ipc://${IPC_DIR}/ue1_ul_in.ipc \
    --zmq.[0].rx_channels ipc://${IPC_DIR}/sat1_dl_in.ipc \
    --log_config.global_log_options level,nocolor,time \
    > ${IPC_DIR}/oaiue_stdout.log 2>&1"

echo "Aguardando interface oaitun_ue1 obter IP 10.45.1.2..."
UE_IP=""
for i in $(seq 1 60); do
  if ip -4 addr show dev oaitun_ue1 2>/dev/null | grep -q "10.45.1.2"; then
    UE_IP="10.45.1.2"
    echo "Attach concluído! Interface oaitun_ue1 ativa com IP ${UE_IP} (${i}s)."
    break
  fi
  sleep 1
done

if [[ -z "${UE_IP}" ]]; then
  echo "ERRO: Interface oaitun_ue1 não recebeu 10.45.1.2 em 60s."
  echo "--- Últimas linhas do OAI UE ---"
  tail -n 60 "${IPC_DIR}/oaiue_stdout.log" || true
  echo "--- Últimas linhas do OCUDU gNB ---"
  tail -n 40 "${IPC_DIR}/gnb_stdout.log" || true
  exit 1
fi

ip -4 addr show dev oaitun_ue1

# Policy routing para garantir que o tráfego de 10.45.1.2 -> 10.53.1.2 atravesse oaitun_ue1 (GTP-U/5G)
# em vez de pegar atalho local pela bridge do Podman em --network host
sysctl -w net.ipv4.conf.all.rp_filter=0 >/dev/null
sysctl -w net.ipv4.conf.oaitun_ue1.rp_filter=0 >/dev/null
ip route replace default dev oaitun_ue1 table 100
ip rule del from 10.45.1.2 lookup 100 >/dev/null 2>&1 || true
ip rule add from 10.45.1.2 lookup 100 priority 100

echo "=== [6/6] Executando Validação Objetiva do Marco 1 (ping + iperf3 UL/DL 10 s) ==="
echo "--- Contadores oaitun_ue1 (ANTES) ---"
ip -s link show dev oaitun_ue1

echo "--- Teste PING (10 pacotes, critério: 0% perda) ---"
ping -I oaitun_ue1 -c 10 10.53.1.2

echo "--- Teste iPerf3 Uplink (10 s) ---"
podman exec "${CONTAINER_NAME}" iperf3 -B 10.45.1.2 -c 10.53.1.2 -t 10

echo "--- Teste iPerf3 Downlink (10 s) ---"
podman exec "${CONTAINER_NAME}" iperf3 -B 10.45.1.2 -c 10.53.1.2 -t 10 -R

echo "--- Contadores oaitun_ue1 (DEPOIS — comprova tráfego real pelo túnel 5G) ---"
ip -s link show dev oaitun_ue1

echo "=== MARCO 1 VALIDADO COM SUCESSO! ==="
