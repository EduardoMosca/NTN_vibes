#!/usr/bin/env bash
set -euo pipefail

# Pré-validação isolada do TapBridge + ns-3.43 ISL (Subfase 3B, sem RAN ainda):
# Comprova que pacotes entre `ns-sat-1` (10.53.10.1) e `open5gs_5gc` (10.53.1.2)
# atravessam `tap-sat-1 -> ns-3 (3-hop ISL) -> tap-gw-1` com atraso ISL visível no RTT.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
NS3_IMAGE="localhost/ntn5g-ns3-ubuntu24:latest"
NS3_TAR="${PROJECT_ROOT}/build/ntn5g-ns3-ubuntu24.tar"
NS3_CTR="ntn5g-ns3-test"
IPC_DIR="/tmp/ntn5g"
BASE_ISL_MS="${BASE_ISL_MS:-10.0}"

if [[ "$(id -u)" -ne 0 ]]; then
  echo "ERRO: Execute como root (sudo $0)"
  exit 1
fi

cleanup() {
  podman rm -f "${NS3_CTR}" >/dev/null 2>&1 || true
  "${SCRIPT_DIR}/setup_netns.sh" down >/dev/null 2>&1 || true
}
trap cleanup EXIT

if ! podman image exists "${NS3_IMAGE}"; then
  if [[ -f "${NS3_TAR}" ]]; then
    podman load -i "${NS3_TAR}"
  else
    echo "ERRO: Imagem ${NS3_IMAGE} não encontrada."
    exit 1
  fi
fi

mkdir -p "${IPC_DIR}" && chmod 0777 "${IPC_DIR}"

echo "=== [1/4] Garantindo Open5GS 5GC ==="
PODMAN_COMPOSE_PROVIDER=podman-compose podman compose \
  -f "${PROJECT_ROOT}/configs/open5gs/compose.yml" up -d --no-build 5gc
for i in $(seq 1 30); do
  if podman exec open5gs_5gc nc -z 127.0.0.20 7777 >/dev/null 2>&1; then break; fi
  sleep 1
done

echo "=== [2/4] Configurando ns-sat-1, bridges e taps (setup_netns.sh up) ==="
"${SCRIPT_DIR}/setup_netns.sh" up

echo "=== [3/4] Iniciando ns-3.43 TapBridge (base_isl_ms=${BASE_ISL_MS}, amp=0 para checar RTT exato) ==="
podman rm -f "${NS3_CTR}" >/dev/null 2>&1 || true
podman run -d --name "${NS3_CTR}" \
  --network host \
  --privileged \
  --device /dev/net/tun:/dev/net/tun \
  -v "${IPC_DIR}:${IPC_DIR}" \
  "${NS3_IMAGE}" \
  --tap-sat=tap-sat-1 --tap-gw=tap-gw-1 \
  --base-isl-ms="${BASE_ISL_MS}" --amp-isl-ms=0.0 --duration-s=60

sleep 2
podman logs "${NS3_CTR}" || true

echo "=== [4/4] Captura tcpdump + PING ns-sat-1 (10.53.10.1) -> Open5GS (10.53.1.2) ==="
timeout 6 tcpdump -i tap-sat-1 -n icmp -c 4 > "${IPC_DIR}/tcpdump_sat.log" 2>&1 &
T1=$!
timeout 6 tcpdump -i tap-gw-1 -n icmp -c 4 > "${IPC_DIR}/tcpdump_gw.log" 2>&1 &
T2=$!
sleep 0.5

# RTT esperado ~= 2 * BASE_ISL_MS (~20 ms para base_isl_ms=10.0)
ip netns exec ns-sat-1 ping -c 5 10.53.1.2

wait "${T1}" "${T2}" 2>/dev/null || true
echo "--- tcpdump tap-sat-1 ---"
cat "${IPC_DIR}/tcpdump_sat.log" || true
echo "--- tcpdump tap-gw-1 ---"
cat "${IPC_DIR}/tcpdump_gw.log" || true
echo "=== TESTE ISOLADO TAPBRIDGE CONCLUÍDO ==="
