#!/usr/bin/env bash
set -euo pipefail

# Experimento de caracterização de link-adaptation (CQI OAI UE + DL/UL MCS reais OCUDU MAC)
# em função do ângulo de elevação (10°–90°) para 1 único satélite LEO (banda n256, 5 MHz, 7.68 Msps).
# Executa exclusivamente com containers Docker prefixo `ntn-*` (sem sudo no galactus).
#
# Exemplos:
#   ./scripts/validate_elevation_cqi_mcs.sh --mode docker --channel-profile rural --los-only opencl
#   ./scripts/validate_elevation_cqi_mcs.sh --mode docker --channel-profile urban --elev-step 5 --dwell-s 8 opencl

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

RUNTIME_MODE="${NTN_MODE:-docker}"
CHANNEL_PROFILE="rural"
LOS_ONLY=0
LOS_MODE="auto"
LOS_WARMUP_S="12.0"
NLOS_TDL="${NLOS_TDL:-ntn-tdl-a}"
CHANNEL_SEED="${CHANNEL_SEED:-20903}"
ELEV_START="90"
ELEV_END="10"
ELEV_STEP="5"
DWELL_S="8"
WARMUP_ELEV="60"
ATTACH_TIMEOUT_S="60"
SNR_ZENITH_DB="${SNR_ZENITH_DB:-18.5}"
SETTLE_S="1.5"
TA_MARGIN_US="${TA_MARGIN_US:-1.5}"
STATIC_DELAY=0
BACKEND="opencl"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --mode) RUNTIME_MODE="${2:?Falta valor para --mode}"; shift 2 ;;
    --channel-profile) CHANNEL_PROFILE="${2:?Falta valor para --channel-profile}"; shift 2 ;;
    --los-only) LOS_ONLY=1; shift ;;
    --los-mode) LOS_MODE="${2:?Falta valor para --los-mode}"; shift 2 ;;
    --los-warmup-s) LOS_WARMUP_S="${2:?Falta valor para --los-warmup-s}"; shift 2 ;;
    --nlos-tdl) NLOS_TDL="${2:?Falta valor para --nlos-tdl}"; shift 2 ;;
    --channel-seed) CHANNEL_SEED="${2:?Falta valor para --channel-seed}"; shift 2 ;;
    --elev-start) ELEV_START="${2:?Falta valor para --elev-start}"; shift 2 ;;
    --elev-end) ELEV_END="${2:?Falta valor para --elev-end}"; shift 2 ;;
    --elev-step) ELEV_STEP="${2:?Falta valor para --elev-step}"; shift 2 ;;
    --dwell-s) DWELL_S="${2:?Falta valor para --dwell-s}"; shift 2 ;;
    --warmup-elev) WARMUP_ELEV="${2:?Falta valor para --warmup-elev}"; shift 2 ;;
    --snr-zenith-db) SNR_ZENITH_DB="${2:?Falta valor para --snr-zenith-db}"; shift 2 ;;
    --settle-s) SETTLE_S="${2:?Falta valor para --settle-s}"; shift 2 ;;
    --static-delay) STATIC_DELAY=1; shift ;;
    opencl|cpu) BACKEND="$1"; shift ;;
    -h|--help)
      echo "Uso: $0 --mode docker [--channel-profile rural|suburban|urban|dense-urban] [--los-only] [--elev-start 90] [--elev-end 10] [--elev-step 5] [--dwell-s 8] [--warmup-elev 60] [--snr-zenith-db 18.5] [--static-delay] [opencl|cpu]"
      exit 0
      ;;
    *) echo "ERRO: argumento desconhecido '$1'" >&2; exit 2 ;;
  esac
done

if [[ "${RUNTIME_MODE}" != "docker" ]]; then
  echo "ERRO: --mode inválido '${RUNTIME_MODE}' (use docker)." >&2
  exit 2
fi
case "${CHANNEL_PROFILE}" in
  rural|suburban|urban|dense-urban) ;;
  *) echo "ERRO: --channel-profile inválido '${CHANNEL_PROFILE}'" >&2; exit 2 ;;
esac

if [[ "${LOS_ONLY}" -eq 1 ]]; then
  LOS_MODE="los"
  LOS_WARMUP_S="0.0"
fi

IPC_DIR="/tmp/ntn5g"
LOG_DIR="${PROJECT_ROOT}/logs"
RAN_IMAGE="${NTN_RAN_IMAGE:-ntn-ran:latest}"
CH_IMAGE="${NTN_CHANNEL_IMAGE:-ntn-channel:latest}"
CH_BIN="/workspace/build/channel_engine_cpp_docker/channel_engine"

TEL_LOG="${IPC_DIR}/elev_publisher.log"
TEL_CSV="${IPC_DIR}/elev_telemetry.csv"
SCHED_JSON="${IPC_DIR}/elevation_schedule.json"
ATTACH_FLAG="${IPC_DIR}/ue_attached"
DONE_FLAG="${IPC_DIR}/elev_sweep_done"
CH_LOG="${IPC_DIR}/channel_engine_elev.log"
GNB_CFG="${IPC_DIR}/gnb_elev_sat1.yml"
GNB_LOG="${IPC_DIR}/gnb_elev_sat1.log"
GNB_STDOUT="${IPC_DIR}/gnb_elev_sat1_stdout.log"
SIB_LOG="${IPC_DIR}/sib19_updater_elev.log"
UE_LOG="${IPC_DIR}/oaiue_elev_stdout.log"

cleanup_docker() {
  echo "=== [Cleanup Docker Elev-Sweep] Encerrando exclusivamente containers e redes ntn-* ==="
  "${SCRIPT_DIR}/setup_docker_net.sh" down >/dev/null 2>&1 || true
}
trap cleanup_docker EXIT

mkdir -p "${LOG_DIR}" "${IPC_DIR}"
chmod 0777 "${LOG_DIR}" "${IPC_DIR}" 2>/dev/null || true

if ! docker info >/dev/null 2>&1; then
  echo "ERRO: daemon Docker inacessível." >&2
  exit 1
fi

echo "============================================================================"
echo "  ELEVATION SWEEP — PROFILE=${CHANNEL_PROFILE} (los_mode=${LOS_MODE}) | ${ELEV_START}->${ELEV_END}° step=${ELEV_STEP}° dwell=${DWELL_S}s | ${BACKEND}"
echo "============================================================================"

cleanup_docker
rm -f "${IPC_DIR}"/*.ipc "${IPC_DIR}"/*.log "${IPC_DIR}"/*.csv "${IPC_DIR}"/*.json \
  "${ATTACH_FLAG}" "${DONE_FLAG}" "${GNB_CFG}" 2>/dev/null || \
docker run --rm --name ntn-clean-elev -v "${IPC_DIR}:${IPC_DIR}" "${CH_IMAGE}" \
  rm -f "${IPC_DIR}"/*.ipc "${IPC_DIR}"/*.log "${IPC_DIR}"/*.csv "${IPC_DIR}"/*.json \
  "${ATTACH_FLAG}" "${DONE_FLAG}" "${GNB_CFG}"

# Garante binário channel_engine atualizado
docker run --rm --name ntn-ch-build-elev \
  -v "${PROJECT_ROOT}:/workspace" \
  -v ntn-build:/workspace/build \
  "${CH_IMAGE}" \
  bash -euo pipefail -c "
    cmake -S /workspace/channel_engine_cpp -B /workspace/build/channel_engine_cpp_docker -G Ninja \
      -DCMAKE_BUILD_TYPE=Release -DENABLE_OPENCL=ON -DENABLE_NATIVE_ARCH=ON -DBUILD_TESTING=OFF
    cmake --build /workspace/build/channel_engine_cpp_docker -j \$(nproc)
  "

# Sobe topologia enxuta de 1 satélite (ntn-open5gs + ntn-ns3 + ntn-sat1)
NUM_SATS=1 NUM_UES=1 NS3_DURATION_S=450 BASE_ISL_MS=5.0 AMP_ISL_MS=0.0 START_SATS=1 \
  "${SCRIPT_DIR}/setup_docker_net.sh" up

# Provisionamento idempotente do assinante 001010123456789 (10.45.1.2) em ntn-open5gs
if [[ -f "${PROJECT_ROOT}/configs/open5gs/subscriber_db.csv" ]]; then
  "${SCRIPT_DIR}/setup_docker_net.sh" provision-ues "${PROJECT_ROOT}/configs/open5gs/subscriber_db.csv"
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

extra_pub_args=()
if [[ "${STATIC_DELAY}" -eq 1 ]]; then
  extra_pub_args+=(--static-delay)
fi

docker exec -d ntn-channel bash -c "
  python3 -u /workspace/ran/elevation_sweep_publisher.py \
    --endpoint ipc://${IPC_DIR}/orbital_telemetry.ipc \
    --elev-start ${ELEV_START} --elev-end ${ELEV_END} --elev-step ${ELEV_STEP} \
    --dwell-s ${DWELL_S} --warmup-elev ${WARMUP_ELEV} \
    --attach-signal ${ATTACH_FLAG} --attach-timeout-s ${ATTACH_TIMEOUT_S} \
    --done-signal ${DONE_FLAG} \
    --gnb-ws ws://10.99.0.11:8001 \
    --schedule-out ${SCHED_JSON} \
    --log-csv ${TEL_CSV} \
    --interval-ms 100 --print-first ${extra_pub_args[*]:-} \
    > ${TEL_LOG} 2>&1
"

for i in $(seq 1 30); do
  if grep -q "\[INIT\]" "${TEL_LOG}" 2>/dev/null; then break; fi
  sleep 0.2
done

EPOCH_UTC="$(date -u '+%Y-%m-%dT%H:%M:%S.000')"
INIT_LINE="$(grep "\[INIT\]" "${TEL_LOG}" | head -n 1)"
INIT_DELAY_MS="$(python3 -c "import re; m=re.search(r'delay_us=([0-9.]+)', '${INIT_LINE}'); print(f'{float(m.group(1))/1000.0:.6f}')")"
INIT_POS_X="$(python3 -c "import re; m=re.search(r'pos=\(([^,]+),([^,]+),([^)]+)\)', '${INIT_LINE}'); print(round(float(m.group(1))))")"
INIT_POS_Y="$(python3 -c "import re; m=re.search(r'pos=\(([^,]+),([^,]+),([^)]+)\)', '${INIT_LINE}'); print(round(float(m.group(2))))")"
INIT_POS_Z="$(python3 -c "import re; m=re.search(r'pos=\(([^,]+),([^,]+),([^)]+)\)', '${INIT_LINE}'); print(round(float(m.group(3))))")"

# Gera config OCUDU 1-sat com métricas MAC/Scheduler periódicas (1000 ms) habilitadas
cat > "${GNB_CFG}" <<EOF
gnb_id: 411

cu_cp:
  amf:
    addrs: 10.53.1.2
    port: 38412
    bind_addrs: 10.53.10.1
    supported_tracking_areas:
      - tac: 7
        plmn_list:
          - plmn: "00101"
            tai_slice_support_list:
              - sst: 1
  inactivity_timer: 7200
  request_pdu_session_timeout: 15
  rrc:
    rrc_procedure_guard_time_ms: 12800

cu_up:
  ngu:
    socket:
      - bind_addr: 10.53.10.1

ru_sdr:
  device_driver: zmq
  device_args: tx_port=ipc://${IPC_DIR}/sat1_dl_in.ipc,rx_port=ipc://${IPC_DIR}/sat1_ul_out.ipc,base_srate=7.68e6
  clock: default
  sync: default
  srate: 7.68
  tx_gain: -12
  rx_gain: 0

ntn:
  satellites:
    - satellite_idx: 0
      epoch_timestamp: "${EPOCH_UTC}"
      propagator_type: rk4
      ephemeris_info_ecef:
        pos_x: ${INIT_POS_X}
        pos_y: ${INIT_POS_Y}
        pos_z: ${INIT_POS_Z}
        vel_x: 0
        vel_y: 0
        vel_z: 0
      ta_info:
        ta_common: 0
        ta_common_drift: 0
        ta_common_drift_variant: 0

cell_cfg:
  pci: 1
  dl_arfcn: 437000
  band: 256
  channel_bandwidth_MHz: 5
  common_scs: 15
  plmn: "00101"
  tac: 7
  nof_antennas_dl: 1
  nof_antennas_ul: 1
  ntn:
    satellite_idx: 0
    cell_specific_koffset: 30
    ntn_ul_sync_validity_dur: 5
    use_state_vector: true
  sib:
    si_window_length: 5
    si_sched_info:
      - si_period: 16
        sib_mapping: 2
      - si_period: 64
        sib_mapping: 19
        si_window_position: 2
    sib2:
  ssb:
    ssb_period: 10
  prach:
    prach_config_index: 27
    max_msg3_harq_retx: 0
    zero_correlation_zone: 0
  pdsch:
    mcs_table: qam256
    nof_harqs: 32
    max_nof_harq_retxs: 4
    harq_feedback_disabled: false
  pusch:
    mcs_table: qam256
    nof_harqs: 32
    max_nof_harq_retxs: 4
    harq_mode_b: false
  pucch:
    sr_period_ms: 80
    resource_set_size: 7
    nof_cell_res_set_configs: 1
    f1_nof_cyclic_shifts: 1
    f1_enable_occ: true
    nof_cell_sr_res: 7
    nof_cell_csi_res: 7
  csi:
    csi_rs_period: 80

log:
  filename: ${GNB_LOG}
  all_level: warning
  radio_level: info
  phy_level: info
  rrc_level: info
  ngap_level: info
  ntn_level: info

metrics:
  autostart_stdout_metrics: true
  enable_log: true
  enable_json: false
  layers:
    enable_sched: true
    enable_sched_ue: true
  periodicity:
    du_report_period: 1000

pcap:
  mac_enable: false
  ngap_enable: false

remote_control:
  enabled: true
  bind_addr: 10.99.0.11
  port: 8001
EOF

# Motor de canal RF (1 satélite, modo leo)
docker exec -d ntn-channel bash -c "
  stdbuf -oL -eL ${CH_BIN} \
    --mode leo --ipc-dir ${IPC_DIR} \
    --dl-in ipc://${IPC_DIR}/sat1_dl_in.ipc --dl-out ipc://${IPC_DIR}/ue1_dl_in.ipc \
    --ul-in ipc://${IPC_DIR}/ue1_ul_in.ipc --ul-out ipc://${IPC_DIR}/sat1_ul_out.ipc \
    --backend ${BACKEND} --realtime-pace \
    --srate 7.68e6 --bandwidth-mhz 5 \
    --delay-ms ${INIT_DELAY_MS} --max-delay-ms 12.0 --ta-margin-us ${TA_MARGIN_US} \
    --telemetry ipc://${IPC_DIR}/orbital_telemetry.ipc \
    --kernel /workspace/channel_engine_cpp/kernels/ntn_channel.cl \
    --snr-zenith-db ${SNR_ZENITH_DB} \
    --channel-profile '${CHANNEL_PROFILE}' \
    --channel-seed '${CHANNEL_SEED}' \
    --los-mode '${LOS_MODE}' \
    --los-warmup-s '${LOS_WARMUP_S}' \
    --nlos-tdl '${NLOS_TDL}' \
    --stats-ms 500 > ${CH_LOG} 2>&1
"
sleep 1

# Inicia OCUDU gNB em ntn-sat1
docker exec -d ntn-sat1 bash -c \
  "stdbuf -oL -eL /workspace/build/ocudu/apps/gnb/gnb -c ${GNB_CFG} > ${GNB_STDOUT} 2>&1"

for retry in $(seq 1 45); do
  if grep -qE "Waiting for (request|data)" "${GNB_LOG}" 2>/dev/null; then
    echo "  [OK] OCUDU gNB pronto (${retry}s)."
    break
  fi
  if [[ "${retry}" -eq 45 ]]; then
    echo "ERRO: OCUDU gNB não iniciou em 45s." >&2
    tail -n 30 "${GNB_LOG}" 2>/dev/null >&2 || true
    exit 1
  fi
  sleep 1
done

# Atualizador SIB19 (1.0 s para acompanhar cada patamar de elevação)
docker exec -d ntn-channel bash -c "
  python3 -u /workspace/ran/sib19_updater.py \
    --telemetry ipc://${IPC_DIR}/orbital_telemetry.ipc \
    --ws-url ws://10.99.0.11:8001 \
    --satellite-idx 0 --period-s 1.0 > ${SIB_LOG} 2>&1
"
sleep 1

# Inicia OAI UE (5 MHz, --ssb 60, doppler=0)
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
    -O /workspace/configs/oai/oaiue_ntn_leo_n256.conf \
    --band 256 -C 2185000000 --CO -190000000 -r 25 --numerology 0 --ssb 60 \
    --cont-fo-comp 3 --initial-fo 0 \
    --uecap_file /workspace/configs/oai/uecap_ports1.xml \
    --device.name oai_zmqdevif \
    --zmq.[0].tx_channels ipc://${IPC_DIR}/ue1_ul_in.ipc \
    --zmq.[0].rx_channels ipc://${IPC_DIR}/ue1_dl_in.ipc \
    --log_config.global_log_options level,nocolor,time \
    > ${UE_LOG} 2>&1" >/dev/null

for i in $(seq 1 60); do
  if docker exec ntn-oaiue-1 ip -4 addr show dev oaitun_ue1 2>/dev/null | grep -q "10.45.1.2"; then
    echo "  [OK] UE1 conectado em ${i}s (10.45.1.2)!"
    break
  fi
  if [[ "${i}" -eq 60 ]]; then
    echo "ERRO: UE1 não conectou em 60s." >&2
    tail -n 25 "${CH_LOG}" 2>/dev/null >&2 || true
    tail -n 25 "${UE_LOG}" 2>/dev/null >&2 || true
    exit 1
  fi
  sleep 1
done
docker exec ntn-oaiue-1 ip route replace 10.53.1.0/24 dev oaitun_ue1

# Gerador leve de tráfego UDP contínuo DL+UL (mantém AMC/MCS ativo durante todo o sweep)
echo "=== [Elev-Sweep] Iniciando tráfego UDP contínuo DL (~1.5 Mbps) + UL (~0.8 Mbps) ==="
docker exec -d ntn-open5gs python3 -c "
import socket, time
tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
rx.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
rx.bind(('0.0.0.0', 5302)); rx.setblocking(False)
payload = b'D' * 1200
interval = (1200 * 8.0) / 1.5e6
while True:
    t0 = time.monotonic()
    try: tx.sendto(payload, ('10.45.1.2', 5301))
    except OSError: pass
    try:
        while True: rx.recvfrom(2048)
    except (BlockingIOError, OSError): pass
    dt = interval - (time.monotonic() - t0)
    if dt > 0: time.sleep(dt)
" >/dev/null 2>&1 || true

docker exec -d ntn-oaiue-1 python3 -c "
import socket, time
tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
rx.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
rx.bind(('0.0.0.0', 5301)); rx.setblocking(False)
payload = b'U' * 1000
interval = (1000 * 8.0) / 0.8e6
while True:
    t0 = time.monotonic()
    try: tx.sendto(payload, ('10.53.1.2', 5302))
    except OSError: pass
    try:
        while True: rx.recvfrom(2048)
    except (BlockingIOError, OSError): pass
    dt = interval - (time.monotonic() - t0)
    if dt > 0: time.sleep(dt)
" >/dev/null 2>&1 || true

# Libera início da varredura de elevação
touch "${ATTACH_FLAG}"

# Aguarda fim do sweep
MAX_WAIT_S="$(python3 -c "import math; n=int(math.floor(abs(${ELEV_START}-${ELEV_END})/${ELEV_STEP}))+1; print(int(n*${DWELL_S}+45))")"
echo "=== [Elev-Sweep] Aguardando conclusão da varredura (timeout ${MAX_WAIT_S}s)... ==="
for t in $(seq 1 "${MAX_WAIT_S}"); do
  if [[ -f "${DONE_FLAG}" ]]; then
    echo "  [OK] Varredura concluída em ${t}s!"
    break
  fi
  sleep 1
done

# Copia artefatos brutos e extrai métricas + figura IEEE
cp -f "${SCHED_JSON}" "${LOG_DIR}/elev_schedule_${CHANNEL_PROFILE}_5mhz.json" 2>/dev/null || true
cp -f "${TEL_CSV}" "${LOG_DIR}/elev_telemetry_${CHANNEL_PROFILE}_5mhz.csv" 2>/dev/null || true
cp -f "${GNB_LOG}" "${LOG_DIR}/elev_gnb_${CHANNEL_PROFILE}_5mhz.log" 2>/dev/null || true
cp -f "${UE_LOG}" "${LOG_DIR}/elev_ue_${CHANNEL_PROFILE}_5mhz.log" 2>/dev/null || true
cp -f "${CH_LOG}" "${LOG_DIR}/elev_channel_${CHANNEL_PROFILE}_5mhz.log" 2>/dev/null || true

python3 "${PROJECT_ROOT}/ran/elevation_metrics.py" \
  --schedule "${SCHED_JSON}" \
  --gnb-log "${GNB_LOG}" \
  --ue-log "${UE_LOG}" \
  --ch-log "${CH_LOG}" \
  --channel-profile "${CHANNEL_PROFILE}" \
  --settle-s "${SETTLE_S}" \
  --out-dir "${LOG_DIR}"

python3 "${PROJECT_ROOT}/scripts/plot_elevation_cqi_mcs.py" \
  --channel-profile "${CHANNEL_PROFILE}" \
  --input "${LOG_DIR}/elev_sweep_${CHANNEL_PROFILE}_5mhz.csv" \
  --out-dir "${PROJECT_ROOT}/docs/figures"
