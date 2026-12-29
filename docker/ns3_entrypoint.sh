#!/usr/bin/env bash
set -euo pipefail

# Entrypoint L2 VXLAN + TapBridge para o container ntn-ns3 (modo Docker rootless, sem sudo no host).
# Cria bridges internas (br-gw-1, br-sat-1..N) ligando túneis VXLAN (ntn-underlay 172.30.0.0/24)
# aos dispositivos TAP (tap-gw-1, tap-sat-1..N) consumidos pelo ns-3.43 TapBridge (UseBridge).

NUM_SATS="${NUM_SATS:-3}"
UNDERLAY_PREFIX="${UNDERLAY_PREFIX:-172.30.0}"
LOCAL_IP="${NS3_UNDERLAY_IP:-${UNDERLAY_PREFIX}.2}"
GW_PEER_IP="${OPEN5GS_UNDERLAY_IP:-${UNDERLAY_PREFIX}.10}"
VXLAN_PORT="${VXLAN_PORT:-4789}"
VXLAN_MTU="${VXLAN_MTU:-1450}"

UNDERLAY_DEV="$(ip -4 -o addr show | awk -v pfx="${UNDERLAY_PREFIX}." 'index($4, pfx) == 1 {print $2; exit}')"
if [[ -z "${UNDERLAY_DEV}" ]]; then
  echo "ERRO [ntn-ns3]: Interface underlay (${UNDERLAY_PREFIX}.x) não encontrada." >&2
  ip -4 addr show >&2
  exit 1
fi

disable_offload() {
  local iface="$1"
  if command -v ethtool >/dev/null 2>&1; then
    ethtool -K "${iface}" tx off rx off tso off gso off gro off >/dev/null 2>&1 || true
  fi
}

setup_vxlan_tap_bridge() {
  local vxlan_if="$1"
  local vni="$2"
  local peer_ip="$3"
  local tap_if="$4"
  local br_if="$5"

  ip link del "${vxlan_if}" >/dev/null 2>&1 || true
  ip link del "${tap_if}" >/dev/null 2>&1 || true
  ip link del "${br_if}" >/dev/null 2>&1 || true

  ip link add "${vxlan_if}" type vxlan id "${vni}" \
    remote "${peer_ip}" local "${LOCAL_IP}" dev "${UNDERLAY_DEV}" dstport "${VXLAN_PORT}"
  ip link set "${vxlan_if}" mtu "${VXLAN_MTU}"

  ip tuntap add "${tap_if}" mode tap
  ip link set "${tap_if}" mtu "${VXLAN_MTU}"

  ip link add "${br_if}" type bridge stp_state 0 forward_delay 0
  ip link set "${br_if}" mtu "${VXLAN_MTU}"
  ip link set "${br_if}" type bridge nf_call_iptables 0 >/dev/null 2>&1 || true

  ip link set "${vxlan_if}" master "${br_if}"
  ip link set "${tap_if}" master "${br_if}"

  ip link set "${vxlan_if}" up
  ip link set "${tap_if}" up
  ip link set "${br_if}" up

  disable_offload "${vxlan_if}"
  disable_offload "${tap_if}"
}

# Gateway / Open5GS: VNI 100 -> tap-gw-1 (10.53.1.254 no ns-3 GwNode)
setup_vxlan_tap_bridge "vxlan-gw" 100 "${GW_PEER_IP}" "tap-gw-1" "br-gw-1"

# Satélites 1..NUM_SATS: VNI 101..100+N -> tap-sat-1..N
for i in $(seq 1 "${NUM_SATS}"); do
  peer_ip="${UNDERLAY_PREFIX}.$((10 + i))"
  setup_vxlan_tap_bridge "vxlan-sat${i}" "$((100 + i))" "${peer_ip}" "tap-sat-${i}" "br-sat-${i}"
done

echo "[ntn-ns3] VXLAN+TapBridge prontos (underlay=${UNDERLAY_DEV} ${LOCAL_IP}, num_sats=${NUM_SATS}, mtu=${VXLAN_MTU})"

exec /opt/ns-3.43/build/scratch/ns3.43-ns3_leo_isl_bridge-optimized "$@"
