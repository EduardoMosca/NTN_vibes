#!/usr/bin/env bash
set -euo pipefail

# Validação do Marco 9 — CHO-Ready & Gatilhos NTN 3GPP (baseline | a3 | t1 | d1 | all)
# Executa exclusivamente com containers Docker prefixo `ntn-*` (sem sudo).
#
# Exemplos:
#   ./scripts/validate_m9_cho.sh --mode docker --constellation walker --num-sats 5 --num-ues 1 --ho-mode all opencl
#   ./scripts/validate_m9_cho.sh --mode docker --constellation tle --tle-file configs/tle/sample_leo_5sat.tle --num-sats 5 --num-ues 3 --ue-radius-km 5 --ho-mode d1 opencl

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

RUNTIME_MODE="${NTN_MODE:-docker}"
CONST_MODE="walker"
NUM_SATS="${NUM_SATS:-5}"
NUM_UES="${NUM_UES:-1}"
UE_CENTER_LAT="${UE_CENTER_LAT:--21.1775}"
UE_CENTER_LON="${UE_CENTER_LON:--47.8103}"
UE_RADIUS_KM="${UE_RADIUS_KM:-5.0}"
UE_ALT_M="${UE_ALT_M:-546.0}"
UE_ALT_STD_M="${UE_ALT_STD_M:-0.0}"
UE_SEED="${UE_SEED:-42}"
PLANES="${PLANES:-0}"
ALTITUDE_KM="${ALTITUDE_KM:-600.0}"
INCLINATION_DEG="${INCLINATION_DEG:-53.0}"
TLE_FILE=""
MAX_SATS="${MAX_SATS:-5}"
MIN_ELEV_DEG="${MIN_ELEV_DEG:-10.0}"
WINDOW_S="${WINDOW_S:-90.0}"
HO_MODE="all"
BACKEND="opencl"

PING_COUNT="${PING_COUNT:-550}"
HO_EVENT_TIMEOUT_MS="${HO_EVENT_TIMEOUT_MS:-200}"
CONFIRM_TIMEOUT_S="${CONFIRM_TIMEOUT_S:-8.0}"
HO_RAMP_S="${HO_RAMP_S:-0.005}"
HO_HOP_DELAYS="${HO_HOP_DELAYS:-8,10}"
UE_STAGGER_S="${UE_STAGGER_S:-2.5}"
MIN_DWELL_S="${MIN_DWELL_S:-4.0}"
MAX_WAIT_S="${MAX_WAIT_S:-28.0}"
SI_WINDOW_LENGTH="${SI_WINDOW_LENGTH:-160}"
SIB2_PERIOD="${SIB2_PERIOD:-32}"
SNR_ZENITH_DB="${SNR_ZENITH_DB:-14.5}"
NTN_PROFILE="${NTN_PROFILE:-rural}"
TDL_PROFILE="${TDL_PROFILE:-ntn-tdl-d}"
TA_MARGIN_US="${TA_MARGIN_US:-1.5}"
NTN_VALIDITY_DUR="${NTN_VALIDITY_DUR:-40}"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --mode)
      val="${2:?Falta valor para --mode}"
      case "${val}" in
        docker|podman) RUNTIME_MODE="${val}" ;;
        walker|tle) CONST_MODE="${val}" ;;
        *) echo "ERRO: --mode inválido '${val}' (docker|podman|walker|tle)" >&2; exit 2 ;;
      esac
      shift 2
      ;;
    --constellation) CONST_MODE="${2:?Falta valor para --constellation}"; shift 2 ;;
    --ho-mode) HO_MODE="${2:?Falta valor para --ho-mode}"; shift 2 ;;
    --num-sats) NUM_SATS="${2:?Falta valor para --num-sats}"; shift 2 ;;
    --num-ues) NUM_UES="${2:?Falta valor para --num-ues}"; shift 2 ;;
    --ue-center-lat) UE_CENTER_LAT="${2:?Falta valor para --ue-center-lat}"; shift 2 ;;
    --ue-center-lon) UE_CENTER_LON="${2:?Falta valor para --ue-center-lon}"; shift 2 ;;
    --ue-radius-km) UE_RADIUS_KM="${2:?Falta valor para --ue-radius-km}"; shift 2 ;;
    --ue-alt-m) UE_ALT_M="${2:?Falta valor para --ue-alt-m}"; shift 2 ;;
    --ue-alt-std-m) UE_ALT_STD_M="${2:?Falta valor para --ue-alt-std-m}"; shift 2 ;;
    --ue-seed) UE_SEED="${2:?Falta valor para --ue-seed}"; shift 2 ;;
    --planes) PLANES="${2:?Falta valor para --planes}"; shift 2 ;;
    --altitude-km) ALTITUDE_KM="${2:?Falta valor para --altitude-km}"; shift 2 ;;
    --inclination-deg) INCLINATION_DEG="${2:?Falta valor para --inclination-deg}"; shift 2 ;;
    --tle-file) TLE_FILE="${2:?Falta valor para --tle-file}"; shift 2 ;;
    --max-sats) MAX_SATS="${2:?Falta valor para --max-sats}"; shift 2 ;;
    --min-elev-deg) MIN_ELEV_DEG="${2:?Falta valor para --min-elev-deg}"; shift 2 ;;
    --window-s) WINDOW_S="${2:?Falta valor para --window-s}"; shift 2 ;;
    --ue-stagger-s) UE_STAGGER_S="${2:?Falta valor para --ue-stagger-s}"; shift 2 ;;
    --hop-delays) HO_HOP_DELAYS="${2:?Falta valor para --hop-delays}"; shift 2 ;;
    opencl|cpu) BACKEND="$1"; shift ;;
    -h|--help)
      echo "Uso: $0 --mode docker --constellation walker|tle --num-sats N --num-ues M --ho-mode baseline|a3|t1|d1|all [--ue-radius-km R] [--tle-file path] [opencl|cpu]"
      exit 0
      ;;
    *) echo "ERRO: argumento desconhecido '$1'" >&2; exit 2 ;;
  esac
done

if [[ "${RUNTIME_MODE}" != "docker" ]]; then
  echo "ERRO: validate_m9_cho.sh requer --mode docker (sem sudo)." >&2
  exit 2
fi
case "${HO_MODE}" in
  baseline|a3|t1|d1|all) ;;
  *) echo "ERRO: --ho-mode inválido '${HO_MODE}' (baseline|a3|t1|d1|all)" >&2; exit 2 ;;
esac
if [[ "${CONST_MODE}" == "tle" && -z "${TLE_FILE}" ]]; then
  TLE_FILE="configs/tle/sample_leo_5sat.tle"
fi

IPC_DIR="/tmp/ntn5g"
LOG_DIR="${PROJECT_ROOT}/logs"
GEN_DIR="${PROJECT_ROOT}/configs/generated"
TOPO_JSON="${GEN_DIR}/topology.json"
UES_JSON="${GEN_DIR}/ues.json"
SUB_CSV="${GEN_DIR}/subscriber_db_m8.csv"
HO_PLAN_JSON="${GEN_DIR}/ho_plan.json"
ISL_DELAYS_JSON="${IPC_DIR}/isl_delays.json"
ISL_STATE="${IPC_DIR}/isl_state.json"

RAN_IMAGE="${NTN_RAN_IMAGE:-ntn-ran:latest}"
CH_IMAGE="${NTN_CHANNEL_IMAGE:-ntn-channel:latest}"
CH_BIN="/workspace/build/channel_engine_cpp_docker/channel_engine"

cleanup_docker() {
  echo "=== [Cleanup Docker M9] Encerrando exclusivamente containers e redes ntn-* ==="
  "${SCRIPT_DIR}/setup_docker_net.sh" down >/dev/null 2>&1 || true
}
trap cleanup_docker EXIT

mkdir -p "${LOG_DIR}" "${IPC_DIR}" "${GEN_DIR}"
chmod 0777 "${LOG_DIR}" "${IPC_DIR}" "${GEN_DIR}" 2>/dev/null || true

if ! docker info >/dev/null 2>&1; then
  echo "ERRO: daemon Docker inacessível." >&2
  exit 1
fi

run_single_mode() {
  local cur_mode="$1"
  local ch_log="${IPC_DIR}/channel_engine_m9.log"
  local tel_log="${IPC_DIR}/telemetry_m9.log"
  local sib_log="${IPC_DIR}/sib19_updater_m9.log"
  local ho_log="${IPC_DIR}/ho_trigger_m9.log"
  local ho_events_json="${IPC_DIR}/ho_events_m9.json"
  local tel_raw_csv="${IPC_DIR}/m9_${cur_mode}_raw_tel.csv"

  echo ""
  echo "========================================================================"
  echo "  MARCO 9 — MODO=${cur_mode} | CONST=${CONST_MODE} | N=${NUM_SATS} | M=${NUM_UES} | ${BACKEND}"
  echo "========================================================================"

  cleanup_docker
  rm -f "${IPC_DIR}"/*.ipc "${IPC_DIR}"/*.log "${IPC_DIR}"/*.csv "${IPC_DIR}"/*.json \
    "${IPC_DIR}"/ho_ramp_start* "${IPC_DIR}"/gnb_m9_*_rt.yml \
    "${LOG_DIR}/m9_${cur_mode}_ue"*.log 2>/dev/null || \
  docker run --rm --name ntn-clean-m9 -v "${IPC_DIR}:${IPC_DIR}" "${CH_IMAGE}" \
    rm -f "${IPC_DIR}"/*.ipc "${IPC_DIR}"/*.log "${IPC_DIR}"/*.csv "${IPC_DIR}"/*.json \
    "${IPC_DIR}"/ho_ramp_start* "${IPC_DIR}"/gnb_m9_*_rt.yml

  echo "=== [1/8 M9:${cur_mode}] Gerando constelação (${CONST_MODE}, N=${NUM_SATS}) + ${NUM_UES} UEs 3D ==="
  local gen_args=(
    --mode "${CONST_MODE}"
    --min-elev-deg "${MIN_ELEV_DEG}"
    --window-s "${WINDOW_S}"
    --validity-dur "${NTN_VALIDITY_DUR}"
    --si-window-length "${SI_WINDOW_LENGTH}"
    --sib2-period "${SIB2_PERIOD}"
    --log-prefix gnb_m9_sat
    --ipc-dir "${IPC_DIR}"
    --out-dir /workspace/configs/generated
    --num-ues "${NUM_UES}"
    --ue-center-lat "${UE_CENTER_LAT}"
    --ue-center-lon "${UE_CENTER_LON}"
    --ue-radius-km "${UE_RADIUS_KM}"
    --ue-alt-m "${UE_ALT_M}"
    --ue-alt-std-m "${UE_ALT_STD_M}"
    --ue-seed "${UE_SEED}"
  )
  if [[ "${CONST_MODE}" == "walker" ]]; then
    gen_args+=(--num-sats "${NUM_SATS}" --planes "${PLANES}" --altitude-km "${ALTITUDE_KM}" --inclination-deg "${INCLINATION_DEG}")
  else
    gen_args+=(--tle-file "/workspace/${TLE_FILE}" --max-sats "${MAX_SATS}")
  fi
  docker run --rm --name ntn-const-gen-m9 \
    -v "${PROJECT_ROOT}:/workspace" \
    "${CH_IMAGE}" \
    python3 /workspace/ran/constellation_gen.py "${gen_args[@]}"

  local actual_n actual_m ho_chain_idx ho_trig_tpl hop_count expected_hops
  actual_n="$(python3 -c "import json; print(json.load(open('${TOPO_JSON}'))['num_sats'])")"
  actual_m="$(python3 -c "import json; print(json.load(open('${UES_JSON}'))['num_ues'])")"
  ho_chain_idx="$(python3 -c "import json; print(','.join(str(x) for x in json.load(open('${HO_PLAN_JSON}'))['ho_chain_indices']))")"
  hop_count="$(python3 -c "import json; c=json.load(open('${HO_PLAN_JSON}')).get('chain',''); print(len([x for x in c.split(',') if x.strip()]))")"
  expected_hops=$((actual_m * hop_count))
  ho_trig_tpl="$(python3 -c "
import json
p = json.load(open('${HO_PLAN_JSON}'))
print(p.get('per_ue_trigger_files') or p.get('trigger_files', ''))
")"

  echo "=== [2/8 M9:${cur_mode}] Verificando build channel_engine_cpp em ${CH_IMAGE} ==="
  docker run --rm --name ntn-ch-build-m9 \
    -v "${PROJECT_ROOT}:/workspace" \
    -v ntn-build:/workspace/build \
    "${CH_IMAGE}" \
    bash -euo pipefail -c "
      cmake -S /workspace/channel_engine_cpp -B /workspace/build/channel_engine_cpp_docker -G Ninja \
        -DCMAKE_BUILD_TYPE=Release -DENABLE_OPENCL=ON -DENABLE_NATIVE_ARCH=ON -DBUILD_TESTING=ON
      cmake --build /workspace/build/channel_engine_cpp_docker -j \$(nproc)
    "

  echo "=== [3/8 M9:${cur_mode}] Subindo rede VXLAN + ns-3.43 + Open5GS + ${actual_m} UEs ==="
  NUM_SATS="${actual_n}" NUM_UES="${actual_m}" TOPOLOGY_JSON="${TOPO_JSON}" ISL_DELAYS_JSON="${ISL_DELAYS_JSON}" \
    NS3_DURATION_S=320 START_SATS=1 \
    "${SCRIPT_DIR}/setup_docker_net.sh" up
  if [[ -f "${SUB_CSV}" ]]; then
    "${SCRIPT_DIR}/setup_docker_net.sh" provision-ues "${SUB_CSV}"
  fi

  echo "=== [4/8 M9:${cur_mode}] Validando pings ISL (${actual_n} satélites -> 10.53.1.2) ==="
  for i in $(seq 1 "${actual_n}"); do
    docker exec "ntn-sat${i}" env LC_ALL=C ping -c 2 -W 3 10.53.1.2
  done

  echo "=== [5/8 M9:${cur_mode}] Iniciando ntn-channel (telemetria + channel_engine_cpp) ==="
  docker rm -f ntn-channel >/dev/null 2>&1 || true
  docker run -d --name ntn-channel \
    --gpus all \
    -e NVIDIA_VISIBLE_DEVICES=all \
    -e NVIDIA_DRIVER_CAPABILITIES=compute,utility \
    --network ntn-mgmt --ip 10.99.0.2 \
    -v "${PROJECT_ROOT}:/workspace" \
    -v ntn-build:/workspace/build \
    -v "${IPC_DIR}:${IPC_DIR}" \
    "${CH_IMAGE}" sleep infinity >/dev/null

  docker exec -d ntn-channel bash -c "
    python3 /workspace/ran/leo_telemetry_publisher.py \
      --endpoint ipc://${IPC_DIR}/orbital_telemetry.ipc \
      --topology /workspace/configs/generated/topology.json \
      --ues /workspace/configs/generated/ues.json \
      --ue-log-csv-dir ${IPC_DIR} \
      --isl-delays-out ${ISL_DELAYS_JSON} \
      --isl-state ${ISL_STATE} \
      --interval-ms 100 --duration-s 260 \
      --log-csv ${tel_raw_csv} --print-first \
      > ${tel_log} 2>&1
  "
  for i in $(seq 1 30); do
    if grep -q "\[INIT-UE${actual_m}\]" "${tel_log}" 2>/dev/null || grep -q "\[INIT\]" "${tel_log}" 2>/dev/null; then
      if [[ "${actual_m}" -eq 1 ]] || grep -q "\[INIT-UE${actual_m}\]" "${tel_log}" 2>/dev/null; then
        break
      fi
    fi
    sleep 0.2
  done

  local epoch_utc run_start_iso init_line init_delay_ms
  epoch_utc="$(date -u '+%Y-%m-%dT%H:%M:%S.000')"
  run_start_iso="$(date -u '+%Y-%m-%dT%H:%M:%SZ')"
  init_line="$(grep "\[INIT\]" "${tel_log}" | head -n 1)"
  init_delay_ms="$(python3 -c "import re; m=re.search(r'delay_us=([0-9.]+)', '${init_line}'); print(f'{float(m.group(1))/1000.0:.6f}')")"

  python3 - <<PY
import re
from pathlib import Path
for i in range(1, int("${actual_n}") + 1):
    txt = Path(f"${GEN_DIR}/gnb_sat{i}.yml").read_text(encoding="utf-8")
    txt = re.sub(r'epoch_timestamp:\s*"[^"]+"', 'epoch_timestamp: "${epoch_utc}"', txt)
    Path(f"${IPC_DIR}/gnb_m9_sat{i}_rt.yml").write_text(txt, encoding="utf-8")
PY

  local local_lb_flags=""
  if [[ -n "${SNR_ZENITH_DB}" ]]; then
    local_lb_flags+=" --snr-zenith-db ${SNR_ZENITH_DB} --ntn-profile ${NTN_PROFILE}"
  fi
  if [[ "${TDL_PROFILE}" != "none" ]]; then
    local_lb_flags+=" --tdl-profile ${TDL_PROFILE}"
  fi
  local rf_sats_flag=()
  if [[ -n "${ho_chain_idx}" ]]; then
    rf_sats_flag=(--rf-sats "${ho_chain_idx}")
  fi

  docker exec -d ntn-channel bash -c "
    stdbuf -oL -eL ${CH_BIN} \
      --mode multi-leo --num-sats ${actual_n} --num-ues ${actual_m} --ipc-dir ${IPC_DIR} \
      ${rf_sats_flag[*]} \
      --backend ${BACKEND} --realtime-pace \
      --ho-gain-profile --ho-chain '${ho_chain_idx}' --ho-trigger-files '${ho_trig_tpl}' \
      --ho-ramp-s ${HO_RAMP_S} \
      --srate 7.68e6 --delay-ms ${init_delay_ms} --max-delay-ms 12.0 --ta-margin-us ${TA_MARGIN_US} \
      --telemetry ipc://${IPC_DIR}/orbital_telemetry.ipc \
      --kernel /workspace/channel_engine_cpp/kernels/ntn_channel.cl \
      ${local_lb_flags} \
      --stats-ms 500 > ${ch_log} 2>&1
  "
  sleep 1

  echo "=== [6/8 M9:${cur_mode}] Iniciando ${actual_n} gNBs OCUDU + sib19_updater ==="
  for i in $(seq 1 "${actual_n}"); do
    docker exec -d "ntn-sat${i}" bash -c \
      "stdbuf -oL -eL /workspace/build/ocudu/apps/gnb/gnb -c ${IPC_DIR}/gnb_m9_sat${i}_rt.yml > ${IPC_DIR}/gnb${i}_stdout.log 2>&1"
  done
  for retry in $(seq 1 45); do
    local ready=0
    for i in $(seq 1 "${actual_n}"); do
      if grep -q "Waiting for request" "${IPC_DIR}/gnb_m9_sat${i}.log" 2>/dev/null; then
        ready=$((ready + 1))
      fi
    done
    if [[ "${ready}" -eq "${actual_n}" ]]; then
      echo "Todos os ${actual_n} gNBs M9 prontos (${retry}s)!"
      break
    fi
    if [[ "${retry}" -eq 45 ]]; then
      echo "ERRO: apenas ${ready}/${actual_n} gNBs M9 iniciaram em 45s." >&2
      return 1
    fi
    sleep 1
  done

  docker exec -d ntn-channel bash -c "
    python3 /workspace/ran/sib19_updater.py \
      --telemetry ipc://${IPC_DIR}/orbital_telemetry.ipc \
      --topology /workspace/configs/generated/topology.json \
      --only-visible \
      --satellite-idx 0 --period-s 5.0 > ${sib_log} 2>&1
  "
  for i in $(seq 1 20); do
    if grep -q "\[SIB19 SAT1 #001\]" "${sib_log}" 2>/dev/null; then
      break
    fi
    sleep 0.2
  done

  echo "=== [7/8 M9:${cur_mode}] Iniciando ${actual_m} containers ntn-oaiue-1..${actual_m} ==="
  local ue_logs_map=""
  for u in $(seq 1 "${actual_m}"); do
    local u_meta u_ip u_imsi u_pos u_dl_ep u_ul_ep u_dop
    u_meta="$(python3 -c "
import json
ues = json.load(open('${UES_JSON}'))['ues']
u = [x for x in ues if x['ue_idx']==${u}][0]
p = u['position0']
print(f\"{u['ip_hint']}|{u['imsi']}|{p['x']},{p['y']},{p['z']}|{u['zmq_ports']['dl_in']}|{u['zmq_ports']['ul_in']}\")
")"
    IFS='|' read -r u_ip u_imsi u_pos u_dl_ep u_ul_ep <<< "${u_meta}"
    u_dop="$(python3 -c "
import re, pathlib
txt = pathlib.Path('${tel_log}').read_text(errors='ignore')
m = re.findall(r'ue${u}_dop=([+-]?[0-9.]+)Hz', txt)
if not m:
    m = re.findall(r'\[TEL-M[78][^\n]*doppler_dl=([+-]?[0-9.]+)Hz', txt)
if not m:
    m = re.findall(r'\[INIT-UE${u}\][^\n]*sat1_doppler_dl=([+-]?[0-9.]+)Hz', txt)
print(m[-1] if m else '0')
")"
    docker rm -f "ntn-oaiue-${u}" >/dev/null 2>&1 || true
    docker run -d --name "ntn-oaiue-${u}" \
      --network none \
      --cap-add=NET_ADMIN --cap-add=NET_RAW \
      --device /dev/net/tun:/dev/net/tun \
      --sysctl net.ipv4.conf.all.rp_filter=0 \
      --sysctl net.ipv4.conf.default.rp_filter=0 \
      -v "${PROJECT_ROOT}:/workspace" \
      -v ntn-build:/workspace/build \
      -v ntn-oai-ran-build:/workspace/openairinterface5g/cmake_targets/ran_build \
      -v "${IPC_DIR}:${IPC_DIR}" \
      "${RAN_IMAGE}" \
      bash -c "cd /workspace/openairinterface5g/cmake_targets/ran_build/build && stdbuf -oL -eL ./nr-uesoftmodem \
        -O /workspace/configs/generated/oaiue_ue${u}.conf \
        --band 256 -C 2185000000 --CO -190000000 -r 25 --numerology 0 --ssb 60 \
        --cont-fo-comp 3 --initial-fo ${u_dop} \
        --uecap_file /workspace/configs/oai/uecap_ports1.xml \
        --device.name oai_zmqdevif \
        --zmq.[0].tx_channels ${u_ul_ep} \
        --zmq.[0].rx_channels ${u_dl_ep} \
        --log_config.global_log_options level,nocolor,time \
        > ${IPC_DIR}/oaiue_ue${u}_stdout.log 2>&1" >/dev/null
    if [[ -n "${ue_logs_map}" ]]; then ue_logs_map+=","; fi
    ue_logs_map+="${u}=${IPC_DIR}/oaiue_ue${u}_stdout.log"
  done

  for i in $(seq 1 60); do
    local attached=0
    for u in $(seq 1 "${actual_m}"); do
      local u_ip
      u_ip="$(python3 -c "import json; ues=json.load(open('${UES_JSON}'))['ues']; print([x['ip_hint'] for x in ues if x['ue_idx']==${u}][0])")"
      if docker exec "ntn-oaiue-${u}" ip -4 addr show dev oaitun_ue1 2>/dev/null | grep -q "${u_ip}"; then
        attached=$((attached + 1))
      fi
    done
    if [[ "${attached}" -eq "${actual_m}" ]]; then
      echo "Todos os ${actual_m} UEs conectados em ${i}s!"
      break
    fi
    if [[ "${i}" -eq 60 ]]; then
      echo "ERRO: apenas ${attached}/${actual_m} UEs obtiveram IP em 60s." >&2
      tail -n 20 "${ch_log}" 2>/dev/null >&2 || true
      return 1
    fi
    sleep 1
  done

  for u in $(seq 1 "${actual_m}"); do
    docker exec "ntn-oaiue-${u}" ip route replace 10.53.1.0/24 dev oaitun_ue1
  done

  echo "=== [8/8 M9:${cur_mode}] Pings 10 Hz (${PING_COUNT}) + ntn_ho_controller.py --ho-mode ${cur_mode} ==="
  local ho_rc=0
  docker exec ntn-channel bash -c "
    python3 -u /workspace/ran/ntn_ho_controller.py \
      --ho-mode '${cur_mode}' \
      --ho-plan /workspace/configs/generated/ho_plan.json \
      --topology /workspace/configs/generated/topology.json \
      --ues-json /workspace/configs/generated/ues.json \
      --ue-logs '${ue_logs_map}' \
      --telemetry ipc://${IPC_DIR}/orbital_telemetry.ipc \
      --trigger-template '${ho_trig_tpl}' \
      --hop-delays '${HO_HOP_DELAYS}' \
      --min-dwell-s '${MIN_DWELL_S}' \
      --max-wait-s '${MAX_WAIT_S}' \
      --ue-stagger-s '${UE_STAGGER_S}' \
      --snr-zenith-db '${SNR_ZENITH_DB}' \
      --event-timeout-ms '${HO_EVENT_TIMEOUT_MS}' \
      --confirm-timeout-s '${CONFIRM_TIMEOUT_S}' \
      --epoch-lead-frames 16 --min-safe-sib19-frames 15 --epoch-timeout-s 15.0 \
      --plmn 00101 --tac 7 \
      --events-json '${ho_events_json}' \
      > '${ho_log}' 2>&1
  " &
  local d_ho_pid=$!

  local ping_pids=()
  for u in $(seq 1 "${actual_m}"); do
    docker exec "ntn-oaiue-${u}" env LC_ALL=C ping -D -I oaitun_ue1 -i 0.1 -c "${PING_COUNT}" 10.53.1.2 \
      > "${LOG_DIR}/m9_${cur_mode}_ue${u}_ping.log" 2>&1 &
    ping_pids+=($!)
  done

  for pid in "${ping_pids[@]}"; do
    wait "${pid}" || true
  done
  wait "${d_ho_pid}" || ho_rc=$?

  cp -f "${ho_events_json}" "${LOG_DIR}/m9_${cur_mode}_ho_events.json" 2>/dev/null || true
  cat "${ho_log}" 2>/dev/null || true

  echo "--- Extraindo métricas do modo ${cur_mode} ---"
  python3 "${PROJECT_ROOT}/ran/m9_metrics.py" \
    --ho-mode "${cur_mode}" \
    --ipc-dir "${IPC_DIR}" \
    --log-dir "${LOG_DIR}" \
    --events-json "${ho_events_json}" \
    --ping-count "${PING_COUNT}" \
    --ramp-s "${HO_RAMP_S}" \
    --expected-hops "${expected_hops}" \
    --gnb-prefix gnb_m9_sat

  return "${ho_rc}"
}

OVERALL_RC=0
if [[ "${HO_MODE}" == "all" ]]; then
  for m in baseline a3 t1 d1; do
    if ! run_single_mode "${m}"; then
      OVERALL_RC=1
    fi
  done
  echo ""
  echo "=== Tabela Comparativa Consolidada (Marco 9) ==="
  python3 "${PROJECT_ROOT}/ran/m9_metrics.py" --aggregate --log-dir "${LOG_DIR}" --modes "baseline,a3,t1,d1"
else
  run_single_mode "${HO_MODE}" || OVERALL_RC=$?
  python3 "${PROJECT_ROOT}/ran/m9_metrics.py" --aggregate --log-dir "${LOG_DIR}" --modes "${HO_MODE}"
fi

exit "${OVERALL_RC}"
