#!/usr/bin/env bash
set -euo pipefail

# Validação do Marco 7 — Constelação LEO parametrizável N-sat (Walker-Delta ou TLE/SGP4)
# Executa exclusivamente com containers Docker prefixo `ntn-*` (sem sudo no servidor galactus).
#
# Exemplos:
#   ./scripts/validate_m7_constellation.sh --mode docker --constellation walker --num-sats 5 opencl
#   ./scripts/validate_m7_constellation.sh --mode docker --mode walker --num-sats 5 opencl
#   ./scripts/validate_m7_constellation.sh --mode docker --mode tle --tle-file configs/tle/sample_leo_5sat.tle opencl

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

RUNTIME_MODE="${NTN_MODE:-docker}"
CONST_MODE="walker"
NUM_SATS="${NUM_SATS:-5}"
PLANES="${PLANES:-0}"
ALTITUDE_KM="${ALTITUDE_KM:-600.0}"
INCLINATION_DEG="${INCLINATION_DEG:-53.0}"
TLE_FILE=""
MAX_SATS="${MAX_SATS:-5}"
MIN_ELEV_DEG="${MIN_ELEV_DEG:-10.0}"
WINDOW_S="${WINDOW_S:-90.0}"
BACKEND="opencl"

PING_COUNT="${PING_COUNT:-550}"
HO_RAMP_LEAD_MS="${HO_RAMP_LEAD_MS:-60}"
HO_RAMP_S="${HO_RAMP_S:-0.25}"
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
    --constellation)
      CONST_MODE="${2:?Falta valor para --constellation (walker|tle)}"
      shift 2
      ;;
    --num-sats)
      NUM_SATS="${2:?Falta valor para --num-sats}"
      shift 2
      ;;
    --planes)
      PLANES="${2:?Falta valor para --planes}"
      shift 2
      ;;
    --altitude-km)
      ALTITUDE_KM="${2:?Falta valor para --altitude-km}"
      shift 2
      ;;
    --inclination-deg)
      INCLINATION_DEG="${2:?Falta valor para --inclination-deg}"
      shift 2
      ;;
    --tle-file)
      TLE_FILE="${2:?Falta valor para --tle-file}"
      shift 2
      ;;
    --max-sats)
      MAX_SATS="${2:?Falta valor para --max-sats}"
      shift 2
      ;;
    --min-elev-deg)
      MIN_ELEV_DEG="${2:?Falta valor para --min-elev-deg}"
      shift 2
      ;;
    --window-s)
      WINDOW_S="${2:?Falta valor para --window-s}"
      shift 2
      ;;
    opencl|cpu)
      BACKEND="$1"
      shift
      ;;
    -h|--help)
      echo "Uso: $0 [--mode docker] [--constellation walker|tle] [--num-sats N] [--planes P] [--altitude-km km] [--tle-file path] [--max-sats N] [--min-elev-deg deg] [--window-s s] [opencl|cpu]"
      exit 0
      ;;
    *)
      echo "ERRO: argumento desconhecido '$1'" >&2
      exit 2
      ;;
  esac
done

if [[ "${RUNTIME_MODE}" != "docker" ]]; then
  echo "ERRO: validate_m7_constellation.sh requer --mode docker (sem sudo)." >&2
  exit 2
fi
if [[ "${CONST_MODE}" == "tle" && -z "${TLE_FILE}" ]]; then
  TLE_FILE="configs/tle/sample_leo_5sat.tle"
fi

IPC_DIR="/tmp/ntn5g"
LOG_DIR="${PROJECT_ROOT}/logs"
GEN_DIR="${PROJECT_ROOT}/configs/generated"
TOPO_JSON="${GEN_DIR}/topology.json"
HO_PLAN_JSON="${GEN_DIR}/ho_plan.json"
ISL_DELAYS_JSON="${IPC_DIR}/isl_delays.json"
ISL_STATE="${IPC_DIR}/isl_state.json"
CH_LOG="${IPC_DIR}/channel_engine_m7.log"
TEL_LOG="${IPC_DIR}/telemetry_m7.log"
SIB_LOG="${IPC_DIR}/sib19_updater_m7.log"
HO_LOG="${IPC_DIR}/ho_trigger_m7.log"
HO_EVENTS_JSON="${IPC_DIR}/ho_events_m7.json"
TEL_RAW_CSV="${IPC_DIR}/m7_raw_tel.csv"
PING_LOG="${LOG_DIR}/m7_${CONST_MODE}_ping.log"
OUT_CSV="${LOG_DIR}/m7_${CONST_MODE}_telemetry.csv"

RAN_IMAGE="${NTN_RAN_IMAGE:-ntn-ran:latest}"
CH_IMAGE="${NTN_CHANNEL_IMAGE:-ntn-channel:latest}"
NS3_IMAGE="${NTN_NS3_IMAGE:-ntn-ns3:latest}"
CH_BIN="/workspace/build/channel_engine_cpp_docker/channel_engine"

cleanup_docker() {
  echo "=== [Cleanup Docker M7] Encerrando exclusivamente containers e redes ntn-* ==="
  "${SCRIPT_DIR}/setup_docker_net.sh" down >/dev/null 2>&1 || true
}
trap cleanup_docker EXIT

mkdir -p "${LOG_DIR}" "${IPC_DIR}" "${GEN_DIR}"
chmod 0777 "${LOG_DIR}" "${IPC_DIR}" "${GEN_DIR}" 2>/dev/null || true

# Garante limpeza de artefatos IPC/logs anteriores (fallback via container sob userns-remap)
rm -f "${IPC_DIR}"/*.ipc "${IPC_DIR}"/*.log "${IPC_DIR}"/*.csv "${IPC_DIR}"/*.json \
  "${IPC_DIR}"/ho_ramp_start* "${IPC_DIR}"/gnb_m7_*_rt.yml "${PING_LOG}" 2>/dev/null || \
docker run --rm --name ntn-clean-m7 -v "${IPC_DIR}:${IPC_DIR}" "${CH_IMAGE}" \
  rm -f "${IPC_DIR}"/*.ipc "${IPC_DIR}"/*.log "${IPC_DIR}"/*.csv "${IPC_DIR}"/*.json \
  "${IPC_DIR}"/ho_ramp_start* "${IPC_DIR}"/gnb_m7_*_rt.yml

if ! docker info >/dev/null 2>&1; then
  echo "ERRO: daemon Docker inacessível." >&2
  exit 1
fi

# Garante sgp4 em ntn-channel e --topology em ntn-ns3
if ! docker run --rm "${CH_IMAGE}" python3 -c "import sgp4" >/dev/null 2>&1; then
  echo "=== [Prep M7] Reconstruindo ${CH_IMAGE} com python3-sgp4 ==="
  docker build --network="${DOCKER_BUILD_NET:-default}" -t "${CH_IMAGE}" \
    -f "${PROJECT_ROOT}/docker/Dockerfile.channel" "${PROJECT_ROOT}/docker"
fi
if ! docker run --rm "${NS3_IMAGE}" --help 2>&1 | grep -q -- "--topology"; then
  echo "=== [Prep M7] Atualizando ${NS3_IMAGE} incrementalmente com --topology ==="
  docker build --network="${DOCKER_BUILD_NET:-default}" -t "${NS3_IMAGE}" \
    -f "${PROJECT_ROOT}/docker/Dockerfile.ns3.incremental" "${PROJECT_ROOT}/orbital_hypatia_ns3"
fi

echo "=== [1/7 M7] Gerando constelação (${CONST_MODE}) em configs/generated/ ==="
GEN_ARGS=(--mode "${CONST_MODE}" --min-elev-deg "${MIN_ELEV_DEG}" --window-s "${WINDOW_S}" --validity-dur "${NTN_VALIDITY_DUR}" --ipc-dir "${IPC_DIR}" --out-dir /workspace/configs/generated)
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
HO_CHAIN_IDX="$(python3 -c "import json; print(','.join(str(x) for x in json.load(open('${HO_PLAN_JSON}'))['ho_chain_indices']))")"
HO_TRIG_CSV="$(python3 -c "import json; print(json.load(open('${HO_PLAN_JSON}'))['trigger_files'])")"
GW_SAT_IDX="$(python3 -c "import json; print(json.load(open('${TOPO_JSON}'))['feeder_link']['sat_index'])")"
echo "  Constelação pronta: N=${ACTUAL_N} | ho_chain=${HO_CHAIN_IDX} | gw_sat=${GW_SAT_IDX}"

echo "=== [2/7 M7] Build incremental + ctest de channel_engine_cpp em ${CH_IMAGE} ==="
docker run --rm --name ntn-ch-build-m7 \
  -v "${PROJECT_ROOT}:/workspace" \
  -v ntn-build:/workspace/build \
  "${CH_IMAGE}" \
  bash -euo pipefail -c "
    cmake -S /workspace/channel_engine_cpp -B /workspace/build/channel_engine_cpp_docker -G Ninja \
      -DCMAKE_BUILD_TYPE=Release -DENABLE_OPENCL=ON -DENABLE_NATIVE_ARCH=ON -DBUILD_TESTING=ON
    cmake --build /workspace/build/channel_engine_cpp_docker -j \$(nproc)
    ctest --test-dir /workspace/build/channel_engine_cpp_docker --output-on-failure
  "

echo "=== [3/7 M7] Subindo rede Docker VXLAN + ns-3.43 grafo ISL + Open5GS (N=${ACTUAL_N}) ==="
NUM_SATS="${ACTUAL_N}" TOPOLOGY_JSON="${TOPO_JSON}" ISL_DELAYS_JSON="${ISL_DELAYS_JSON}" \
  NS3_DURATION_S=280 START_SATS=1 \
  "${SCRIPT_DIR}/setup_docker_net.sh" up

echo "=== [4/7 M7] Validando pings multi-hop ISL (0% perda de todos os ${ACTUAL_N} satélites -> 10.53.1.2) ==="
for i in $(seq 1 "${ACTUAL_N}"); do
  docker exec "ntn-sat${i}" env LC_ALL=C ping -c 2 -W 3 10.53.1.2
done

echo "=== [5/7 M7] Iniciando ntn-channel (telemetria N-sat + delays ISL 3D + channel_engine_cpp) ==="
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
    --isl-delays-out ${ISL_DELAYS_JSON} \
    --isl-state ${ISL_STATE} \
    --interval-ms 100 --duration-s 220 \
    --log-csv ${TEL_RAW_CSV} --print-first \
    > ${TEL_LOG} 2>&1
"
for i in $(seq 1 30); do
  if grep -q "\[INIT-SAT${ACTUAL_N}\]" "${TEL_LOG}" 2>/dev/null || \
     ([[ "${ACTUAL_N}" -eq 1 ]] && grep -q "\[INIT\]" "${TEL_LOG}" 2>/dev/null); then
    break
  fi
  sleep 0.2
done

EPOCH_UTC="$(date -u '+%Y-%m-%dT%H:%M:%S.000')"
RUN_START_ISO="$(date -u '+%Y-%m-%dT%H:%M:%SZ')"
INIT_LINE="$(grep "\[INIT\]" "${TEL_LOG}" | head -n 1)"
echo "  ${INIT_LINE}"
grep "\[INIT-SAT" "${TEL_LOG}" || true

INIT_DELAY_MS="$(python3 -c "import re; m=re.search(r'delay_us=([0-9.]+)', '${INIT_LINE}'); print(f'{float(m.group(1))/1000.0:.6f}')")"

# Atualiza epoch_timestamp UTC ao vivo nos gnb_sat{i}.yml gerados -> ${IPC_DIR}/gnb_m7_sat{i}_rt.yml
python3 - <<PY
import re
from pathlib import Path
for i in range(1, int("${ACTUAL_N}") + 1):
    txt = Path(f"${GEN_DIR}/gnb_sat{i}.yml").read_text(encoding="utf-8")
    txt = re.sub(r'epoch_timestamp:\s*"[^"]+"', 'epoch_timestamp: "${EPOCH_UTC}"', txt)
    Path(f"${IPC_DIR}/gnb_m7_sat{i}_rt.yml").write_text(txt, encoding="utf-8")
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
    --mode multi-leo --num-sats ${ACTUAL_N} --ipc-dir ${IPC_DIR} \
    ${RF_SATS_FLAG[*]} \
    --backend ${BACKEND} --realtime-pace \
    --ho-gain-profile --ho-chain '${HO_CHAIN_IDX}' --ho-trigger-files '${HO_TRIG_CSV}' \
    --ho-ramp-s ${HO_RAMP_S} \
    --srate 7.68e6 --delay-ms ${INIT_DELAY_MS} --max-delay-ms 12.0 --ta-margin-us ${TA_MARGIN_US} \
    --telemetry ipc://${IPC_DIR}/orbital_telemetry.ipc \
    --kernel /workspace/channel_engine_cpp/kernels/ntn_channel.cl \
    ${local_lb_flags} \
    --stats-ms 500 > ${CH_LOG} 2>&1
"
sleep 1

echo "=== [6/7 M7] Iniciando ${ACTUAL_N} gNBs OCUDU + sib19_updater (--topology) + ntn-oaiue ==="
for i in $(seq 1 "${ACTUAL_N}"); do
  docker exec -d "ntn-sat${i}" bash -c \
    "stdbuf -oL -eL /workspace/build/ocudu/apps/gnb/gnb -c ${IPC_DIR}/gnb_m7_sat${i}_rt.yml > ${IPC_DIR}/gnb${i}_stdout.log 2>&1"
done

for retry in $(seq 1 45); do
  ready=0
  for i in $(seq 1 "${ACTUAL_N}"); do
    if grep -q "Waiting for request" "${IPC_DIR}/gnb_m7_sat${i}.log" 2>/dev/null; then
      ready=$((ready + 1))
    fi
  done
  if [[ "${ready}" -eq "${ACTUAL_N}" ]]; then
    echo "Todos os ${ACTUAL_N} gNBs M7 prontos (${retry}s)!"
    break
  fi
  if [[ "${retry}" -eq 45 ]]; then
    echo "ERRO: apenas ${ready}/${ACTUAL_N} gNBs M7 iniciaram em 45s." >&2
    for i in $(seq 1 "${ACTUAL_N}"); do
      echo "--- gnb${i}_stdout.log ---"
      tail -n 10 "${IPC_DIR}/gnb${i}_stdout.log" 2>/dev/null || true
    done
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

LIVE_DOPPLER_DL="$(python3 -c "
import re, pathlib
txt = pathlib.Path('${TEL_LOG}').read_text(errors='ignore')
m = re.findall(r'\[TEL-M7[^\n]*doppler_dl=([+-]?[0-9.]+)Hz', txt)
if not m:
    m = re.findall(r'\[INIT\][^\n]*doppler_dl=([+-]?[0-9.]+)Hz', txt)
print(m[-1] if m else '0')
")"
echo "  [UE-INIT] LIVE_DOPPLER_DL=${LIVE_DOPPLER_DL} Hz (SAT1 ao vivo)"

docker rm -f ntn-oaiue >/dev/null 2>&1 || true
docker run -d --name ntn-oaiue \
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
  bash -c "cd /workspace/openairinterface5g/cmake_targets/ran_build/build && ./nr-uesoftmodem \
    -O /workspace/configs/oai/oaiue_ntn_leo_n256.conf \
    --band 256 -C 2185000000 --CO -190000000 -r 25 --numerology 0 --ssb 60 \
    --cont-fo-comp 3 --initial-fo ${LIVE_DOPPLER_DL} \
    --uecap_file /workspace/configs/oai/uecap_ports1.xml \
    --device.name oai_zmqdevif \
    --zmq.[0].tx_channels ipc://${IPC_DIR}/ue1_ul_in.ipc \
    --zmq.[0].rx_channels ipc://${IPC_DIR}/ue1_dl_in.ipc \
    --log_config.global_log_options level,nocolor,time \
    > ${IPC_DIR}/oaiue_stdout.log 2>&1" >/dev/null

for i in $(seq 1 60); do
  if docker exec ntn-oaiue ip -4 addr show dev oaitun_ue1 2>/dev/null | grep -q "10.45.1.2"; then
    echo "Attach M7 (${CONST_MODE}) concluído em ${i}s! oaitun_ue1 = 10.45.1.2"
    break
  fi
  sleep 1
done

if ! docker exec ntn-oaiue ip -4 addr show dev oaitun_ue1 2>/dev/null | grep -q "10.45.1.2"; then
  echo "ERRO: oaitun_ue1 não obteve 10.45.1.2 em 60s." >&2
  echo "--- SIB19 / Initial sync / PBCH (OAI UE) ---" >&2
  grep -E "Initial sync|PBCH|SIB1|NACK|freq_offset|timing_advance_ntn|RA succeeded|Registration" "${IPC_DIR}/oaiue_stdout.log" 2>/dev/null | tail -n 25 >&2 || true
  echo "--- Tail oaiue_stdout.log ---" >&2
  tail -n 25 "${IPC_DIR}/oaiue_stdout.log" >&2 || true
  echo "--- Tail sib19_updater_m7.log ---" >&2
  tail -n 10 "${SIB_LOG}" >&2 || true
  echo "--- Tail channel_engine_m7.log ---" >&2
  tail -n 15 "${CH_LOG}" >&2 || true
  exit 1
fi

docker exec ntn-oaiue ip route replace 10.53.1.0/24 dev oaitun_ue1

echo "=== [7/7 M7] Executando ping 10 Hz (${PING_COUNT} x 0.1 s) + HO plan (${HO_PLAN_JSON}) ==="
HO_RC=0
docker exec ntn-channel bash -c "
  python3 -u /workspace/ran/ho_trigger.py \
    --ho-plan /workspace/configs/generated/ho_plan.json \
    --ue-log '${IPC_DIR}/oaiue_stdout.log' \
    --plmn 00101 --tac 7 \
    --ramp-lead-ms '${HO_RAMP_LEAD_MS}' \
    --epoch-lead-frames 20 --min-fallback-frames 20 --phase-wait-s 6.0 --epoch-timeout-s 15.0 \
    --events-json '${HO_EVENTS_JSON}' \
    > '${HO_LOG}' 2>&1
" &
D_HO_PID=$!

docker exec ntn-oaiue env LC_ALL=C ping -D -I oaitun_ue1 -i 0.1 -c "${PING_COUNT}" 10.53.1.2 > "${PING_LOG}" 2>&1 || true
wait "${D_HO_PID}" || HO_RC=$?

echo "--- HO Trigger Log ---"
cat "${HO_LOG}" 2>/dev/null || true
echo "--- Resumo Ping 10 Hz ---"
tail -n 5 "${PING_LOG}" || true
echo "--- Eventos Críticos XnAP / NGAP / RRC (gNBs visíveis, sem truncar por setup) ---"
IFS=',' read -ra VIS_SATS_ARR <<< "${HO_CHAIN_IDX}"
for i in "${VIS_SATS_ARR[@]}"; do
  [[ -z "${i}" ]] && continue
  echo "  [gNB${i}]"
  grep -E "Handover|SNStatusTransfer|UEContextRelease|PathSwitch|rrcReconfiguration|rrcReestablishment|UEContextReleaseRequest|HO" \
    "${IPC_DIR}/gnb_m7_sat${i}.log" 2>/dev/null | grep -Ev "PRACH:|measurementReport|SIB19 msg update|Run periodic" || true
done
echo "--- Detecções reais de PRACH (detection_metric >= 3.0) ---"
python3 - <<PY
import re
from pathlib import Path
pat = re.compile(r"detection_metric=([0-9]+(?:\.[0-9]+)?)")
vis = [x.strip() for x in "${HO_CHAIN_IDX}".split(",") if x.strip()]
for idx_s in vis:
    p = Path(f"${IPC_DIR}/gnb_m7_sat{idx_s}.log")
    if not p.exists():
        continue
    hits = []
    total_prach = 0
    for line in p.read_text(errors="ignore").splitlines():
        if "PRACH:" not in line:
            continue
        total_prach += 1
        m = pat.search(line)
        if m and float(m.group(1)) >= 3.0:
            hits.append(line)
    print(f"  [gNB{idx_s} PCI={idx_s}] PRACH reais (>=3.0): {len(hits)} (total bruto={total_prach})")
    for h in hits[:15]:
        print(f"    {h}")
PY
echo "--- SIB19 Updater (visíveis) ---"
tail -n 10 "${SIB_LOG}" 2>/dev/null || true
echo "--- channel_engine_cpp (eff_msps, pesos, sample_slip) ---"
grep -E "HO #[0-9]+ trigger|\[MULTI-DL\]|\[STATS\]" "${CH_LOG}" | tail -n 15 || true
echo "--- OAI UE PCIs / re-establishments ---"
grep -E "Initial sync successful|re-establishment|max RETX|RA succeeded|handoverFailure" "${IPC_DIR}/oaiue_stdout.log" 2>/dev/null | head -n 30 || true
echo "--- Resumo CSV / telemetria ---"
cp -f "${TEL_RAW_CSV}" "${OUT_CSV}" 2>/dev/null || true
python3 - <<PY
import json, re
from pathlib import Path
ch = Path("${CH_LOG}").read_text(errors="ignore") if Path("${CH_LOG}").exists() else ""
ue = Path("${IPC_DIR}/oaiue_stdout.log").read_text(errors="ignore") if Path("${IPC_DIR}/oaiue_stdout.log").exists() else ""
slips = re.findall(r"sample_slip=([0-9]+)", ch)
msps = re.findall(r"eff_msps=([0-9.]+)", ch)
pcis = re.findall(r"Initial sync successful, PCI:\s*([0-9]+)", ue)
reests = len(re.findall(r"Initiating RRC re-establishment", ue))

events = json.loads(Path("${HO_EVENTS_JSON}").read_text()) if Path("${HO_EVENTS_JSON}").exists() else {}
hops = events.get("hops", [])
pings = []
ping_path = Path("${PING_LOG}")
if ping_path.exists():
    for line in ping_path.read_text(errors="ignore").splitlines():
        m = re.search(r"\[([0-9.]+)\].*icmp_seq=([0-9]+).*(?:time|tempo)=([0-9.]+)\s*ms", line)
        if m:
            pings.append((float(m.group(1)), int(m.group(2)), float(m.group(3))))

def max_gap_in(t_start: float, t_end: float) -> float:
    best = 0.0
    for i in range(1, len(pings)):
        if pings[i][0] >= t_start and pings[i - 1][0] <= t_end:
            best = max(best, (pings[i][0] - pings[i - 1][0]) * 1000.0)
    return best

hit_parts = []
if len(pings) >= 2:
    ramp_s = float("${HO_RAMP_S}")
    for h in hops:
        t_tr = float(h.get("t_trigger", 0.0) or 0.0)
        t_rp = float(h.get("t_ramp_start", 0.0) or 0.0)
        if t_tr > 0.0:
            hit_ms = max_gap_in(t_tr - 0.5, max(t_rp, t_tr) + ramp_s + 5.0)
            hit_parts.append(f"HIT #{h.get('hop', '?')} (PCI {h.get('serving_pci', '?')}->{h.get('target_pci', '?')})={hit_ms:.1f} ms")
if hit_parts:
    print(" | ".join(hit_parts) + f" | Recebidos: {len(pings)}/${PING_COUNT}")
print(f"M7 ({'${CONST_MODE}'}, N=${ACTUAL_N}): PCIs={pcis} | re-estab={reests} | last_eff_msps={msps[-1] if msps else '?'} | last_sample_slip={slips[-1] if slips else '?'} | ho_rc=${HO_RC}")
PY
echo "--- Logs salvos: ${PING_LOG}, ${OUT_CSV} ---"
exit "${HO_RC}"
