#!/usr/bin/env bash
set -euo pipefail

# Inicializador L2 VXLAN para container satélite ntn-sat{1..N} (modo Docker rootless).
# Preserva o mesmo endereçamento e rotas multi-hop do modo Podman netns:
#   SAT i -> 10.53.${i}0.1/24 (gateway ns-3: 10.53.${i}0.254)
#   Gerência WebSocket (:8001) permanece isolada na rede ntn-mgmt (10.99.0.1${i}).

SAT_ID="${SAT_ID:?Defina SAT_ID (1..N)}"
NUM_SATS="${NUM_SATS:-3}"
UNDERLAY_PREFIX="${UNDERLAY_PREFIX:-172.30.0}"
LOCAL_IP="${UNDERLAY_PREFIX}.$((10 + SAT_ID))"
NS3_IP="${NS3_UNDERLAY_IP:-${UNDERLAY_PREFIX}.2}"
VXLAN_PORT="${VXLAN_PORT:-4789}"
VXLAN_MTU="${VXLAN_MTU:-1450}"
VNI="$((100 + SAT_ID))"
VXLAN_IF="vxlan-sat${SAT_ID}"
SAT_SUBNET="10.53.$((10 * SAT_ID))"

UNDERLAY_DEV="$(ip -4 -o addr show | awk -v pfx="${UNDERLAY_PREFIX}." 'index($4, pfx) == 1 {print $2; exit}')"
if [[ -z "${UNDERLAY_DEV}" ]]; then
  echo "ERRO [ntn-sat${SAT_ID}]: Interface underlay (${UNDERLAY_PREFIX}.x) não encontrada." >&2
  ip -4 addr show >&2
  exit 1
fi

ip link del "${VXLAN_IF}" >/dev/null 2>&1 || true
ip link add "${VXLAN_IF}" type vxlan id "${VNI}" \
  remote "${NS3_IP}" local "${LOCAL_IP}" dev "${UNDERLAY_DEV}" dstport "${VXLAN_PORT}"
ip link set "${VXLAN_IF}" mtu "${VXLAN_MTU}"
ip addr add "${SAT_SUBNET}.1/24" dev "${VXLAN_IF}"
ip link set "${VXLAN_IF}" up

if command -v ethtool >/dev/null 2>&1; then
  ethtool -K "${VXLAN_IF}" tx off rx off tso off gso off gro off >/dev/null 2>&1 || true
fi

# Rota para Open5GS 5GC (10.53.1.0/24) atravessando os ISLs no ns-3.43
ip route replace 10.53.1.0/24 via "${SAT_SUBNET}.254" dev "${VXLAN_IF}"

# Rotas inter-satélite (XnAP via ISL) para todos os outros satélites da constelação
for j in $(seq 1 "${NUM_SATS}"); do
  if [[ "${j}" -ne "${SAT_ID}" ]]; then
    ip route replace "10.53.$((10 * j)).0/24" via "${SAT_SUBNET}.254" dev "${VXLAN_IF}"
  fi
done

echo "[ntn-sat${SAT_ID}] ${VXLAN_IF}=${SAT_SUBNET}.1/24 (vni=${VNI} via ${UNDERLAY_DEV} ${LOCAL_IP} -> ns3 ${NS3_IP})"

if [[ $# -eq 0 ]]; then
  exec sleep infinity
else
  exec "$@"
fi
