#!/usr/bin/env bash
set -euo pipefail

# Validação do Marco 10 — Perfis 3GPP TR 38.811 + Wideband 5 / 10 / 20 MHz (n256, 15 kHz SCS)
# Executa exclusivamente com containers Docker prefixo `ntn-*` (sem sudo no galactus).
#
# Exemplos:
#   ./scripts/validate_m10_channel_wideband.sh --mode docker --constellation walker --num-sats 5 --num-ues 1 --channel-profile all --bandwidth-mhz 5 opencl
#   ./scripts/validate_m10_channel_wideband.sh --mode docker --constellation walker --num-sats 5 --num-ues 1 --channel-profile rural --bandwidth-mhz all opencl

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

RUNTIME_MODE="${NTN_MODE:-docker}"
CONST_MODE="walker"
NUM_SATS="${NUM_SATS:-5}"
NUM_UES="${NUM_UES:-1}"
CHANNEL_PROFILE="rural"
BW_MHZ="5"
LOS_MODE="${LOS_MODE:-auto}"
LOS_WARMUP_S="${LOS_WARMUP_S:-20.0}"
NLOS_TDL="${NLOS_TDL:-ntn-tdl-a}"
CHANNEL_SEED="${CHANNEL_SEED:-20903}"
TLE_FILE=""
MAX_SATS="${MAX_SATS:-5}"
MIN_ELEV_DEG="${MIN_ELEV_DEG:-10.0}"
WINDOW_S="${WINDOW_S:-105.0}"
BACKEND="opencl"

PING_COUNT="${PING_COUNT:-450}"
TCP_PROBE_SECONDS="${TCP_PROBE_SECONDS:-4}"
IPERF_SECONDS="${IPERF_SECONDS:-${TCP_PROBE_SECONDS}}"
HO_RAMP_S="${HO_RAMP_S:-0.005}"
SNR_ZENITH_DB="${SNR_ZENITH_DB:-18.5}"
TA_MARGIN_US="${TA_MARGIN_US:-1.5}"
NTN_VALIDITY_DUR="${NTN_VALIDITY_DUR:-40}"
SI_WINDOW_LENGTH="${SI_WINDOW_LENGTH:-320}"
SIB2_PERIOD="${SIB2_PERIOD:-64}"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --mode) RUNTIME_MODE="${2:?Falta valor para --mode}"; shift 2 ;;
    --constellation) CONST_MODE="${2:?Falta valor para --constellation}"; shift 2 ;;
    --num-sats) NUM_SATS="${2:?Falta valor para --num-sats}"; shift 2 ;;
    --num-ues) NUM_UES="${2:?Falta valor para --num-ues}"; shift 2 ;;
    --channel-profile) CHANNEL_PROFILE="${2:?Falta valor para --channel-profile}"; shift 2 ;;
    --bandwidth-mhz) BW_MHZ="${2:?Falta valor para --bandwidth-mhz}"; shift 2 ;;
    --los-mode) LOS_MODE="${2:?Falta valor para --los-mode}"; shift 2 ;;
    --los-warmup-s) LOS_WARMUP_S="${2:?Falta valor para --los-warmup-s}"; shift 2 ;;
    --nlos-tdl) NLOS_TDL="${2:?Falta valor para --nlos-tdl}"; shift 2 ;;
    --channel-seed) CHANNEL_SEED="${2:?Falta valor para --channel-seed}"; shift 2 ;;
    --tle-file) TLE_FILE="${2:?Falta valor para --tle-file}"; shift 2 ;;
    --max-sats) MAX_SATS="${2:?Falta valor para --max-sats}"; shift 2 ;;
    --window-s) WINDOW_S="${2:?Falta valor para --window-s}"; shift 2 ;;
    opencl|cpu) BACKEND="$1"; shift ;;
    -h|--help)
      echo "Uso: $0 --mode docker|local --constellation walker|tle --num-sats 5 --num-ues 1 --channel-profile rural|suburban|urban|dense-urban|all --bandwidth-mhz 5|10|20|all [--los-mode auto|los|nlos] [--nlos-tdl ntn-tdl-a|ntn-tdl-c] [--channel-seed int] [opencl|cpu]"
      exit 0
      ;;
    *) echo "ERRO: argumento desconhecido '$1'" >&2; exit 2 ;;
  esac
done

if [[ "${RUNTIME_MODE}" == "local" ]]; then
  echo "=== [M10 local] Executando validação de build, CTest e testes Python wideband/TR 38.811 ==="
  cmake -S "${PROJECT_ROOT}/channel_engine_cpp" -B "${PROJECT_ROOT}/build/channel_engine_cpp" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DENABLE_OPENCL=ON -DBUILD_TESTING=ON
  cmake --build "${PROJECT_ROOT}/build/channel_engine_cpp" -j "$(nproc)"
  ctest --test-dir "${PROJECT_ROOT}/build/channel_engine_cpp" --output-on-failure
  python3 -m unittest discover -s "${PROJECT_ROOT}/tests" -v
  exit 0
fi

if [[ "${RUNTIME_MODE}" != "docker" ]]; then
  echo "ERRO: --mode inválido '${RUNTIME_MODE}' (docker|local)" >&2
  exit 2
fi
if [[ "${CONST_MODE}" == "tle" && -z "${TLE_FILE}" ]]; then
  TLE_FILE="configs/tle/sample_leo_5sat.tle"
fi

case "${CHANNEL_PROFILE}" in
  rural|suburban|urban|dense-urban|all) ;;
  *) echo "ERRO: --channel-profile inválido '${CHANNEL_PROFILE}'" >&2; exit 2 ;;
esac
case "${BW_MHZ}" in
  5|10|20|all) ;;
  *) echo "ERRO: --bandwidth-mhz inválido '${BW_MHZ}'" >&2; exit 2 ;;
esac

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
  echo "=== [Cleanup Docker M10] Encerrando exclusivamente containers e redes ntn-* ==="
  "${SCRIPT_DIR}/setup_docker_net.sh" down >/dev/null 2>&1 || true
}
trap cleanup_docker EXIT

mkdir -p "${LOG_DIR}" "${IPC_DIR}" "${GEN_DIR}"
chmod 0777 "${LOG_DIR}" "${IPC_DIR}" "${GEN_DIR}" 2>/dev/null || true

if ! docker info >/dev/null 2>&1; then
  echo "ERRO: daemon Docker inacessível." >&2
  exit 1
fi

run_tcp_probe() {
  local direction="$1"
  local port="$2"
  local out_json="$3"
  local log_file="$4"
  local dur_s="$5"
  local ok=0

  echo "[TCP-PROBE] dir=${direction} port=${port} dur=${dur_s}s" >> "${log_file}"
  if [[ "${direction}" == "ul" ]]; then
    # Server em ntn-open5gs conta bytes efetivamente recebidos e escreve JSON no stdout (não depende de mount IPC).
    timeout $((dur_s + 14)) docker exec ntn-open5gs python3 -u -c "
import json, socket, time
srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(('0.0.0.0', ${port}))
srv.listen(1)
srv.settimeout(8.0)
total = 0
t0 = None
try:
    conn, _ = srv.accept()
    conn.settimeout(8.0)
    t0 = time.monotonic()
    while True:
        try:
            data = conn.recv(65536)
        except OSError:
            break
        if not data:
            break
        total += len(data)
    conn.close()
except OSError:
    pass
finally:
    srv.close()
dt = max((time.monotonic() - t0) if t0 is not None else 0.0, 1e-6)
bps = (total * 8.0 / dt) if total > 0 else None
print(json.dumps({'tool': 'python3_tcp_probe', 'direction': 'ul', 'bytes': total, 'duration_s': round(dt, 4), 'end': {'sum_received': {'bits_per_second': bps}}}))
" > "${out_json}" 2>> "${log_file}" &
    local srv_pid=$!
    sleep 0.6
    timeout $((dur_s + 10)) docker exec ntn-oaiue-1 python3 -u -c "
import socket, time
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.settimeout(8.0)
buf = b'x' * 32768
sent = 0
try:
    s.connect(('10.53.1.2', ${port}))
    end = time.monotonic() + ${dur_s}
    while time.monotonic() < end:
        s.sendall(buf)
        sent += len(buf)
    try:
        s.shutdown(socket.SHUT_WR)
    except OSError:
        pass
except OSError as e:
    print(f'[TCP-PROBE-UL-CLI] err={e} sent={sent}', flush=True)
finally:
    s.close()
print(f'[TCP-PROBE-UL-CLI] sent={sent}', flush=True)
" >> "${log_file}" 2>&1 || true
    wait "${srv_pid}" || true
  else
    docker exec -d ntn-open5gs python3 -u -c "
import socket, time
srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(('0.0.0.0', ${port}))
srv.listen(1)
srv.settimeout(8.0)
buf = b'x' * 32768
try:
    conn, _ = srv.accept()
    conn.settimeout(8.0)
    end = time.monotonic() + ${dur_s}
    while time.monotonic() < end:
        try:
            conn.sendall(buf)
        except OSError:
            break
    try:
        conn.shutdown(socket.SHUT_WR)
    except OSError:
        pass
    conn.close()
except OSError:
    pass
finally:
    srv.close()
" >/dev/null 2>> "${log_file}" || true
    sleep 0.6
    timeout $((dur_s + 12)) docker exec ntn-oaiue-1 python3 -u -c "
import json, socket, time
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.settimeout(8.0)
total = 0
t0 = None
try:
    s.connect(('10.53.1.2', ${port}))
    t0 = time.monotonic()
    while True:
        try:
            data = s.recv(65536)
        except OSError:
            break
        if not data:
            break
        total += len(data)
except OSError:
    pass
finally:
    s.close()
dt = max((time.monotonic() - t0) if t0 is not None else 0.0, 1e-6)
bps = (total * 8.0 / dt) if total > 0 else None
print(json.dumps({'tool': 'python3_tcp_probe', 'direction': 'dl', 'bytes': total, 'duration_s': round(dt, 4), 'end': {'sum_received': {'bits_per_second': bps}}}))
" > "${out_json}" 2>> "${log_file}" || true
  fi

  cat "${out_json}" >> "${log_file}" 2>/dev/null || true
  echo "" >> "${log_file}"
  if python3 -c "import json,sys; d=json.load(open('${out_json}')); b=d.get('bytes',0); bps=d.get('end',{}).get('sum_received',{}).get('bits_per_second'); sys.exit(0 if (b and b > 0 and bps and bps > 0) else 1)" 2>/dev/null; then
    ok=1
  fi
  return $((1 - ok))
}

run_combo() {
  local cur_prof="$1"
  local cur_bw="$2"
  local tag="${cur_prof}_${cur_bw}mhz"
  local ch_log="${IPC_DIR}/channel_engine_m10.log"
  local tel_log="${IPC_DIR}/telemetry_m10.log"
  local sib_log="${IPC_DIR}/sib19_updater_m10.log"
  local ho_log="${IPC_DIR}/ho_trigger_m10.log"
  local ho_events_json="${IPC_DIR}/ho_events_m10.json"
  local tel_raw_csv="${IPC_DIR}/m10_${tag}_raw_tel.csv"

  local tcp_probe_log="${IPC_DIR}/m10_tcp_probe.log"
  local ul_json="${LOG_DIR}/m10_${tag}_iperf_ul.json"
  local dl_json="${LOG_DIR}/m10_${tag}_iperf_dl.json"
  local ping_count_cur="${PING_COUNT}"
  local ho_confirm_timeout_s="10.0"
  local ho_epoch_timeout_s="15.0"
  local ho_max_wait_s="28.0"
  local n_rb srate_hz oai_ssb
  case "${cur_bw}" in
    5)  n_rb=25;  srate_hz="7.68e6";  oai_ssb=60 ;;
    10) n_rb=52;  srate_hz="15.36e6"; oai_ssb=62 ;;
    20)
      n_rb=106; srate_hz="30.72e6"; oai_ssb=66
      ping_count_cur=550
      ho_confirm_timeout_s="15.0"
      ho_epoch_timeout_s="20.0"
      ho_max_wait_s="35.0"
      ;;
  esac

  echo ""
  echo "============================================================================"
  echo "  MARCO 10 — PROFILE=${cur_prof} | BW=${cur_bw} MHz (${n_rb} PRB, ${srate_hz} Hz, --ssb ${oai_ssb}) | ${BACKEND}"
  echo "============================================================================"

  cleanup_docker
  rm -f "${IPC_DIR}"/*.ipc "${IPC_DIR}"/*.log "${IPC_DIR}"/*.csv "${IPC_DIR}"/*.json \
    "${IPC_DIR}"/ho_ramp_start* "${IPC_DIR}"/gnb_m10_*_rt.yml 2>/dev/null || \
  docker run --rm --name ntn-clean-m10 -v "${IPC_DIR}:${IPC_DIR}" "${CH_IMAGE}" \
    rm -f "${IPC_DIR}"/*.ipc "${IPC_DIR}"/*.log "${IPC_DIR}"/*.csv "${IPC_DIR}"/*.json \
    "${IPC_DIR}"/ho_ramp_start* "${IPC_DIR}"/gnb_m10_*_rt.yml

  local gen_args=(
    --mode "${CONST_MODE}"
    --min-elev-deg "${MIN_ELEV_DEG}"
    --window-s "${WINDOW_S}"
    --validity-dur "${NTN_VALIDITY_DUR}"
    --si-window-length "${SI_WINDOW_LENGTH}"
    --sib2-period "${SIB2_PERIOD}"
    --bandwidth-mhz "${cur_bw}"
    --log-prefix gnb_m10_sat
    --ipc-dir "${IPC_DIR}"
    --out-dir /workspace/configs/generated
    --num-ues "${NUM_UES}"
  )
  if [[ "${CONST_MODE}" == "walker" ]]; then
    gen_args+=(--num-sats "${NUM_SATS}")
  else
    gen_args+=(--tle-file "/workspace/${TLE_FILE}" --max-sats "${MAX_SATS}")
  fi
  docker run --rm --name ntn-const-gen-m10 \
    -v "${PROJECT_ROOT}:/workspace" \
    "${CH_IMAGE}" \
    python3 /workspace/ran/constellation_gen.py "${gen_args[@]}"

  local actual_n actual_m ho_chain_idx ho_trig_tpl
  actual_n="$(python3 -c "import json; print(json.load(open('${TOPO_JSON}'))['num_sats'])")"
  actual_m="$(python3 -c "import json; print(json.load(open('${UES_JSON}'))['num_ues'])")"
  ho_chain_idx="$(python3 -c "import json; print(','.join(str(x) for x in json.load(open('${HO_PLAN_JSON}'))['ho_chain_indices']))")"
  ho_trig_tpl="$(python3 -c "import json; p=json.load(open('${HO_PLAN_JSON}')); print(p.get('per_ue_trigger_files') or p.get('trigger_files',''))")"

  docker run --rm --name ntn-ch-build-m10 \
    -v "${PROJECT_ROOT}:/workspace" \
    -v ntn-build:/workspace/build \
    "${CH_IMAGE}" \
    bash -euo pipefail -c "
      cmake -S /workspace/channel_engine_cpp -B /workspace/build/channel_engine_cpp_docker -G Ninja \
        -DCMAKE_BUILD_TYPE=Release -DENABLE_OPENCL=ON -DENABLE_NATIVE_ARCH=ON -DBUILD_TESTING=ON
      cmake --build /workspace/build/channel_engine_cpp_docker -j \$(nproc)
    "

  NUM_SATS="${actual_n}" NUM_UES="${actual_m}" TOPOLOGY_JSON="${TOPO_JSON}" ISL_DELAYS_JSON="${ISL_DELAYS_JSON}" \
    NS3_DURATION_S=320 START_SATS=1 \
    "${SCRIPT_DIR}/setup_docker_net.sh" up
  if [[ -f "${SUB_CSV}" ]]; then
    "${SCRIPT_DIR}/setup_docker_net.sh" provision-ues "${SUB_CSV}"
  fi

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
      --channel-profile '${cur_prof}' \
      --channel-seed '${CHANNEL_SEED}' \
      --los-mode '${LOS_MODE}' \
      --los-warmup-s '${LOS_WARMUP_S}' \
      --nlos-tdl '${NLOS_TDL}' \
      --isl-delays-out ${ISL_DELAYS_JSON} \
      --isl-state ${ISL_STATE} \
      --interval-ms 100 --duration-s 260 \
      --log-csv ${tel_raw_csv} --print-first \
      > ${tel_log} 2>&1
  "
  for i in $(seq 1 30); do
    if grep -q "\[INIT\]" "${tel_log}" 2>/dev/null; then break; fi
    sleep 0.2
  done

  local epoch_utc init_line init_delay_ms
  epoch_utc="$(date -u '+%Y-%m-%dT%H:%M:%S.000')"
  init_line="$(grep "\[INIT\]" "${tel_log}" | head -n 1)"
  init_delay_ms="$(python3 -c "import re; m=re.search(r'delay_us=([0-9.]+)', '${init_line}'); print(f'{float(m.group(1))/1000.0:.6f}')")"

  python3 - <<PY
import re
from pathlib import Path
for i in range(1, int("${actual_n}") + 1):
    txt = Path(f"${GEN_DIR}/gnb_sat{i}.yml").read_text(encoding="utf-8")
    txt = re.sub(r'epoch_timestamp:\s*"[^"]+"', 'epoch_timestamp: "${epoch_utc}"', txt)
    Path(f"${IPC_DIR}/gnb_m10_sat{i}_rt.yml").write_text(txt, encoding="utf-8")
PY

  docker exec -d ntn-channel bash -c "
    stdbuf -oL -eL ${CH_BIN} \
      --mode multi-leo --num-sats ${actual_n} --num-ues ${actual_m} --ipc-dir ${IPC_DIR} \
      --rf-sats '${ho_chain_idx}' \
      --backend ${BACKEND} --realtime-pace \
      --ho-gain-profile --ho-chain '${ho_chain_idx}' --ho-trigger-files '${ho_trig_tpl}' \
      --ho-ramp-s ${HO_RAMP_S} \
      --srate ${srate_hz} --bandwidth-mhz ${cur_bw} --delay-ms ${init_delay_ms} --max-delay-ms 12.0 --ta-margin-us ${TA_MARGIN_US} \
      --telemetry ipc://${IPC_DIR}/orbital_telemetry.ipc \
      --kernel /workspace/channel_engine_cpp/kernels/ntn_channel.cl \
      --snr-zenith-db ${SNR_ZENITH_DB} \
      --channel-profile '${cur_prof}' \
      --channel-seed '${CHANNEL_SEED}' \
      --los-mode '${LOS_MODE}' \
      --los-warmup-s '${LOS_WARMUP_S}' \
      --nlos-tdl '${NLOS_TDL}' \
      --stats-ms 500 > ${ch_log} 2>&1
  "
  sleep 1

  for i in $(seq 1 "${actual_n}"); do
    docker exec -d "ntn-sat${i}" bash -c \
      "stdbuf -oL -eL /workspace/build/ocudu/apps/gnb/gnb -c ${IPC_DIR}/gnb_m10_sat${i}_rt.yml > ${IPC_DIR}/gnb${i}_stdout.log 2>&1"
  done
  for retry in $(seq 1 45); do
    local ready=0
    for i in $(seq 1 "${actual_n}"); do
      if grep -qE "Waiting for (request|data)" "${IPC_DIR}/gnb_m10_sat${i}.log" 2>/dev/null; then
        ready=$((ready + 1))
      fi
    done
    if [[ "${ready}" -eq "${actual_n}" ]]; then break; fi
    if [[ "${retry}" -eq 45 ]]; then
      echo "ERRO: apenas ${ready}/${actual_n} gNBs M10 iniciaram." >&2
      return 1
    fi
    sleep 1
  done

  docker exec -d ntn-channel bash -c "
    python3 /workspace/ran/sib19_updater.py \
      --telemetry ipc://${IPC_DIR}/orbital_telemetry.ipc \
      --topology /workspace/configs/generated/topology.json \
      --only-visible --satellite-idx 0 --period-s 5.0 > ${sib_log} 2>&1
  "
  sleep 1

  local u_meta u_ip u_dl_ep u_ul_ep u_dop
  u_meta="$(python3 -c "import json; u=json.load(open('${UES_JSON}'))['ues'][0]; print(f\"{u['ip_hint']}|{u['zmq_ports']['dl_in']}|{u['zmq_ports']['ul_in']}\")")"
  IFS='|' read -r u_ip u_dl_ep u_ul_ep <<< "${u_meta}"
  u_dop="$(python3 -c "import re, pathlib; txt=pathlib.Path('${tel_log}').read_text(errors='ignore'); m=re.findall(r'doppler_dl=([+-]?[0-9.]+)Hz', txt); print(m[-1] if m else '0')")"

  docker rm -f ntn-oaiue-1 >/dev/null 2>&1 || true
  docker run -d --name ntn-oaiue-1 \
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
      -O /workspace/configs/generated/oaiue_ue1.conf \
      --band 256 -C 2185000000 --CO -190000000 -r ${n_rb} --numerology 0 --ssb ${oai_ssb} \
      --cont-fo-comp 3 --initial-fo ${u_dop} \
      --uecap_file /workspace/configs/oai/uecap_ports1.xml \
      --device.name oai_zmqdevif \
      --zmq.[0].tx_channels ${u_ul_ep} \
      --zmq.[0].rx_channels ${u_dl_ep} \
      --log_config.global_log_options level,nocolor,time \
      > ${IPC_DIR}/oaiue_ue1_stdout.log 2>&1" >/dev/null

  for i in $(seq 1 60); do
    if docker exec ntn-oaiue-1 ip -4 addr show dev oaitun_ue1 2>/dev/null | grep -q "${u_ip}"; then
      echo "UE1 conectado em ${i}s (${u_ip})!"
      break
    fi
    if [[ "${i}" -eq 60 ]]; then
      echo "ERRO: UE1 não conectou em 60s (${tag})." >&2
      tail -n 20 "${ch_log}" 2>/dev/null >&2 || true
      return 1
    fi
    sleep 1
  done
  docker exec ntn-oaiue-1 ip route replace 10.53.1.0/24 dev oaitun_ue1

  # Sonda TCP Python 3 (UL + DL, 2 x 4 s) em janela estável pós-attach ANTES dos handovers (com 1 retry)
  rm -f "${ul_json}" "${dl_json}" "${tcp_probe_log}"
  echo "=== [M10] Sonda TCP Python 3 estável pós-attach (UL ${TCP_PROBE_SECONDS}s + DL ${TCP_PROBE_SECONDS}s) ==="
  if ! run_tcp_probe ul 5203 "${ul_json}" "${tcp_probe_log}" "${TCP_PROBE_SECONDS}"; then
    echo "[TCP-PROBE] UL tentativa 1 falhou (0 bytes); executando retry..." >> "${tcp_probe_log}"
    run_tcp_probe ul 5205 "${ul_json}" "${tcp_probe_log}" "${TCP_PROBE_SECONDS}" || true
  fi
  if ! run_tcp_probe dl 5204 "${dl_json}" "${tcp_probe_log}" "${TCP_PROBE_SECONDS}"; then
    echo "[TCP-PROBE] DL tentativa 1 falhou (0 bytes); executando retry..." >> "${tcp_probe_log}"
    run_tcp_probe dl 5206 "${dl_json}" "${tcp_probe_log}" "${TCP_PROBE_SECONDS}" || true
  fi

  # Pings 10 Hz + 2 handovers (SAT1 -> SAT2 -> SAT3) usando controlador validado (t1, >=22 frames)
  local ho_rc=0
  docker exec ntn-channel bash -c "
    python3 -u /workspace/ran/ntn_ho_controller.py \
      --ho-mode t1 \
      --ho-plan /workspace/configs/generated/ho_plan.json \
      --topology /workspace/configs/generated/topology.json \
      --ues-json /workspace/configs/generated/ues.json \
      --ue-logs '1=${IPC_DIR}/oaiue_ue1_stdout.log' \
      --telemetry ipc://${IPC_DIR}/orbital_telemetry.ipc \
      --trigger-template '${ho_trig_tpl}' \
      --snr-zenith-db ${SNR_ZENITH_DB} \
      --epoch-lead-frames 22 --min-safe-sib19-frames 22 \
      --epoch-timeout-s ${ho_epoch_timeout_s} --confirm-timeout-s ${ho_confirm_timeout_s} --max-wait-s ${ho_max_wait_s} \
      --plmn 00101 --tac 7 \
      --events-json '${ho_events_json}' \
      > '${ho_log}' 2>&1
  " &
  local ho_pid=$!

  docker exec ntn-oaiue-1 env LC_ALL=C ping -D -I oaitun_ue1 -i 0.1 -c "${ping_count_cur}" 10.53.1.2 \
    > "${LOG_DIR}/m10_${tag}_ping.log" 2>&1 || true
  wait "${ho_pid}" || ho_rc=$?

  cp -f "${tel_raw_csv}" "${LOG_DIR}/m10_${tag}_telemetry.csv" 2>/dev/null || true
  cp -f "${ho_events_json}" "${LOG_DIR}/m10_${tag}_ho_events.json" 2>/dev/null || true
  cp -f "${ch_log}" "${LOG_DIR}/m10_${tag}_channel.log" 2>/dev/null || true
  cp -f "${tcp_probe_log}" "${LOG_DIR}/m10_${tag}_tcp_probe.log" 2>/dev/null || true

  python3 "${PROJECT_ROOT}/ran/m10_metrics.py" \
    --channel-profile "${cur_prof}" \
    --bandwidth-mhz "${cur_bw}" \
    --ipc-dir "${IPC_DIR}" \
    --log-dir "${LOG_DIR}" \
    --ping-count "${ping_count_cur}" \
    --gnb-prefix gnb_m10_sat
  return "${ho_rc}"
}

PROFILES=("${CHANNEL_PROFILE}")
if [[ "${CHANNEL_PROFILE}" == "all" ]]; then
  PROFILES=(rural suburban urban dense-urban)
fi
BWS=("${BW_MHZ}")
if [[ "${BW_MHZ}" == "all" ]]; then
  BWS=(5 10 20)
fi

OVERALL_RC=0
for p in "${PROFILES[@]}"; do
  for b in "${BWS[@]}"; do
    if ! run_combo "${p}" "${b}"; then
      OVERALL_RC=1
    fi
  done
done

echo ""
echo "=== Tabela Comparativa Consolidada (Marco 10) ==="
python3 "${PROJECT_ROOT}/ran/m10_metrics.py" --aggregate --log-dir "${LOG_DIR}"
exit "${OVERALL_RC}"
