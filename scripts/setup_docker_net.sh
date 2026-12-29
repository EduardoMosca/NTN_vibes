#!/usr/bin/env bash
set -euo pipefail

# Camada de rede e containers rootless via Docker (prefixo exclusivo `ntn-*`) para o servidor Linux + NVIDIA.
# NÃO usa sudo, NÃO cria netns no host, e NUNCA toca em containers/redes sem prefixo `ntn-`.
#
# Uso:
#   ./scripts/setup_docker_net.sh build-images   # Constrói/reutiliza imagens ntn-channel, ntn-ns3, ntn-ran, ntn-open5gs
#   ./scripts/setup_docker_net.sh build-ran      # Compila OCUDU gNB e OAI UE dentro de ntn-ran:latest (-DMARCH=native)
#   ./scripts/setup_docker_net.sh up             # Sobe ntn-underlay, ntn-mgmt, ntn-open5gs, ntn-ns3 e ntn-sat1..N
#   ./scripts/setup_docker_net.sh smoke          # Valida pings multi-hop (0% perda + TTL por salto) e OpenCL clinfo -l
#   ./scripts/setup_docker_net.sh down           # Remove exclusivamente containers/redes ntn-*

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
ACTION="${1:-up}"
ACTION_ARG="${2:-}"

NUM_SATS="${NUM_SATS:-3}"
NUM_UES="${NUM_UES:-1}"
IPC_DIR="${NTN_IPC_DIR:-/tmp/ntn5g}"
UNDERLAY_NET="ntn-underlay"
MGMT_NET="ntn-mgmt"
UNDERLAY_SUBNET="172.30.0.0/24"
UNDERLAY_PREFIX="172.30.0"
MGMT_SUBNET="10.99.0.0/24"

OPEN5GS_IMAGE="${NTN_OPEN5GS_IMAGE:-ntn-open5gs:latest}"
RAN_IMAGE="${NTN_RAN_IMAGE:-ntn-ran:latest}"
NS3_IMAGE="${NTN_NS3_IMAGE:-ntn-ns3:latest}"
CHANNEL_IMAGE="${NTN_CHANNEL_IMAGE:-ntn-channel:latest}"
DOCKER_BUILD_NET="${DOCKER_BUILD_NET:-default}"

BASE_ISL_MS="${BASE_ISL_MS:-10.0}"
AMP_ISL_MS="${AMP_ISL_MS:-0.0}"
NS3_DURATION_S="${NS3_DURATION_S:-260}"
ISL_STATE="${IPC_DIR}/isl_state.json"
TOPOLOGY_JSON="${TOPOLOGY_JSON:-}"
ISL_DELAYS_JSON="${ISL_DELAYS_JSON:-}"

# Pinning opcional de CPU e RTPRIO (vazios/desabilitados por padrão)
NTN_ENABLE_RTPRIO="${NTN_ENABLE_RTPRIO:-0}"
NTN_OPEN5GS_CPUS="${NTN_OPEN5GS_CPUS:-}"
NTN_NS3_CPUS="${NTN_NS3_CPUS:-}"
NTN_SAT1_CPUS="${NTN_SAT1_CPUS:-}"
NTN_SAT2_CPUS="${NTN_SAT2_CPUS:-}"
NTN_SAT3_CPUS="${NTN_SAT3_CPUS:-}"
NTN_CH_CPUS="${NTN_CH_CPUS:-}"

# Permite iniciar ntn-sat1..N em modo "standby" (sleep infinity, padrão para up/smoke) ou "none" (só 5GC + ns-3)
START_SATS="${START_SATS:-1}"

check_docker() {
  if ! command -v docker >/dev/null 2>&1; then
    echo "ERRO: comando 'docker' não encontrado no PATH." >&2
    exit 1
  fi
  if ! docker info >/dev/null 2>&1; then
    echo "ERRO: não foi possível conectar ao daemon Docker (verifique grupo docker / DOCKER_HOST)." >&2
    exit 1
  fi
}

gpu_flags() {
  if docker info --format '{{json .Runtimes}}' 2>/dev/null | grep -q '"nvidia"'; then
    echo "--gpus all -e NVIDIA_VISIBLE_DEVICES=all -e NVIDIA_DRIVER_CAPABILITIES=compute,utility"
  else
    echo "--gpus all -e NVIDIA_VISIBLE_DEVICES=all -e NVIDIA_DRIVER_CAPABILITIES=compute,utility"
  fi
}

cpu_flag_for() {
  local cpus="$1"
  if [[ -n "${cpus}" ]]; then
    echo "--cpuset-cpus=${cpus}"
  fi
}

rtprio_flags() {
  if [[ "${NTN_ENABLE_RTPRIO}" == "1" ]]; then
    echo "--cap-add=SYS_NICE --ulimit rtprio=99"
  fi
}

ensure_ipc_dir() {
  mkdir -p "${IPC_DIR}"
  chmod 0777 "${IPC_DIR}" 2>/dev/null || true
}

ensure_image_from_tar_or_build() {
  local target_tag="$1"
  local legacy_tag="$2"
  local tar_path="$3"
  local build_cmd="$4"

  if docker image inspect "${target_tag}" >/dev/null 2>&1; then
    echo "  [REUSO] Imagem ${target_tag} já presente no Docker local."
    return 0
  fi
  if [[ -n "${legacy_tag}" ]] && docker image inspect "${legacy_tag}" >/dev/null 2>&1; then
    echo "  [RETAG] Reutilizando ${legacy_tag} -> ${target_tag}"
    docker tag "${legacy_tag}" "${target_tag}"
    return 0
  fi
  if [[ -n "${tar_path}" && -f "${tar_path}" ]]; then
    echo "  [LOAD] Carregando ${tar_path} no Docker..."
    local loaded
    loaded="$(docker load -i "${tar_path}" | awk '/Loaded image:/ {print $3}' | tail -n 1)"
    if [[ -n "${loaded}" && "${loaded}" != "${target_tag}" ]]; then
      docker tag "${loaded}" "${target_tag}"
    fi
    if docker image inspect "${target_tag}" >/dev/null 2>&1; then
      echo "  [OK] ${target_tag} pronta a partir de ${tar_path}."
      return 0
    fi
  fi
  echo "  [BUILD] Construindo ${target_tag}..."
  eval "${build_cmd}"
}

build_images() {
  check_docker
  echo "=== [Docker] Verificando/construindo imagens ntn-* ==="

  ensure_image_from_tar_or_build \
    "${CHANNEL_IMAGE}" "" "" \
    "docker build --network='${DOCKER_BUILD_NET}' -t '${CHANNEL_IMAGE}' -f '${PROJECT_ROOT}/docker/Dockerfile.channel' '${PROJECT_ROOT}/docker'"

  # Garante python3-sgp4 em ntn-channel (Marco 7 TLE/SGP4)
  if ! docker run --rm "${CHANNEL_IMAGE}" python3 -c "import sgp4" >/dev/null 2>&1; then
    echo "  [BUILD] Atualizando ${CHANNEL_IMAGE} com python3-sgp4..."
    docker build --network="${DOCKER_BUILD_NET}" -t "${CHANNEL_IMAGE}" -f "${PROJECT_ROOT}/docker/Dockerfile.channel" "${PROJECT_ROOT}/docker"
  fi

  ensure_image_from_tar_or_build \
    "${NS3_IMAGE}" "localhost/ntn5g-ns3-ubuntu24:latest" "${PROJECT_ROOT}/build/ntn5g-ns3-ubuntu24.tar" \
    "docker build --network='${DOCKER_BUILD_NET}' -t '${NS3_IMAGE}' -f '${PROJECT_ROOT}/orbital_hypatia_ns3/Dockerfile.ns3' '${PROJECT_ROOT}/orbital_hypatia_ns3'"

  # Garante que ntn-ns3 tenha suporte a --topology (Marco 7 N-sat ISL graph) via rebuild incremental (~5 s)
  if ! docker run --rm "${NS3_IMAGE}" --help 2>&1 | grep -q -- "--topology"; then
    echo "  [BUILD] Atualizando ${NS3_IMAGE} incrementalmente com --topology / --isl-delays-file..."
    docker build --network="${DOCKER_BUILD_NET}" -t "${NS3_IMAGE}" \
      -f "${PROJECT_ROOT}/docker/Dockerfile.ns3.incremental" \
      "${PROJECT_ROOT}/orbital_hypatia_ns3"
  fi

  ensure_image_from_tar_or_build \
    "${RAN_IMAGE}" "localhost/ntn5g-ran-ubuntu24:latest" "${PROJECT_ROOT}/build/ntn5g-ran-ubuntu24.tar" \
    "docker build --network='${DOCKER_BUILD_NET}' -t '${RAN_IMAGE}' -f '${PROJECT_ROOT}/ran/Dockerfile.ubuntu24' '${PROJECT_ROOT}/ran'"

  ensure_image_from_tar_or_build \
    "${OPEN5GS_IMAGE}" "localhost/ntn5g-open5gs:latest" "" \
    "docker build --network='${DOCKER_BUILD_NET}' -t '${OPEN5GS_IMAGE}' --target open5gs --build-arg OS_VERSION=22.04 --build-arg OPEN5GS_VERSION=v2.8.0 '${PROJECT_ROOT}/ocudu/docker/open5gs'"

  echo "=== [Docker] Imagens ntn-* prontas ==="
  docker images --format "table {{.Repository}}\t{{.Tag}}\t{{.Size}}" | grep -E "^REPOSITORY|^ntn-" || true
}

build_ran() {
  check_docker
  if ! docker image inspect "${RAN_IMAGE}" >/dev/null 2>&1; then
    echo "Imagem ${RAN_IMAGE} ausente; executando build-images primeiro..."
    build_images
  fi
  local jobs="${JOBS:-$(nproc)}"
  mkdir -p "${PROJECT_ROOT}/build" \
    "${PROJECT_ROOT}/openairinterface5g/cmake_targets/ran_build" \
    "${PROJECT_ROOT}/openairinterface5g/cmake_targets/log"
  echo "=== [Docker] Compilando OCUDU gNB + OAI UE dentro de ${RAN_IMAGE} (-j ${jobs}, -DMARCH=native) ==="
  docker run --rm --name ntn-ran-build \
    -v "${PROJECT_ROOT}:/workspace" \
    -v ntn-build:/workspace/build \
    -v ntn-oai-ran-build:/workspace/openairinterface5g/cmake_targets/ran_build \
    -v ntn-oai-log:/workspace/openairinterface5g/cmake_targets/log \
    "${RAN_IMAGE}" \
    bash -c "JOBS=${jobs} /workspace/scripts/build_ran_in_podman.sh all"
}

cleanup_docker_net() {
  check_docker
  echo "=== [Docker] Removendo exclusivamente containers e redes ntn-* ==="
  local ctrs=(ntn-oaiue ntn-channel ntn-ns3 ntn-open5gs)
  local sat_ctrs
  sat_ctrs="$(docker ps -a --format '{{.Names}}' | grep -E '^(ntn-sat[0-9]+|ntn-oaiue-[0-9]+)$' || true)"
  if [[ -n "${sat_ctrs}" ]]; then
    while IFS= read -r sc; do
      [[ -n "${sc}" ]] && ctrs+=("${sc}")
    done <<< "${sat_ctrs}"
  fi
  for c in "${ctrs[@]}"; do
    if docker container inspect "${c}" >/dev/null 2>&1; then
      docker rm -f "${c}" >/dev/null 2>&1 || true
    fi
  done
  for net in "${UNDERLAY_NET}" "${MGMT_NET}"; do
    if docker network inspect "${net}" >/dev/null 2>&1; then
      docker network rm "${net}" >/dev/null 2>&1 || true
    fi
  done
}

setup_networks() {
  if ! docker network inspect "${UNDERLAY_NET}" >/dev/null 2>&1; then
    docker network create --driver bridge --internal --subnet "${UNDERLAY_SUBNET}" "${UNDERLAY_NET}" >/dev/null
  fi
  if ! docker network inspect "${MGMT_NET}" >/dev/null 2>&1; then
    docker network create --driver bridge --internal --subnet "${MGMT_SUBNET}" "${MGMT_NET}" >/dev/null
  fi
}

start_open5gs() {
  docker rm -f ntn-open5gs >/dev/null 2>&1 || true
  local cpu_arg
  cpu_arg="$(cpu_flag_for "${NTN_OPEN5GS_CPUS}")"

  # shellcheck disable=SC2086
  docker run -d --name ntn-open5gs \
    ${cpu_arg} \
    --network "${UNDERLAY_NET}" --ip "${UNDERLAY_PREFIX}.10" \
    --cap-add=NET_ADMIN --cap-add=NET_RAW \
    --device /dev/net/tun:/dev/net/tun \
    --sysctl net.ipv4.ip_forward=1 \
    --sysctl net.ipv4.conf.all.rp_filter=0 \
    --sysctl net.ipv4.conf.default.rp_filter=0 \
    --env-file "${PROJECT_ROOT}/ocudu/docker/open5gs/open5gs.env" \
    -e NUM_SATS="${NUM_SATS}" \
    -e UNDERLAY_PREFIX="${UNDERLAY_PREFIX}" \
    -e SUBSCRIBER_DB=subscriber_db.csv \
    -e OPEN5GS_IP=10.53.1.2 \
    -e UPF_ADVERTISE_IP=10.53.1.2 \
    -e UE_IP_BASE=10.45.0 \
    -e MCC=001 \
    -e MNC=01 \
    -v "${PROJECT_ROOT}/configs/open5gs/subscriber_db.csv:/open5gs/subscriber_db.csv:ro" \
    -v "${PROJECT_ROOT}/docker/open5gs_vxlan_entrypoint.sh:/usr/local/bin/open5gs_vxlan_entrypoint.sh:ro" \
    -v ntn-open5gs-db:/data/db \
    --entrypoint /usr/local/bin/open5gs_vxlan_entrypoint.sh \
    "${OPEN5GS_IMAGE}" \
    5gc -c open5gs-5gc.yml >/dev/null

  echo "Aguardando ntn-open5gs (10.53.1.2 via vxlan-gw) ficar saudável..."
  for i in $(seq 1 60); do
    if docker exec ntn-open5gs nc -z 127.0.0.20 7777 >/dev/null 2>&1; then
      echo "  [OK] ntn-open5gs pronto (${i}s)."
      return 0
    fi
    sleep 1
  done
  echo "ERRO: ntn-open5gs não ficou saudável em 60s." >&2
  docker logs --tail 30 ntn-open5gs >&2 || true
  exit 1
}

start_ns3() {
  docker rm -f ntn-ns3 >/dev/null 2>&1 || true
  ensure_ipc_dir
  local cpu_arg
  cpu_arg="$(cpu_flag_for "${NTN_NS3_CPUS}")"

  local ns3_args=()
  local extra_vols=()
  if [[ -n "${TOPOLOGY_JSON}" ]]; then
    if ! docker run --rm "${NS3_IMAGE}" --help 2>&1 | grep -q -- "--topology"; then
      echo "  [BUILD] Atualizando ${NS3_IMAGE} incrementalmente com --topology..."
      docker build --network="${DOCKER_BUILD_NET}" -t "${NS3_IMAGE}" \
        -f "${PROJECT_ROOT}/docker/Dockerfile.ns3.incremental" \
        "${PROJECT_ROOT}/orbital_hypatia_ns3"
    fi
    local abs_topo ctr_topo
    abs_topo="$(python3 -c "import os, sys; print(os.path.abspath(sys.argv[1]))" "${TOPOLOGY_JSON}")"
    if [[ "${abs_topo}" == "${PROJECT_ROOT}"/* ]]; then
      ctr_topo="/workspace/${abs_topo#"${PROJECT_ROOT}/"}"
      extra_vols+=(-v "${PROJECT_ROOT}:/workspace:ro")
    else
      ctr_topo="${abs_topo}"
    fi
    ns3_args+=(--topology="${ctr_topo}" --tap-gw=tap-gw-1)
    if [[ -n "${ISL_DELAYS_JSON}" ]]; then
      ns3_args+=(--isl-delays-file="${ISL_DELAYS_JSON}")
    fi
  else
    ns3_args+=(--tap-sat=tap-sat-1 --tap-gw=tap-gw-1)
    if [[ "${NUM_SATS}" -ge 2 ]]; then ns3_args+=(--tap-sat2=tap-sat-2); fi
    if [[ "${NUM_SATS}" -ge 3 ]]; then ns3_args+=(--tap-sat3=tap-sat-3); fi
    ns3_args+=(--base-isl-ms="${BASE_ISL_MS}" --amp-isl-ms="${AMP_ISL_MS}" --period-s=60)
  fi

  # shellcheck disable=SC2086
  docker run -d --name ntn-ns3 \
    ${cpu_arg} \
    --network "${UNDERLAY_NET}" --ip "${UNDERLAY_PREFIX}.2" \
    --cap-add=NET_ADMIN --cap-add=NET_RAW \
    --device /dev/net/tun:/dev/net/tun \
    --sysctl net.ipv4.ip_forward=1 \
    --sysctl net.ipv4.conf.all.rp_filter=0 \
    --sysctl net.ipv4.conf.default.rp_filter=0 \
    -e NUM_SATS="${NUM_SATS}" \
    -e UNDERLAY_PREFIX="${UNDERLAY_PREFIX}" \
    -v "${IPC_DIR}:${IPC_DIR}" \
    "${extra_vols[@]}" \
    -v "${PROJECT_ROOT}/docker/ns3_entrypoint.sh:/usr/local/bin/ns3_entrypoint.sh:ro" \
    --entrypoint /usr/local/bin/ns3_entrypoint.sh \
    "${NS3_IMAGE}" \
    "${ns3_args[@]}" \
    --duration-s="${NS3_DURATION_S}" --state-file="${ISL_STATE}" >/dev/null

  echo "Aguardando ntn-ns3 TapBridge (${NUM_SATS} satélites)..."
  for i in $(seq 1 30); do
    if docker logs ntn-ns3 2>&1 | grep -q "\[NS3-ISL\] Ready"; then
      docker logs ntn-ns3 2>&1 | grep "\[NS3-ISL\] Ready" | tail -n 1
      return 0
    fi
    if ! docker inspect -f '{{.State.Running}}' ntn-ns3 2>/dev/null | grep -q true; then
      echo "ERRO: ntn-ns3 encerrou prematuramente:" >&2
      docker logs ntn-ns3 >&2 || true
      exit 1
    fi
    sleep 0.5
  done
  echo "ERRO: timeout aguardando ntn-ns3." >&2
  docker logs ntn-ns3 >&2 || true
  exit 1
}

start_standby_sats() {
  local rt_args
  rt_args="$(rtprio_flags)"
  for i in $(seq 1 "${NUM_SATS}"); do
    local ctr="ntn-sat${i}"
    docker rm -f "${ctr}" >/dev/null 2>&1 || true
    local cpu_var="NTN_SAT${i}_CPUS"
    local cpu_arg
    cpu_arg="$(cpu_flag_for "${!cpu_var:-}")"

    # Cria na rede ntn-underlay primeiro com IP fixo e conecta à ntn-mgmt em seguida
    # shellcheck disable=SC2086
    docker create --name "${ctr}" \
      ${cpu_arg} ${rt_args} \
      --network "${UNDERLAY_NET}" --ip "${UNDERLAY_PREFIX}.$((10 + i))" \
      --cap-add=NET_ADMIN --cap-add=NET_RAW \
      --device /dev/net/tun:/dev/net/tun \
      --sysctl net.ipv4.conf.all.rp_filter=0 \
      --sysctl net.ipv4.conf.default.rp_filter=0 \
      -e SAT_ID="${i}" \
      -e NUM_SATS="${NUM_SATS}" \
      -e UNDERLAY_PREFIX="${UNDERLAY_PREFIX}" \
      -v "${PROJECT_ROOT}:/workspace" \
      -v ntn-build:/workspace/build \
      -v "${IPC_DIR}:${IPC_DIR}" \
      -v "${PROJECT_ROOT}/docker/sat_vxlan_init.sh:/usr/local/bin/sat_vxlan_init.sh:ro" \
      --entrypoint /usr/local/bin/sat_vxlan_init.sh \
      "${RAN_IMAGE}" \
      sleep infinity >/dev/null

    docker network connect --ip "10.99.0.$((10 + i))" "${MGMT_NET}" "${ctr}"
    docker start "${ctr}" >/dev/null
  done
  sleep 1
}

setup_up() {
  check_docker
  if [[ "${NUM_SATS}" -lt 1 || "${NUM_SATS}" -gt 24 ]]; then
    echo "ERRO: NUM_SATS=${NUM_SATS} fora do intervalo suportado (1..24)." >&2
    exit 2
  fi
  if [[ "${NUM_SATS}" -gt 3 && -z "${TOPOLOGY_JSON}" ]]; then
    echo "ERRO: para NUM_SATS > 3 defina TOPOLOGY_JSON=/caminho/topology.json." >&2
    exit 2
  fi
  for img in "${OPEN5GS_IMAGE}" "${NS3_IMAGE}" "${RAN_IMAGE}"; do
    if ! docker image inspect "${img}" >/dev/null 2>&1; then
      echo "ERRO: imagem ${img} não encontrada. Execute primeiro: ./scripts/setup_docker_net.sh build-images" >&2
      exit 1
    fi
  done

  cleanup_docker_net
  setup_networks
  start_open5gs
  start_ns3
  if [[ "${START_SATS}" == "1" ]]; then
    start_standby_sats
  fi

  echo "=== [Docker] Topologia ntn-* pronta (NUM_SATS=${NUM_SATS}) ==="
  echo "  ntn-open5gs : 10.53.1.2/24  (vxlan-gw  VNI 100 <-> ntn-ns3 tap-gw-1  10.53.1.254)"
  for i in $(seq 1 "${NUM_SATS}"); do
    echo "  ntn-sat${i}    : 10.53.$((10 * i)).1/24 (vxlan-sat${i} VNI $((100 + i)) <-> ntn-ns3 tap-sat-${i} 10.53.$((10 * i)).254) | mgmt=10.99.0.$((10 + i))"
  done
}

check_ping_ttl() {
  local src_ctr="$1"
  local dst_ip="$2"
  local expected_ttl="$3"
  local label="$4"

  local out
  out="$(docker exec "${src_ctr}" env LC_ALL=C ping -c 3 -W 3 "${dst_ip}" 2>&1)" || {
    echo "  [FAIL] ${label} (${src_ctr} -> ${dst_ip}):" >&2
    echo "${out}" >&2
    return 1
  }
  local loss ttl rtt
  loss="$(echo "${out}" | awk -F',' '/packet loss/ {gsub(/[^0-9.]/, "", $3); print $3}')"
  ttl="$(echo "${out}" | grep -oE 'ttl=[0-9]+' | head -n 1 | cut -d= -f2)"
  rtt="$(echo "${out}" | awk -F'=' '/rtt min/ {print $2}' | awk '{print $1}')"
  if [[ "${loss}" != "0" ]]; then
    echo "  [FAIL] ${label}: perda=${loss}% (esperado 0%)" >&2
    echo "${out}" >&2
    return 1
  fi
  if [[ "${ttl}" != "${expected_ttl}" ]]; then
    echo "  [FAIL] ${label}: ttl=${ttl} (esperado ttl=${expected_ttl} via ns-3 ISL)" >&2
    echo "${out}" >&2
    return 1
  fi
  echo "  [PASS] ${label}: 0% perda, ttl=${ttl} (esperado ${expected_ttl}), rtt(min/avg/max)=${rtt} ms"
}

run_smoke() {
  check_docker
  NUM_SATS="${NUM_SATS:-3}"
  AMP_ISL_MS=0.0 BASE_ISL_MS=10.0 START_SATS=1 setup_up

  echo "=== [Smoke 2a] Validando conectividade L2 VXLAN + ns-3.43 TapBridge (${NUM_SATS} satélites) ==="
  check_ping_ttl ntn-sat1 10.53.1.2  60 "SAT1 -> 5GC (3-hop ISL + feeder)"
  if [[ "${NUM_SATS}" -ge 2 ]]; then
    check_ping_ttl ntn-sat2 10.53.1.2  61 "SAT2 -> 5GC (2-hop ISL + feeder)"
    check_ping_ttl ntn-sat1 10.53.20.1 62 "SAT1 -> SAT2 (1-hop ISL)"
    check_ping_ttl ntn-sat2 10.53.10.1 62 "SAT2 -> SAT1 (1-hop ISL)"
  fi
  if [[ "${NUM_SATS}" -ge 3 ]]; then
    check_ping_ttl ntn-sat3 10.53.1.2  62 "SAT3 -> 5GC (1-hop feeder)"
    check_ping_ttl ntn-sat2 10.53.30.1 62 "SAT2 -> SAT3 (1-hop ISL)"
    check_ping_ttl ntn-sat3 10.53.20.1 62 "SAT3 -> SAT2 (1-hop ISL)"
    check_ping_ttl ntn-sat1 10.53.30.1 61 "SAT1 -> SAT3 (2-hop ISL)"
  fi

  if docker image inspect "${CHANNEL_IMAGE}" >/dev/null 2>&1; then
    echo "=== [Smoke GPU] Verificando OpenCL (clinfo -l) dentro de ${CHANNEL_IMAGE} ==="
    local gflags
    gflags="$(gpu_flags)"
    # shellcheck disable=SC2086
    docker run --rm --name ntn-gpu-check ${gflags} "${CHANNEL_IMAGE}" clinfo -l
  else
    echo "  [INFO] Imagem ${CHANNEL_IMAGE} ainda não construída; rode build-images para testar clinfo -l."
  fi

  echo "=== [Smoke 2a] CONCLUÍDO COM SUCESSO ==="
}

provision_ues() {
  check_docker
  local csv_path="${ACTION_ARG:-${SUBSCRIBER_CSV:-${PROJECT_ROOT}/configs/generated/subscriber_db_m8.csv}}"
  if [[ ! -f "${csv_path}" ]]; then
    echo "ERRO: CSV de assinantes não encontrado: ${csv_path}" >&2
    exit 2
  fi
  if ! docker inspect -f '{{.State.Running}}' ntn-open5gs 2>/dev/null | grep -q true; then
    echo "ERRO: container ntn-open5gs não está em execução." >&2
    exit 1
  fi
  echo "=== [Docker] Provisionando assinantes Multi-UE em ntn-open5gs (${csv_path}) ==="
  docker cp "${csv_path}" ntn-open5gs:/tmp/subscriber_db_m8.csv
  docker exec ntn-open5gs python3 /open5gs/add_users.py --mongodb 127.0.0.1 --subscriber_data /tmp/subscriber_db_m8.csv
  echo "  [OK] Assinantes provisionados (idempotente; 001010123456789 preservado)."
}

case "${ACTION}" in
  build-images)  build_images ;;
  build-ran)     build_ran ;;
  up)            setup_up ;;
  smoke)         run_smoke ;;
  provision-ues) provision_ues ;;
  down)          cleanup_docker_net ;;
  *)
    echo "Uso: $0 [build-images|build-ran|up|smoke|provision-ues [csv]|down]" >&2
    exit 2
    ;;
esac
