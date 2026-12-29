#!/usr/bin/env bash
set -euo pipefail

# Validação do Marco 8 — Constelação LEO N-sat + Multi-UE 3D Geográfico (N_sat x M_UE)
# Executa exclusivamente com containers Docker prefixo `ntn-*` (sem sudo no servidor galactus).
#
# Exemplos:
#   ./scripts/validate_m8_multi_ue.sh --mode docker --constellation walker --num-sats 5 --num-ues 3 --ue-radius-km 5 opencl
#   ./scripts/validate_m8_multi_ue.sh --mode docker --constellation tle --tle-file configs/tle/sample_leo_5sat.tle --num-sats 5 --num-ues 3 --ue-radius-km 5 opencl

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

RUNTIME_MODE="${NTN_MODE:-docker}"
CONST_MODE="walker"
NUM_SATS="${NUM_SATS:-5}"
NUM_UES="${NUM_UES:-3}"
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
BACKEND="opencl"

PING_COUNT="${PING_COUNT:-550}"
HO_RAMP_LEAD_MS="${HO_RAMP_LEAD_MS:-50}"
HO_EVENT_TIMEOUT_MS="${HO_EVENT_TIMEOUT_MS:-120}"
HO_RAMP_S="${HO_RAMP_S:-0.035}"
HO_HOP_DELAYS="${HO_HOP_DELAYS:-8,10}"
UE_STAGGER_S="${UE_STAGGER_S:-2.5}"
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
      echo "Uso: $0 --mode docker --constellation walker|tle --num-sats N --num-ues M --ue-radius-km R [--ue-center-lat lat] [--ue-center-lon lon] [--ue-alt-m alt] [--ue-alt-std-m std] [--ue-seed seed] [--tle-file path] [opencl|cpu]"
      exit 0
      ;;
    *) echo "ERRO: argumento desconhecido '$1'" >&2; exit 2 ;;
  esac
done

if [[ "${RUNTIME_MODE}" != "docker" ]]; then
  echo "ERRO: validate_m8_multi_ue.sh requer --mode docker (sem sudo)." >&2
  exit 2
fi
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
CH_LOG="${IPC_DIR}/channel_engine_m8.log"
TEL_LOG="${IPC_DIR}/telemetry_m8.log"
SIB_LOG="${IPC_DIR}/sib19_updater_m8.log"
HO_LOG="${IPC_DIR}/ho_trigger_m8.log"
HO_EVENTS_JSON="${IPC_DIR}/ho_events_m8.json"
TEL_RAW_CSV="${IPC_DIR}/m8_raw_tel.csv"
OUT_TEL_CSV="${LOG_DIR}/m8_${CONST_MODE}_telemetry.csv"
OUT_HO_JSON="${LOG_DIR}/m8_${CONST_MODE}_ho_events.json"
OUT_UES_JSON="${LOG_DIR}/m8_${CONST_MODE}_ues.json"

RAN_IMAGE="${NTN_RAN_IMAGE:-ntn-ran:latest}"
CH_IMAGE="${NTN_CHANNEL_IMAGE:-ntn-channel:latest}"
NS3_IMAGE="${NTN_NS3_IMAGE:-ntn-ns3:latest}"
CH_BIN="/workspace/build/channel_engine_cpp_docker/channel_engine"

cleanup_docker() {
  echo "=== [Cleanup Docker M8] Encerrando exclusivamente containers e redes ntn-* ==="
  "${SCRIPT_DIR}/setup_docker_net.sh" down >/dev/null 2>&1 || true
}
trap cleanup_docker EXIT

mkdir -p "${LOG_DIR}" "${IPC_DIR}" "${GEN_DIR}"
chmod 0777 "${LOG_DIR}" "${IPC_DIR}" "${GEN_DIR}" 2>/dev/null || true

rm -f "${IPC_DIR}"/*.ipc "${IPC_DIR}"/*.log "${IPC_DIR}"/*.csv "${IPC_DIR}"/*.json \
  "${IPC_DIR}"/ho_ramp_start* "${IPC_DIR}"/gnb_m8_*_rt.yml \
  "${LOG_DIR}/m8_${CONST_MODE}_ue"*.log "${LOG_DIR}/m8_${CONST_MODE}_ue"*.csv 2>/dev/null || \
docker run --rm --name ntn-clean-m8 -v "${IPC_DIR}:${IPC_DIR}" "${CH_IMAGE}" \
  rm -f "${IPC_DIR}"/*.ipc "${IPC_DIR}"/*.log "${IPC_DIR}"/*.csv "${IPC_DIR}"/*.json \
  "${IPC_DIR}"/ho_ramp_start* "${IPC_DIR}"/gnb_m8_*_rt.yml

if ! docker info >/dev/null 2>&1; then
  echo "ERRO: daemon Docker inacessível." >&2
  exit 1
fi

echo "=== [1/8 M8] Gerando constelação (${CONST_MODE}, N=${NUM_SATS}) + ${NUM_UES} UEs 3D (R=${UE_RADIUS_KM} km) ==="
GEN_ARGS=(
  --mode "${CONST_MODE}"
  --min-elev-deg "${MIN_ELEV_DEG}"
  --window-s "${WINDOW_S}"
  --validity-dur "${NTN_VALIDITY_DUR}"
  --log-prefix gnb_m8_sat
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
  GEN_ARGS+=(--num-sats "${NUM_SATS}" --planes "${PLANES}" --altitude-km "${ALTITUDE_KM}" --inclination-deg "${INCLINATION_DEG}")
else
  GEN_ARGS+=(--tle-file "/workspace/${TLE_FILE}" --max-sats "${MAX_SATS}")
fi
docker run --rm --name ntn-const-gen \
  -v "${PROJECT_ROOT}:/workspace" \
  "${CH_IMAGE}" \
  python3 /workspace/ran/constellation_gen.py "${GEN_ARGS[@]}"

ACTUAL_N="$(python3 -c "import json; print(json.load(open('${TOPO_JSON}'))['num_sats'])")"
ACTUAL_M="$(python3 -c "import json; print(json.load(open('${UES_JSON}'))['num_ues'])")"
HO_CHAIN_IDX="$(python3 -c "import json; print(','.join(str(x) for x in json.load(open('${HO_PLAN_JSON}'))['ho_chain_indices']))")"
HO_TRIG_TPL="$(python3 -c "
import json
p = json.load(open('${HO_PLAN_JSON}'))
print(p.get('per_ue_trigger_files') or p.get('trigger_files', ''))
")"
echo "  Cenário pronto: N=${ACTUAL_N} sats x M=${ACTUAL_M} UEs | ho_chain=${HO_CHAIN_IDX}"

echo "=== [2/8 M8] Build incremental + ctest de channel_engine_cpp em ${CH_IMAGE} ==="
docker run --rm --name ntn-ch-build-m8 \
  -v "${PROJECT_ROOT}:/workspace" \
  -v ntn-build:/workspace/build \
  "${CH_IMAGE}" \
  bash -euo pipefail -c "
    cmake -S /workspace/channel_engine_cpp -B /workspace/build/channel_engine_cpp_docker -G Ninja \
      -DCMAKE_BUILD_TYPE=Release -DENABLE_OPENCL=ON -DENABLE_NATIVE_ARCH=ON -DBUILD_TESTING=ON
    cmake --build /workspace/build/channel_engine_cpp_docker -j \$(nproc)
    ctest --test-dir /workspace/build/channel_engine_cpp_docker --output-on-failure
  "

echo "=== [3/8 M8] Subindo rede Docker VXLAN + ns-3.43 + Open5GS e provisionando ${ACTUAL_M} UEs ==="
NUM_SATS="${ACTUAL_N}" NUM_UES="${ACTUAL_M}" TOPOLOGY_JSON="${TOPO_JSON}" ISL_DELAYS_JSON="${ISL_DELAYS_JSON}" \
  NS3_DURATION_S=320 START_SATS=1 \
  "${SCRIPT_DIR}/setup_docker_net.sh" up

"${SCRIPT_DIR}/setup_docker_net.sh" provision-ues "${SUB_CSV}"

echo "=== [4/8 M8] Validando pings multi-hop ISL (${ACTUAL_N} satélites -> 10.53.1.2) ==="
for i in $(seq 1 "${ACTUAL_N}"); do
  docker exec "ntn-sat${i}" env LC_ALL=C ping -c 2 -W 3 10.53.1.2
done

echo "=== [5/8 M8] Iniciando ntn-channel (telemetria N_sat x M_UE + channel_engine_cpp) ==="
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
    --log-csv ${TEL_RAW_CSV} --print-first \
    > ${TEL_LOG} 2>&1
"
for i in $(seq 1 30); do
  if grep -q "\[INIT-UE${ACTUAL_M}\]" "${TEL_LOG}" 2>/dev/null; then
    break
  fi
  sleep 0.2
done

EPOCH_UTC="$(date -u '+%Y-%m-%dT%H:%M:%S.000')"
RUN_START_ISO="$(date -u '+%Y-%m-%dT%H:%M:%SZ')"
INIT_LINE="$(grep "\[INIT\]" "${TEL_LOG}" | head -n 1)"
echo "  ${INIT_LINE}"
grep "\[INIT-UE" "${TEL_LOG}" || true

INIT_DELAY_MS="$(python3 -c "import re; m=re.search(r'delay_us=([0-9.]+)', '${INIT_LINE}'); print(f'{float(m.group(1))/1000.0:.6f}')")"

python3 - <<PY
import re
from pathlib import Path
for i in range(1, int("${ACTUAL_N}") + 1):
    txt = Path(f"${GEN_DIR}/gnb_sat{i}.yml").read_text(encoding="utf-8")
    txt = re.sub(r'epoch_timestamp:\s*"[^"]+"', 'epoch_timestamp: "${EPOCH_UTC}"', txt)
    Path(f"${IPC_DIR}/gnb_m8_sat{i}_rt.yml").write_text(txt, encoding="utf-8")
PY

local_lb_flags=""
if [[ -n "${SNR_ZENITH_DB}" ]]; then
  local_lb_flags+=" --snr-zenith-db ${SNR_ZENITH_DB} --ntn-profile ${NTN_PROFILE}"
fi
if [[ "${TDL_PROFILE}" != "none" ]]; then
  local_lb_flags+=" --tdl-profile ${TDL_PROFILE}"
fi
RF_SATS_FLAG=()
if [[ -n "${HO_CHAIN_IDX}" ]]; then
  RF_SATS_FLAG=(--rf-sats "${HO_CHAIN_IDX}")
fi

docker exec -d ntn-channel bash -c "
  stdbuf -oL -eL ${CH_BIN} \
    --mode multi-leo --num-sats ${ACTUAL_N} --num-ues ${ACTUAL_M} --ipc-dir ${IPC_DIR} \
    ${RF_SATS_FLAG[*]} \
    --backend ${BACKEND} --realtime-pace \
    --ho-gain-profile --ho-chain '${HO_CHAIN_IDX}' --ho-trigger-files '${HO_TRIG_TPL}' \
    --ho-ramp-s ${HO_RAMP_S} \
    --srate 7.68e6 --delay-ms ${INIT_DELAY_MS} --max-delay-ms 12.0 --ta-margin-us ${TA_MARGIN_US} \
    --telemetry ipc://${IPC_DIR}/orbital_telemetry.ipc \
    --kernel /workspace/channel_engine_cpp/kernels/ntn_channel.cl \
    ${local_lb_flags} \
    --stats-ms 500 > ${CH_LOG} 2>&1
"
sleep 1

echo "=== [6/8 M8] Iniciando ${ACTUAL_N} gNBs OCUDU + sib19_updater (--topology) ==="
for i in $(seq 1 "${ACTUAL_N}"); do
  docker exec -d "ntn-sat${i}" bash -c \
    "stdbuf -oL -eL /workspace/build/ocudu/apps/gnb/gnb -c ${IPC_DIR}/gnb_m8_sat${i}_rt.yml > ${IPC_DIR}/gnb${i}_stdout.log 2>&1"
done

for retry in $(seq 1 45); do
  ready=0
  for i in $(seq 1 "${ACTUAL_N}"); do
    if grep -q "Waiting for request" "${IPC_DIR}/gnb_m8_sat${i}.log" 2>/dev/null; then
      ready=$((ready + 1))
    fi
  done
  if [[ "${ready}" -eq "${ACTUAL_N}" ]]; then
    echo "Todos os ${ACTUAL_N} gNBs M8 prontos (${retry}s)!"
    break
  fi
  if [[ "${retry}" -eq 45 ]]; then
    echo "ERRO: apenas ${ready}/${ACTUAL_N} gNBs M8 iniciaram em 45s." >&2
    exit 1
  fi
  sleep 1
done

echo "--- Open5GS AMF (esperado: Number of gNBs is now ${ACTUAL_N}) ---"
docker logs --since "${RUN_START_ISO}" ntn-open5gs 2>&1 | grep -E "gNB|Number of gNB|10\.53\." || true

docker exec -d ntn-channel bash -c "
  python3 /workspace/ran/sib19_updater.py \
    --telemetry ipc://${IPC_DIR}/orbital_telemetry.ipc \
    --topology /workspace/configs/generated/topology.json \
    --only-visible \
    --satellite-idx 0 --period-s 5.0 > ${SIB_LOG} 2>&1
"
for i in $(seq 1 20); do
  if grep -q "\[SIB19 SAT1 #001\]" "${SIB_LOG}" 2>/dev/null; then
    break
  fi
  sleep 0.2
done

echo "=== [7/8 M8] Iniciando ${ACTUAL_M} containers ntn-oaiue-1..${ACTUAL_M} em paralelo ==="
UE_LOGS_MAP=""
for u in $(seq 1 "${ACTUAL_M}"); do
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
txt = pathlib.Path('${TEL_LOG}').read_text(errors='ignore')
m = re.findall(r'ue${u}_dop=([+-]?[0-9.]+)Hz', txt)
if not m:
    m = re.findall(r'\[TEL-M[78][^\n]*doppler_dl=([+-]?[0-9.]+)Hz', txt)
if not m:
    m = re.findall(r'\[INIT-UE${u}\][^\n]*sat1_doppler_dl=([+-]?[0-9.]+)Hz', txt)
print(m[-1] if m else '0')
")"
  echo "  [UE${u}-INIT] ctr=ntn-oaiue-${u} conf=oaiue_ue${u}.conf imsi=${u_imsi} ip=${u_ip} pos=(${u_pos}) dl=${u_dl_ep} ul=${u_ul_ep} initial_fo=${u_dop} Hz"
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
  if [[ -n "${UE_LOGS_MAP}" ]]; then UE_LOGS_MAP+=","; fi
  UE_LOGS_MAP+="${u}=${IPC_DIR}/oaiue_ue${u}_stdout.log"
done

for i in $(seq 1 60); do
  attached=0
  for u in $(seq 1 "${ACTUAL_M}"); do
    u_ip="$(python3 -c "import json; ues=json.load(open('${UES_JSON}'))['ues']; print([x['ip_hint'] for x in ues if x['ue_idx']==${u}][0])")"
    if docker exec "ntn-oaiue-${u}" ip -4 addr show dev oaitun_ue1 2>/dev/null | grep -q "${u_ip}"; then
      attached=$((attached + 1))
    fi
  done
  if [[ "${attached}" -eq "${ACTUAL_M}" ]]; then
    echo "Todos os ${ACTUAL_M} UEs conectados em ${i}s!"
    break
  fi
  if [[ "${i}" -eq 60 ]]; then
    echo "ERRO: apenas ${attached}/${ACTUAL_M} UEs obtiveram IP em 60s." >&2
    for u in $(seq 1 "${ACTUAL_M}"); do
      u_ip="$(python3 -c "import json; ues=json.load(open('${UES_JSON}'))['ues']; print([x['ip_hint'] for x in ues if x['ue_idx']==${u}][0])")"
      echo "=== Diagnóstico UE${u} (esperado ${u_ip}) ===" >&2
      docker exec "ntn-oaiue-${u}" ip -4 addr show dev oaitun_ue1 2>&1 | head -n 5 >&2 || true
      grep -E "Initial sync|PBCH|SIB1|SIB19|NACK|freq_offset|timing_advance_ntn|PRACH|RA succeeded|RRC|Registration|PF match|re-establishment" \
        "${IPC_DIR}/oaiue_ue${u}_stdout.log" 2>/dev/null | tail -n 25 >&2 || true
    done
    echo "=== Diagnóstico gNB1 (PRACH >= 3.0 / RRC / NGAP / UEContext) ===" >&2
    python3 - <<PY >&2
import re
from pathlib import Path
p = Path("${IPC_DIR}/gnb_m8_sat1.log")
pat = re.compile(r"detection_metric=([0-9]+(?:\.[0-9]+)?)")
if p.exists():
    lines = p.read_text(errors="ignore").splitlines()
    hits = [l for l in lines if "PRACH:" in l and (m := pat.search(l)) and float(m.group(1)) >= 3.0]
    ev = [l for l in lines if re.search(r"RRC|NGAP|UEContext|InitialUE|Registration|PUSCH", l) and "PRACH:" not in l]
    print(f"  PRACH reais (>=3.0): {len(hits)}")
    for l in hits[-10:]:
        print("   ", l)
    for l in ev[-20:]:
        print("   ", l)
PY
    echo "=== Diagnóstico Open5GS AMF ===" >&2
    docker logs --since "${RUN_START_ISO}" ntn-open5gs 2>&1 | grep -E "gNB|UE|IMSI|SUCI|Registration|PDU|Error|Warning|Reject" | tail -n 25 >&2 || true
    echo "=== Diagnóstico sib19_updater_m8.log (tail 10) ===" >&2
    tail -n 10 "${SIB_LOG}" 2>/dev/null >&2 || true
    echo "=== Diagnóstico channel_engine_m8.log (tail 20) ===" >&2
    tail -n 20 "${CH_LOG}" 2>/dev/null >&2 || true
    exit 1
  fi
  sleep 1
done

for u in $(seq 1 "${ACTUAL_M}"); do
  docker exec "ntn-oaiue-${u}" ip route replace 10.53.1.0/24 dev oaitun_ue1
done

echo "=== [8/8 M8] Pings 10 Hz paralelos (${PING_COUNT} x 0.1 s) + HO XnAP Multi-UE ==="
HO_RC=0
docker exec ntn-channel bash -c "
  python3 -u /workspace/ran/ho_trigger.py \
    --ho-plan /workspace/configs/generated/ho_plan.json \
    --ues-json /workspace/configs/generated/ues.json \
    --ue-logs '${UE_LOGS_MAP}' \
    --trigger-template '${HO_TRIG_TPL}' \
    --hop-delays '${HO_HOP_DELAYS}' \
    --ue-stagger-s '${UE_STAGGER_S}' \
    --plmn 00101 --tac 7 \
    --ramp-lead-ms '${HO_RAMP_LEAD_MS}' \
    --event-timeout-ms '${HO_EVENT_TIMEOUT_MS}' \
    --epoch-lead-frames 20 --min-fallback-frames 20 --phase-wait-s 6.0 --epoch-timeout-s 15.0 \
    --events-json '${HO_EVENTS_JSON}' \
    > '${HO_LOG}' 2>&1
" &
D_HO_PID=$!

PING_PIDS=()
for u in $(seq 1 "${ACTUAL_M}"); do
  docker exec "ntn-oaiue-${u}" env LC_ALL=C ping -D -I oaitun_ue1 -i 0.1 -c "${PING_COUNT}" 10.53.1.2 \
    > "${LOG_DIR}/m8_${CONST_MODE}_ue${u}_ping.log" 2>&1 &
  PING_PIDS+=($!)
done

for pid in "${PING_PIDS[@]}"; do
  wait "${pid}" || true
done
wait "${D_HO_PID}" || HO_RC=$?

cp -f "${TEL_RAW_CSV}" "${OUT_TEL_CSV}" 2>/dev/null || true
cp -f "${HO_EVENTS_JSON}" "${OUT_HO_JSON}" 2>/dev/null || true
cp -f "${UES_JSON}" "${OUT_UES_JSON}" 2>/dev/null || true
for u in $(seq 1 "${ACTUAL_M}"); do
  cp -f "${IPC_DIR}/m8_tel_ue${u}.csv" "${LOG_DIR}/m8_${CONST_MODE}_ue${u}_telemetry.csv" 2>/dev/null || true
done

echo "--- HO Trigger Log ---"
cat "${HO_LOG}" 2>/dev/null || true
echo "--- Eventos Críticos XnAP / NGAP / RRC ---"
IFS=',' read -ra VIS_SATS_ARR <<< "${HO_CHAIN_IDX}"
for i in "${VIS_SATS_ARR[@]}"; do
  [[ -z "${i}" ]] && continue
  echo "  [gNB${i}]"
  grep -E "Handover|SNStatusTransfer|UEContextRelease|PathSwitch|rrcReconfiguration|rrcReestablishment|UEContextReleaseRequest" \
    "${IPC_DIR}/gnb_m8_sat${i}.log" 2>/dev/null | grep -Ev "PRACH:|measurementReport|SIB19 msg update|Run periodic" || true
done
echo "--- channel_engine_cpp (últimas linhas) ---"
grep -E "HO #[0-9]+ trigger|\[MULTI-DL\]|\[STATS\]" "${CH_LOG}" | tail -n 15 || true
echo "--- Resumo Multi-UE 3D ---"
python3 - <<PY
import csv, json, re
from pathlib import Path

num_ues = int("${ACTUAL_M}")
const_mode = "${CONST_MODE}"
log_dir = Path("${LOG_DIR}")
ipc_dir = Path("${IPC_DIR}")
ues_doc = json.loads(Path("${UES_JSON}").read_text()) if Path("${UES_JSON}").exists() else {"ues": []}
events_doc = json.loads(Path("${HO_EVENTS_JSON}").read_text()) if Path("${HO_EVENTS_JSON}").exists() else {}
by_ue = events_doc.get("by_ue", {})
ch = Path("${CH_LOG}").read_text(errors="ignore") if Path("${CH_LOG}").exists() else ""
slips = re.findall(r"sample_slip=([0-9]+)", ch)
msps = re.findall(r"eff_msps=([0-9.]+)", ch)

for ue in ues_doc.get("ues", []):
    u = int(ue["ue_idx"])
    ping_p = log_dir / f"m8_{const_mode}_ue{u}_ping.log"
    ue_log_p = ipc_dir / f"oaiue_ue{u}_stdout.log"
    tel_p = log_dir / f"m8_{const_mode}_ue{u}_telemetry.csv"
    pings = []
    if ping_p.exists():
        for line in ping_p.read_text(errors="ignore").splitlines():
            m = re.search(r"\[([0-9.]+)\].*icmp_seq=([0-9]+).*(?:time|tempo)=([0-9.]+)\s*ms", line)
            if m:
                pings.append((float(m.group(1)), int(m.group(2)), float(m.group(3))))
    ue_txt = ue_log_p.read_text(errors="ignore") if ue_log_p.exists() else ""
    pcis = re.findall(r"Initial sync successful, PCI:\s*([0-9]+)", ue_txt)
    reests = len(re.findall(r"Initiating RRC re-establishment", ue_txt))
    tel_info = ""
    if tel_p.exists():
        rows = list(csv.DictReader(tel_p.open()))
        if rows:
            r0 = rows[0]
            tel_info = (f"sat1_elev={r0.get('sat1_elev_deg','?')}° range={float(r0.get('sat1_range_m',0))/1000:.3f}km "
                        f"delay={r0.get('sat1_delay_us','?')}us dop={r0.get('sat1_doppler_dl_hz','?')}Hz")
    hit_parts = []
    ramp_s = float("${HO_RAMP_S}")
    for h in by_ue.get(str(u), []):
        t_tr = float(h.get("t_trigger", 0.0) or 0.0)
        t_rp = float(h.get("t_ramp_start", 0.0) or 0.0)
        best = 0.0
        for i in range(1, len(pings)):
            if pings[i][0] >= t_tr - 0.5 and pings[i - 1][0] <= max(t_rp, t_tr) + ramp_s + 5.0:
                best = max(best, (pings[i][0] - pings[i - 1][0]) * 1000.0)
        hit_parts.append(f"HIT #{h.get('hop','?')}={best:.1f}ms")
    print(f"  UE{u} ({ue['ip_hint']} ENU={ue['enu_m']} alt={ue['alt_m']}m): {tel_info} | "
          f"pings={len(pings)}/${PING_COUNT} | PCIs={pcis} | re-estab={reests} | {' '.join(hit_parts)}")

print(f"M8 ({const_mode}, N=${ACTUAL_N}, M={num_ues}): last_eff_msps={msps[-1] if msps else '?'} | "
      f"last_sample_slip={slips[-1] if slips else '?'} | ho_rc=${HO_RC}")
PY
echo "--- Artefatos salvos em ${LOG_DIR}/m8_${CONST_MODE}_* ---"
exit "${HO_RC}"
