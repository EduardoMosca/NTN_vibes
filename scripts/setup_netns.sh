#!/usr/bin/env bash
set -euo pipefail

# Configura a topologia de rede da Subfase 3B (Seção 3 de ARCHITECTURE.md):
#   - Namespace `ns-sat-1`:
#       * veth-sat1  (10.53.10.1/24)  <-> veth-sat1-br <-> br-sat-1 <-> tap-sat-1 (ns-3 TapBridge)
#       * veth-mgmt1 (10.99.0.11/24)  <-> veth-mgmt1-h (10.99.0.1/24 no host, fora do ns-3)
#   - Lado Gateway / Open5GS:
#       * tap-gw-1 anexada à bridge Podman da rede `ran` (10.53.1.0/24 onde vive open5gs_5gc = 10.53.1.2)
#       * Rota em open5gs_5gc: 10.53.10.0/24 via 10.53.1.254 (GwNode dentro do ns-3)
#
# Uso:
#   sudo ./scripts/setup_netns.sh up
#   sudo ./scripts/setup_netns.sh up-multi
#   sudo ./scripts/setup_netns.sh up-constellation
#   sudo ./scripts/setup_netns.sh down

ACTION="${1:-up}"
NUM_SATS="${NUM_SATS:-1}"
RAN_IMAGE="${RAN_IMAGE:-localhost/ntn5g-ran-ubuntu24:latest}"
NS_NAME="ns-sat-1"

if [[ "$(id -u)" -ne 0 ]]; then
  echo "ERRO: Execute como root (sudo $0 ${ACTION})"
  exit 1
fi

find_open5gs_bridge() {
  # Descobre a bridge Linux da rede Podman `open5gs_ran` (onde está 10.53.1.1/24)
  ip -4 -o addr show | awk '$4 ~ /^10\.53\.1\.1\// {print $2; exit}'
}

disable_offload() {
  local iface="$1"
  local ns="${2:-}"
  if command -v ethtool >/dev/null 2>&1; then
    if [[ -n "${ns}" ]]; then
      ip netns exec "${ns}" ethtool -K "${iface}" tx off rx off tso off gso off gro off >/dev/null 2>&1 || true
    else
      ethtool -K "${iface}" tx off rx off tso off gso off gro off >/dev/null 2>&1 || true
    fi
  elif podman image exists "${RAN_IMAGE}"; then
    if [[ -n "${ns}" ]]; then
      ip netns exec "${ns}" podman run --rm --network host --cap-add=NET_ADMIN "${RAN_IMAGE}" \
        ethtool -K "${iface}" tx off rx off tso off gso off gro off >/dev/null 2>&1 || true
    else
      podman run --rm --network host --cap-add=NET_ADMIN "${RAN_IMAGE}" \
        ethtool -K "${iface}" tx off rx off tso off gso off gro off >/dev/null 2>&1 || true
    fi
  fi
}

cleanup_netns() {
  echo "=== [netns] Removendo ${NS_NAME}, ns-sat-2, ns-sat-3, bridges e taps ==="
  ip netns del "${NS_NAME}" >/dev/null 2>&1 || true
  ip netns del ns-sat-2 >/dev/null 2>&1 || true
  ip netns del ns-sat-3 >/dev/null 2>&1 || true
  ip link del tap-sat-1 >/dev/null 2>&1 || true
  ip link del tap-sat-2 >/dev/null 2>&1 || true
  ip link del tap-sat-3 >/dev/null 2>&1 || true
  ip link del tap-gw-1 >/dev/null 2>&1 || true
  ip link del br-sat-1 >/dev/null 2>&1 || true
  ip link del br-sat-2 >/dev/null 2>&1 || true
  ip link del br-sat-3 >/dev/null 2>&1 || true
  ip link del veth-sat1-br >/dev/null 2>&1 || true
  ip link del veth-sat2-br >/dev/null 2>&1 || true
  ip link del veth-sat3-br >/dev/null 2>&1 || true
  ip link del veth-mgmt1-h >/dev/null 2>&1 || true
  ip link del veth-mgmt2-h >/dev/null 2>&1 || true
  ip link del veth-mgmt3-h >/dev/null 2>&1 || true
  if podman container exists open5gs_5gc; then
    podman exec open5gs_5gc ip route del 10.53.10.0/24 via 10.53.1.254 >/dev/null 2>&1 || true
    podman exec open5gs_5gc ip route del 10.53.20.0/24 via 10.53.1.254 >/dev/null 2>&1 || true
    podman exec open5gs_5gc ip route del 10.53.30.0/24 via 10.53.1.254 >/dev/null 2>&1 || true
  fi
}

setup_up() {
  cleanup_netns

  local gw_bridge
  gw_bridge="$(find_open5gs_bridge)"
  if [[ -z "${gw_bridge}" ]]; then
    echo "ERRO: Bridge da rede Open5GS (10.53.1.1/24) não encontrada. Suba open5gs_5gc antes."
    exit 1
  fi
  echo "Bridge Open5GS detectada: ${gw_bridge}"

  # 1) Cria namespace ns-sat-1 e loopback
  ip netns add "${NS_NAME}"
  ip netns exec "${NS_NAME}" ip link set lo up

  # 2) Plano de dados/controle 3GPP (N2/N3): veth-sat1 <-> br-sat-1 <-> tap-sat-1
  ip link add veth-sat1 type veth peer name veth-sat1-br
  ip link set veth-sat1 netns "${NS_NAME}"
  ip netns exec "${NS_NAME}" ip addr add 10.53.10.1/24 dev veth-sat1
  ip netns exec "${NS_NAME}" ip link set veth-sat1 up
  ip netns exec "${NS_NAME}" ip route add 10.53.1.0/24 via 10.53.10.254 dev veth-sat1

  ip link add br-sat-1 type bridge stp_state 0 forward_delay 0
  ip link set veth-sat1-br master br-sat-1
  ip link set veth-sat1-br up
  ip tuntap add tap-sat-1 mode tap
  ip link set tap-sat-1 master br-sat-1
  ip link set tap-sat-1 up
  ip link set br-sat-1 up

  # 3) Plano Gateway (Open5GS): tap-gw-1 anexada à bridge do Open5GS
  ip tuntap add tap-gw-1 mode tap
  ip link set tap-gw-1 master "${gw_bridge}"
  ip link set tap-gw-1 up

  # 4) Plano de gerência fora do ns-3 (WebSocket SIB19 ws://10.99.0.11:8001)
  ip link add veth-mgmt1 type veth peer name veth-mgmt1-h
  ip link set veth-mgmt1 netns "${NS_NAME}"
  ip netns exec "${NS_NAME}" ip addr add 10.99.0.11/24 dev veth-mgmt1
  ip netns exec "${NS_NAME}" ip link set veth-mgmt1 up
  ip addr add 10.99.0.1/24 dev veth-mgmt1-h
  ip link set veth-mgmt1-h up
  ip route replace 10.99.0.11/32 dev veth-mgmt1-h

  # 5) Sysctls para roteamento simétrico/assimétrico sem descarte de SCTP/GTP-U
  sysctl -w net.ipv4.ip_forward=1 >/dev/null
  sysctl -w net.ipv4.conf.all.rp_filter=0 >/dev/null
  ip netns exec "${NS_NAME}" sysctl -w net.ipv4.conf.all.rp_filter=0 >/dev/null
  ip netns exec "${NS_NAME}" sysctl -w net.ipv4.conf.veth-sat1.rp_filter=0 >/dev/null
  # Evita que bridge-nf/iptables do host bloqueiem frames L2 passando pelo TapBridge
  ip link set br-sat-1 type bridge nf_call_iptables 0 >/dev/null 2>&1 || true

  # 6) Desabilita checksum offloading para preservar CRC32c do SCTP (N2) atravessando o ns-3
  disable_offload veth-sat1 "${NS_NAME}"
  disable_offload veth-sat1-br
  disable_offload tap-sat-1
  disable_offload tap-gw-1

  # 7) Rota de retorno dentro do open5gs_5gc apontando para GwNode (10.53.1.254) no ns-3
  podman exec open5gs_5gc sysctl -w net.ipv4.conf.all.rp_filter=0 >/dev/null 2>&1 || true
  podman exec open5gs_5gc ip route replace 10.53.10.0/24 via 10.53.1.254

  echo "=== [netns] Topologia pronta ==="
  echo "  ns-sat-1 veth-sat1  = 10.53.10.1/24 (rota 10.53.1.0/24 via 10.53.10.254 -> tap-sat-1)"
  echo "  ns-sat-1 veth-mgmt1 = 10.99.0.11/24 (host: 10.99.0.1/24, fora do ns-3)"
  echo "  tap-gw-1 -> ${gw_bridge} (open5gs_5gc rota 10.53.10.0/24 via 10.53.1.254)"
}

setup_sat2() {
  # Segundo satélite em sub-rede distinta (10.53.20.1/24 -> gw 10.53.20.254) sem conflito ARP
  ip netns add ns-sat-2
  ip netns exec ns-sat-2 ip link set lo up

  ip link add veth-sat2 type veth peer name veth-sat2-br
  ip link set veth-sat2 netns ns-sat-2
  ip netns exec ns-sat-2 ip addr add 10.53.20.1/24 dev veth-sat2
  ip netns exec ns-sat-2 ip link set veth-sat2 up
  ip netns exec ns-sat-2 ip route add 10.53.1.0/24 via 10.53.20.254 dev veth-sat2
  ip netns exec ns-sat-2 ip route add 10.53.10.0/24 via 10.53.20.254 dev veth-sat2
  ip netns exec "${NS_NAME}" ip route add 10.53.20.0/24 via 10.53.10.254 dev veth-sat1

  ip link add br-sat-2 type bridge stp_state 0 forward_delay 0
  ip link set veth-sat2-br master br-sat-2
  ip link set veth-sat2-br up
  ip tuntap add tap-sat-2 mode tap
  ip link set tap-sat-2 master br-sat-2
  ip link set tap-sat-2 up
  ip link set br-sat-2 up
  ip link set br-sat-2 type bridge nf_call_iptables 0 >/dev/null 2>&1 || true

  # Gerência isolada para ws://10.99.0.12:8001
  ip link add veth-mgmt2 type veth peer name veth-mgmt2-h
  ip link set veth-mgmt2 netns ns-sat-2
  ip netns exec ns-sat-2 ip addr add 10.99.0.12/24 dev veth-mgmt2
  ip netns exec ns-sat-2 ip link set veth-mgmt2 up
  ip addr add 10.99.0.2/24 dev veth-mgmt2-h
  ip link set veth-mgmt2-h up
  # Rota /32 evita conflito com veth-mgmt1-h (10.99.0.0/24) para ws://10.99.0.12:8001
  ip route replace 10.99.0.12/32 dev veth-mgmt2-h

  ip netns exec ns-sat-2 sysctl -w net.ipv4.conf.all.rp_filter=0 >/dev/null
  ip netns exec ns-sat-2 sysctl -w net.ipv4.conf.veth-sat2.rp_filter=0 >/dev/null
  disable_offload veth-sat2 ns-sat-2
  disable_offload veth-sat2-br
  disable_offload tap-sat-2

  podman exec open5gs_5gc ip route replace 10.53.20.0/24 via 10.53.1.254
  echo "  ns-sat-2 veth-sat2  = 10.53.20.1/24 (rota 10.53.1.0/24 + 10.53.10.0/24 via 10.53.20.254 -> tap-sat-2)"
  echo "  ns-sat-2 veth-mgmt2 = 10.99.0.12/24 (host: 10.99.0.2/24, fora do ns-3)"
}

setup_sat3() {
  # Terceiro satélite em sub-rede distinta (10.53.30.1/24 -> gw 10.53.30.254) sem conflito ARP
  ip netns add ns-sat-3
  ip netns exec ns-sat-3 ip link set lo up

  ip link add veth-sat3 type veth peer name veth-sat3-br
  ip link set veth-sat3 netns ns-sat-3
  ip netns exec ns-sat-3 ip addr add 10.53.30.1/24 dev veth-sat3
  ip netns exec ns-sat-3 ip link set veth-sat3 up
  ip netns exec ns-sat-3 ip route add 10.53.1.0/24 via 10.53.30.254 dev veth-sat3
  ip netns exec ns-sat-3 ip route add 10.53.10.0/24 via 10.53.30.254 dev veth-sat3
  ip netns exec ns-sat-3 ip route add 10.53.20.0/24 via 10.53.30.254 dev veth-sat3
  ip netns exec "${NS_NAME}" ip route replace 10.53.30.0/24 via 10.53.10.254 dev veth-sat1
  ip netns exec ns-sat-2 ip route replace 10.53.30.0/24 via 10.53.20.254 dev veth-sat2

  ip link add br-sat-3 type bridge stp_state 0 forward_delay 0
  ip link set veth-sat3-br master br-sat-3
  ip link set veth-sat3-br up
  ip tuntap add tap-sat-3 mode tap
  ip link set tap-sat-3 master br-sat-3
  ip link set tap-sat-3 up
  ip link set br-sat-3 up
  ip link set br-sat-3 type bridge nf_call_iptables 0 >/dev/null 2>&1 || true

  # Gerência isolada para ws://10.99.0.13:8001
  ip link add veth-mgmt3 type veth peer name veth-mgmt3-h
  ip link set veth-mgmt3 netns ns-sat-3
  ip netns exec ns-sat-3 ip addr add 10.99.0.13/24 dev veth-mgmt3
  ip netns exec ns-sat-3 ip link set veth-mgmt3 up
  ip addr add 10.99.0.3/24 dev veth-mgmt3-h
  ip link set veth-mgmt3-h up
  ip route replace 10.99.0.13/32 dev veth-mgmt3-h

  ip netns exec ns-sat-3 sysctl -w net.ipv4.conf.all.rp_filter=0 >/dev/null
  ip netns exec ns-sat-3 sysctl -w net.ipv4.conf.veth-sat3.rp_filter=0 >/dev/null
  disable_offload veth-sat3 ns-sat-3
  disable_offload veth-sat3-br
  disable_offload tap-sat-3

  podman exec open5gs_5gc ip route replace 10.53.30.0/24 via 10.53.1.254
  echo "  ns-sat-3 veth-sat3  = 10.53.30.1/24 (rota 10.53.1.0/24 + 10.53.10.0/24 + 10.53.20.0/24 via 10.53.30.254 -> tap-sat-3)"
  echo "  ns-sat-3 veth-mgmt3 = 10.99.0.13/24 (host: 10.99.0.3/24, fora do ns-3)"
}

case "${ACTION}" in
  up)
    setup_up
    if [[ "${NUM_SATS}" -ge 2 ]]; then setup_sat2; fi
    if [[ "${NUM_SATS}" -ge 3 ]]; then setup_sat3; fi
    ;;
  up-multi)
    setup_up && setup_sat2
    if [[ "${NUM_SATS}" -ge 3 ]]; then setup_sat3; fi
    ;;
  up-constellation)
    setup_up && setup_sat2 && setup_sat3
    ;;
  down)     cleanup_netns ;;
  *)        echo "Uso: $0 [up|up-multi|up-constellation|down]"; exit 1 ;;
esac
