#!/usr/bin/env bash
set -euo pipefail

# Wrapper VXLAN para o container ntn-open5gs (sem modificar ocudu/docker/open5gs/).
# Cria vxlan-gw (10.53.1.2/24, VNI 100) apontando para ntn-ns3 (172.30.0.2) e configura
# as rotas de retorno 10.53.${i}0.0/24 via 10.53.1.254 antes de iniciar o Open5GS 5GC.

NUM_SATS="${NUM_SATS:-3}"
UNDERLAY_PREFIX="${UNDERLAY_PREFIX:-172.30.0}"
LOCAL_IP="${OPEN5GS_UNDERLAY_IP:-${UNDERLAY_PREFIX}.10}"
NS3_IP="${NS3_UNDERLAY_IP:-${UNDERLAY_PREFIX}.2}"
VXLAN_PORT="${VXLAN_PORT:-4789}"
VXLAN_MTU="${VXLAN_MTU:-1450}"

UNDERLAY_DEV="$(ip -4 -o addr show | awk -v pfx="${UNDERLAY_PREFIX}." 'index($4, pfx) == 1 {print $2; exit}')"
if [[ -z "${UNDERLAY_DEV}" ]]; then
  echo "ERRO [ntn-open5gs]: Interface underlay (${UNDERLAY_PREFIX}.x) não encontrada." >&2
  ip -4 addr show >&2
  exit 1
fi

ip link del vxlan-gw >/dev/null 2>&1 || true
ip link add vxlan-gw type vxlan id 100 \
  remote "${NS3_IP}" local "${LOCAL_IP}" dev "${UNDERLAY_DEV}" dstport "${VXLAN_PORT}"
ip link set vxlan-gw mtu "${VXLAN_MTU}"
ip addr add 10.53.1.2/24 dev vxlan-gw
ip link set vxlan-gw up

if command -v ethtool >/dev/null 2>&1; then
  ethtool -K vxlan-gw tx off rx off tso off gso off gro off >/dev/null 2>&1 || true
fi

for i in $(seq 1 "${NUM_SATS}"); do
  ip route replace "10.53.$((10 * i)).0/24" via 10.53.1.254 dev vxlan-gw
done

echo "[ntn-open5gs] vxlan-gw=10.53.1.2/24 (vni=100 via ${UNDERLAY_DEV} ${LOCAL_IP} -> ns3 ${NS3_IP}, rotas 1..${NUM_SATS})"

cd /open5gs
if [[ $# -eq 0 ]]; then
  exec ./open5gs_entrypoint.sh 5gc -c open5gs-5gc.yml
else
  exec ./open5gs_entrypoint.sh "$@"
fi
