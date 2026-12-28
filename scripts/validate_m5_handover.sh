#!/usr/bin/env bash
set -euo pipefail

# Validação do Marco 5 — Handover XnAP Real (PCI=1 -> PCI=2) sobre ISL ns-3.43
# Estratégia validada no código-fonte de OCUDU 26.12.0 + OAI UE 2026.w51:
#   - Gatilho guiado por efemérides via WebSocket nativo `trigger_handover` (ws://10.99.0.11:8001)
#     disparado por ran/ho_trigger.py ainda com w=(0.85, 0.15) (+15.1 dB em PCI=1).
#   - 180 ms depois, channel_engine_cpp recebe --ho-trigger-file e faz rampa curta (0.8 s)
#     para w=(0.15, 0.85) (+15.1 dB em PCI=2), garantindo sync/MIB/RACH antes de expirar T304.
#   - --sat-sep-s 6 mantém |Δf| ≈ 2.6–3.5 kHz (< 7.5 kHz) nesta 1ª validação do ciclo completo:
#     HandoverRequest -> HandoverRequestAcknowledge -> RRCReconfiguration -> RACH PCI=2 ->
#     PathSwitchRequest/Ack (Open5GS) -> UEContextRelease.
#   - ping -i 0.1 (10 Hz) para medir Handover Interruption Time (HIT) com resolução de 100 ms.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BACKEND="${1:-opencl}"
PING_COUNT="${PING_COUNT:-500}"       # 500 x 0.1 s = ~50 s (8 s pré-HO + <1 s HO + ~41 s pós-HO)
HO_DELAY_S="${HO_DELAY_S:-8.0}"
HO_RAMP_LEAD_MS="${HO_RAMP_LEAD_MS:-60}"
HO_RAMP_S="${HO_RAMP_S:-0.25}"
SAT_SEP_S="${SAT_SEP_S:-14}"
T_START_S="${T_START_S:-35}"
SNR_ZENITH_DB="${SNR_ZENITH_DB:-14.5}"
NTN_PROFILE="${NTN_PROFILE:-rural}"
TDL_PROFILE="${TDL_PROFILE:-ntn-tdl-d}"
TA_MARGIN_US="${TA_MARGIN_US:-3.0}"
BASE_ISL_MS="${BASE_ISL_MS:-10.0}"
AMP_ISL_MS="${AMP_ISL_MS:-4.0}"

RAN_IMAGE="localhost/ntn5g-ran-ubuntu24:latest"
NS3_IMAGE="localhost/ntn5g-ns3-ubuntu24:latest"
NS3_TAR="${PROJECT_ROOT}/build/ntn5g-ns3-ubuntu24.tar"
NS3_CTR="ntn5g-ns3-m5"
GNB1_CTR="ntn5g-gnb-m5-sat1"
GNB2_CTR="ntn5g-gnb-m5-sat2"
UE_CTR="ntn5g-ue-m5"
IPC_DIR="/tmp/ntn5g"
LOG_DIR="${PROJECT_ROOT}/logs"
mkdir -p "${LOG_DIR}" "${IPC_DIR}" && chmod 0777 "${IPC_DIR}"

CH_BIN="${PROJECT_ROOT}/build/channel_engine_cpp/channel_engine"
CH_LOG="${IPC_DIR}/channel_engine_m5.log"
TEL_LOG="${IPC_DIR}/telemetry_m5.log"
SIB_LOG="${IPC_DIR}/sib19_updater_m5.log"
HO_LOG="${IPC_DIR}/ho_trigger_m5.log"
HO_TRIG_FILE="${IPC_DIR}/ho_ramp_start"
HO_EVENTS_JSON="${IPC_DIR}/ho_events.json"
TEL_RAW_CSV="${IPC_DIR}/m5_raw_tel.csv"
PING_LOG="${LOG_DIR}/m5_ping.log"
OUT_CSV="${LOG_DIR}/m5_handover_telemetry.csv"
ISL_STATE="${IPC_DIR}/isl_state.json"

TEL_PID=""
CH_PID=""
SIB_PID=""
HO_PID=""

if [[ "$(id -u)" -ne 0 ]]; then
  echo "ERRO: Execute em modo rootful: sudo $0 [opencl|cpu]"
  exit 1
fi

cleanup() {
  echo "=== [Cleanup] Encerrando processos do Marco 5 ==="
  for pid in "${HO_PID}" "${SIB_PID}" "${CH_PID}" "${TEL_PID}"; do
    if [[ -n "${pid}" ]] && kill -0 "${pid}" 2>/dev/null; then
      kill "${pid}" 2>/dev/null || true
      wait "${pid}" 2>/dev/null || true
    fi
  done
  podman rm -f "${UE_CTR}" "${GNB1_CTR}" "${GNB2_CTR}" "${NS3_CTR}" >/dev/null 2>&1 || true
  ip rule del from 10.45.1.2 lookup 100 >/dev/null 2>&1 || true
  ip route flush table 100 >/dev/null 2>&1 || true
  "${SCRIPT_DIR}/setup_netns.sh" down >/dev/null 2>&1 || true
}
trap cleanup EXIT

rm -f "${IPC_DIR}"/*.ipc "${IPC_DIR}/gnb1_stdout.log" "${IPC_DIR}/gnb2_stdout.log" \
  "${IPC_DIR}/gnb_m5_sat1.log" "${IPC_DIR}/gnb_m5_sat2.log" "${IPC_DIR}/oaiue_stdout.log" \
  "${CH_LOG}" "${TEL_LOG}" "${SIB_LOG}" "${HO_LOG}" "${HO_TRIG_FILE}" "${HO_TRIG_FILE}.tmp" \
  "${HO_EVENTS_JSON}" "${TEL_RAW_CSV}" "${PING_LOG}" "${ISL_STATE}"

if [[ -f "${NS3_TAR}" ]]; then
  podman load -i "${NS3_TAR}" >/dev/null
fi

echo "=== [1/7] Garantindo Open5GS 5GC (10.53.1.2) ==="
PODMAN_COMPOSE_PROVIDER=podman-compose podman compose \
  -f "${PROJECT_ROOT}/configs/open5gs/compose.yml" up -d --no-build 5gc
for i in $(seq 1 60); do
  if podman exec open5gs_5gc nc -z 127.0.0.20 7777 >/dev/null 2>&1; then break; fi
  sleep 1
done

echo "=== [2/7] Configurando ns-sat-1 (10.53.10.1) + ns-sat-2 (10.53.20.1) ==="
"${SCRIPT_DIR}/setup_netns.sh" up-multi

echo "=== [3/7] Iniciando ns-3.43 TapBridge dual-sat (tap-sat-1 + tap-sat-2 + tap-gw-1) ==="
podman rm -f "${NS3_CTR}" >/dev/null 2>&1 || true
podman run -d --name "${NS3_CTR}" \
  --network host \
  --privileged \
  --device /dev/net/tun:/dev/net/tun \
  -v "${IPC_DIR}:${IPC_DIR}" \
  "${NS3_IMAGE}" \
  --tap-sat=tap-sat-1 --tap-sat2=tap-sat-2 --tap-gw=tap-gw-1 \
  --base-isl-ms="${BASE_ISL_MS}" --amp-isl-ms="${AMP_ISL_MS}" --period-s=60 \
  --duration-s=220 --state-file="${ISL_STATE}"
sleep 2

echo "=== [4/7] Validando conectividade ISL entre ns-sat-1, ns-sat-2 e Open5GS ==="
ip netns exec ns-sat-1 ping -c 2 -W 2 10.53.20.1
ip netns exec ns-sat-1 ping -c 2 -W 2 10.53.1.2
ip netns exec ns-sat-2 ping -c 2 -W 2 10.53.1.2

echo "=== [5/7] Iniciando telemetria dual-sat (sep=${SAT_SEP_S}s) + channel_engine_cpp (--ho-trigger-file) ==="
python3 "${PROJECT_ROOT}/orbital_hypatia_ns3/leo_telemetry_publisher.py" \
  --endpoint "ipc://${IPC_DIR}/orbital_telemetry.ipc" \
  --source analytic --multi-sat --sat-sep-s "${SAT_SEP_S}" \
  --interval-ms 100 --t-start-s "${T_START_S}" --duration-s 160 \
  --gnb-ws "ws://10.99.0.11:8001" --gnb2-ws "ws://10.99.0.12:8001" \
  --isl-state "${ISL_STATE}" --log-csv "${TEL_RAW_CSV}" --print-first \
  > "${TEL_LOG}" 2>&1 &
TEL_PID=$!
for i in $(seq 1 20); do
  if grep -q "\[INIT-SAT2\]" "${TEL_LOG}" 2>/dev/null; then break; fi
  sleep 0.2
done

EPOCH_UTC="$(date -u '+%Y-%m-%dT%H:%M:%S.000')"
RUN_START_ISO="$(date -u '+%Y-%m-%dT%H:%M:%SZ')"
INIT_LINE="$(grep "\[INIT\]" "${TEL_LOG}" | head -n 1)"
INIT2_LINE="$(grep "\[INIT-SAT2\]" "${TEL_LOG}" | head -n 1)"
echo "  ${INIT_LINE}"
echo "  ${INIT2_LINE}"
INIT_DELAY_MS="$(python3 -c "import re; m=re.search(r'delay_us=([0-9.]+)', '${INIT_LINE}'); print(f'{float(m.group(1))/1000.0:.6f}')")"
INIT_POS="$(python3 -c "import re; m=re.search(r'pos=\(([^)]+)\)', '${INIT_LINE}'); print(m.group(1))")"
INIT_VEL="$(python3 -c "import re; m=re.search(r'vel=\(([^)]+)\)', '${INIT_LINE}'); print(m.group(1))")"
INIT2_POS="$(python3 -c "import re; m=re.search(r'pos=\(([^)]+)\)', '${INIT2_LINE}'); print(m.group(1))")"
INIT2_VEL="$(python3 -c "import re; m=re.search(r'vel=\(([^)]+)\)', '${INIT2_LINE}'); print(m.group(1))")"
IFS=',' read -r PX1 PY1 PZ1 <<< "${INIT_POS}"
IFS=',' read -r VX1 VY1 VZ1 <<< "${INIT_VEL}"
IFS=',' read -r PX2 PY2 PZ2 <<< "${INIT2_POS}"
IFS=',' read -r VX2 VY2 VZ2 <<< "${INIT2_VEL}"

python3 - <<PY
from pathlib import Path
for sat, px, py, pz, vx, vy, vz in [
    ("sat1", "${PX1}", "${PY1}", "${PZ1}", "${VX1}", "${VY1}", "${VZ1}"),
    ("sat2", "${PX2}", "${PY2}", "${PZ2}", "${VX2}", "${VY2}", "${VZ2}"),
]:
    txt = Path(f"${PROJECT_ROOT}/configs/ocudu/gnb_ntn_leo_m5_{sat}.yml").read_text()
    txt = txt.replace('epoch_timestamp: "2026-12-24T07:00:00.000"', 'epoch_timestamp: "${EPOCH_UTC}"')
    txt = txt.replace('pos_x: 4402751', f'pos_x: {px}')
    txt = txt.replace('pos_y: -4559182', f'pos_y: {py}')
    txt = txt.replace('pos_z: -2910651', f'pos_z: {pz}')
    txt = txt.replace('vel_x: 0', f'vel_x: {vx}')
    txt = txt.replace('vel_y: 0', f'vel_y: {vy}')
    txt = txt.replace('vel_z: 0', f'vel_z: {vz}')
    Path(f"${IPC_DIR}/gnb_m5_{sat}_rt.yml").write_text(txt)
PY

LINK_BUDGET_ARGS=()
if [[ -n "${SNR_ZENITH_DB}" ]]; then
  LINK_BUDGET_ARGS+=(--snr-zenith-db "${SNR_ZENITH_DB}" --ntn-profile "${NTN_PROFILE}")
fi
if [[ "${TDL_PROFILE}" != "none" ]]; then
  LINK_BUDGET_ARGS+=(--tdl-profile "${TDL_PROFILE}")
fi

stdbuf -oL -eL "${CH_BIN}" \
  --mode multi-leo --backend "${BACKEND}" --realtime-pace \
  --ho-gain-profile --ho-trigger-file "${HO_TRIG_FILE}" --ho-ramp-s "${HO_RAMP_S}" \
  --srate 7.68e6 --delay-ms "${INIT_DELAY_MS}" --max-delay-ms 12.0 --ta-margin-us "${TA_MARGIN_US}" \
  --telemetry "ipc://${IPC_DIR}/orbital_telemetry.ipc" \
  --kernel "${PROJECT_ROOT}/channel_engine_cpp/kernels/ntn_channel.cl" \
  "${LINK_BUDGET_ARGS[@]}" \
  --stats-ms 500 > "${CH_LOG}" 2>&1 &
CH_PID=$!
sleep 1

echo "=== [6/7] Subindo gNB1 (PCI=1) + gNB2 (PCI=2) + sib19_updater multi-sat ==="
podman run -d --name "${GNB1_CTR}" \
  --network="ns:/run/netns/ns-sat-1" \
  --cap-add=NET_ADMIN --cap-add=SYS_ADMIN --cap-add=SYS_NICE --cap-add=NET_RAW \
  -v "${PROJECT_ROOT}:/workspace" -v "${IPC_DIR}:${IPC_DIR}" "${RAN_IMAGE}" \
  bash -c "stdbuf -oL -eL /workspace/build/ocudu/apps/gnb/gnb -c ${IPC_DIR}/gnb_m5_sat1_rt.yml > ${IPC_DIR}/gnb1_stdout.log 2>&1"

podman run -d --name "${GNB2_CTR}" \
  --network="ns:/run/netns/ns-sat-2" \
  --cap-add=NET_ADMIN --cap-add=SYS_ADMIN --cap-add=SYS_NICE --cap-add=NET_RAW \
  -v "${PROJECT_ROOT}:/workspace" -v "${IPC_DIR}:${IPC_DIR}" "${RAN_IMAGE}" \
  bash -c "stdbuf -oL -eL /workspace/build/ocudu/apps/gnb/gnb -c ${IPC_DIR}/gnb_m5_sat2_rt.yml > ${IPC_DIR}/gnb2_stdout.log 2>&1"

for i in $(seq 1 30); do
  if grep -q "Waiting for request" "${IPC_DIR}/gnb_m5_sat1.log" 2>/dev/null && \
     grep -q "Waiting for request" "${IPC_DIR}/gnb_m5_sat2.log" 2>/dev/null; then
    echo "Ambos os gNBs M5 (PCI=1 <-> PCI=2) prontos (${i}s)!"
    break
  fi
  if [[ "${i}" -eq 30 ]]; then
    echo "ERRO: gNB1/gNB2 M5 não iniciaram em 30s."
    tail -n 25 "${IPC_DIR}/gnb1_stdout.log" || true
    tail -n 25 "${IPC_DIR}/gnb2_stdout.log" || true
    exit 1
  fi
  sleep 1
done

echo "--- Open5GS AMF (Number of gNBs) ---"
podman logs --since "${RUN_START_ISO}" open5gs_5gc 2>&1 | grep -E "gNB|Number of gNB|10\.53\.(10|20)" || true

python3 "${PROJECT_ROOT}/ran/sib19_updater.py" \
  --telemetry "ipc://${IPC_DIR}/orbital_telemetry.ipc" \
  --ws-url "ws://10.99.0.11:8001" --ws2-url "ws://10.99.0.12:8001" \
  --satellite-idx 0 --period-s 5.0 > "${SIB_LOG}" 2>&1 &
SIB_PID=$!

LIVE_DOPPLER_DL="$(python3 -c "
import re, pathlib
m = re.findall(r'doppler_dl=([+-]?[0-9.]+)Hz', pathlib.Path('${TEL_LOG}').read_text())
print(m[-1] if m else '0')
")"

podman run -d --name "${UE_CTR}" \
  --network host \
  --cap-add=NET_ADMIN --cap-add=SYS_ADMIN --cap-add=SYS_NICE --cap-add=NET_RAW \
  --device /dev/net/tun:/dev/net/tun --device /dev/dri:/dev/dri \
  -v "${PROJECT_ROOT}:/workspace" -v "${IPC_DIR}:${IPC_DIR}" "${RAN_IMAGE}" \
  bash -c "cd /workspace/openairinterface5g/cmake_targets/ran_build/build && ./nr-uesoftmodem \
    -O /workspace/configs/oai/oaiue_ntn_leo_n256.conf \
    --band 256 -C 2185000000 --CO -190000000 -r 25 --numerology 0 --ssb 60 \
    --cont-fo-comp 3 --initial-fo ${LIVE_DOPPLER_DL} \
    --uecap_file /workspace/configs/oai/uecap_ports1.xml \
    --device.name oai_zmqdevif \
    --zmq.[0].tx_channels ipc://${IPC_DIR}/ue1_ul_in.ipc \
    --zmq.[0].rx_channels ipc://${IPC_DIR}/ue1_dl_in.ipc \
    --log_config.global_log_options level,nocolor,time \
    > ${IPC_DIR}/oaiue_stdout.log 2>&1"

for i in $(seq 1 60); do
  if ip -4 addr show dev oaitun_ue1 2>/dev/null | grep -q "10.45.1.2"; then
    echo "Attach M5 concluído em ${i}s! oaitun_ue1 = 10.45.1.2"
    break
  fi
  sleep 1
done

if ! ip -4 addr show dev oaitun_ue1 2>/dev/null | grep -q "10.45.1.2"; then
  echo "ERRO: oaitun_ue1 não obteve 10.45.1.2 em 60s."
  tail -n 25 "${IPC_DIR}/oaiue_stdout.log" || true
  tail -n 15 "${CH_LOG}" || true
  exit 1
fi

sysctl -w net.ipv4.conf.all.rp_filter=0 >/dev/null
sysctl -w net.ipv4.conf.oaitun_ue1.rp_filter=0 >/dev/null
ip route replace default dev oaitun_ue1 table 100
ip rule del from 10.45.1.2 lookup 100 >/dev/null 2>&1 || true
ip rule add from 10.45.1.2 lookup 100 priority 100

echo "=== [7/7] Executando ping 10 Hz (${PING_COUNT} x 0.1 s) + trigger_handover (delay=${HO_DELAY_S}s, lead=${HO_RAMP_LEAD_MS}ms, ramp=${HO_RAMP_S}s) ==="
python3 "${PROJECT_ROOT}/ran/ho_trigger.py" \
  --ws-url "ws://10.99.0.11:8001" \
  --gnb-log "${IPC_DIR}/gnb_m5_sat1.log" \
  --gnb2-log "${IPC_DIR}/gnb_m5_sat2.log" \
  --ue-log "${IPC_DIR}/oaiue_stdout.log" \
  --serving-pci 1 --target-pci 2 --plmn 00101 --tac 7 \
  --delay-s "${HO_DELAY_S}" --ramp-lead-ms "${HO_RAMP_LEAD_MS}" \
  --trigger-file "${HO_TRIG_FILE}" --events-json "${HO_EVENTS_JSON}" \
  > "${HO_LOG}" 2>&1 &
HO_PID=$!

LC_ALL=C ping -D -I oaitun_ue1 -i 0.1 -c "${PING_COUNT}" 10.53.1.2 > "${PING_LOG}" 2>&1 || true
wait "${HO_PID}" 2>/dev/null || true

echo "--- Resultado do HO Trigger (WebSocket) ---"
cat "${HO_LOG}" || true
echo "--- Resumo ping 10 Hz ---"
tail -n 5 "${PING_LOG}" || true
echo "--- Eventos XnAP / Handover (gNB1 source PCI=1) ---"
grep -E "Handover|handover|SNStatusTransfer|UEContextRelease|RRCReconfiguration|reconfigurationWithSync|Trigger" "${IPC_DIR}/gnb_m5_sat1.log" 2>/dev/null | head -n 45 || true
echo "--- Eventos XnAP / Handover (gNB2 target PCI=2) ---"
grep -E "Handover|handover|SNStatusTransfer|UEContextRelease|RRCReconfiguration|reconfigurationWithSync|PRACH|RACH|PathSwitch|UE created" "${IPC_DIR}/gnb_m5_sat2.log" 2>/dev/null | head -n 45 || true
echo "--- Eventos PathSwitch no Open5GS AMF ---"
podman logs --since "${RUN_START_ISO}" open5gs_5gc 2>&1 | grep -iE "path.?switch|handover|gNB-UE|10\.53\.(10|20)" | tail -n 30 || true
echo "--- Eventos HO / PCI / T304 (OAI UE) ---"
grep -E "Initial sync successful|phyCellID|reconfigurationWithSync|RRCReconfigurationComplete|T304|handoverFailure|RA succeeded|Contention|re-establishment" "${IPC_DIR}/oaiue_stdout.log" 2>/dev/null | head -n 45 || true

# Consolida logs/m5_handover_telemetry.csv e calcula HIT (Handover Interruption Time)
python3 - <<PY
import csv, datetime as dt, json, math, re
from pathlib import Path

tel_rows = []
with open("${TEL_RAW_CSV}", encoding="utf-8") as f:
    for r in csv.DictReader(f):
        tel_rows.append(r)

ch_txt = Path("${CH_LOG}").read_text(errors="ignore") if Path("${CH_LOG}").exists() else ""
dl_loops = re.findall(r"dl_loop_us\(avg/max\)=([0-9]+)/", ch_txt)
dl_loop_avg = dl_loops[-1] if dl_loops else "0"

ue_txt = Path("${IPC_DIR}/oaiue_stdout.log").read_text(errors="ignore") if Path("${IPC_DIR}/oaiue_stdout.log").exists() else ""
pcis = re.findall(r"(?:Initial sync successful, PCI:|phyCellID\s+[0-9]+->)\s*([0-9]+)", ue_txt)
ho_to_pci2 = "2" in pcis
print(f"PCIs detectados no OAI UE: {pcis} | trocou para PCI=2: {ho_to_pci2}")

events = {}
if Path("${HO_EVENTS_JSON}").exists():
    events = json.loads(Path("${HO_EVENTS_JSON}").read_text())
t_trigger = float(events.get("t_trigger", 0.0))
t_ramp = float(events.get("t_ramp_start", 0.0))
ramp_s = float("${HO_RAMP_S}")

snr_zenith_str = "${SNR_ZENITH_DB}".strip()
ntn_profile = "${NTN_PROFILE}".strip()
alt_m = 600000.0

def eval_snr_db(elev_deg: float, range_m: float) -> float | None:
    if not snr_zenith_str:
        return None
    snr0 = float(snr_zenith_str)
    elev = max(5.0, min(90.0, elev_deg))
    s = math.sin(math.radians(elev))
    u = (1.0 / s) - 1.0
    rng = max(range_m, alt_m)
    delta_fspl = 20.0 * math.log10(rng / alt_m)
    if ntn_profile == "rural":
        loss = 0.10 + 2.30 * u
    elif ntn_profile == "suburban":
        loss = 0.20 + 3.80 * u
    else:
        loss = 0.04 / s
    return max(-2.0, snr0 - (delta_fspl + loss))

def first_log_ts(log_path: str, pattern: str) -> float | None:
    p = Path(log_path)
    if not p.exists():
        return None
    for line in p.read_text(errors="ignore").splitlines():
        if re.search(pattern, line):
            m = re.match(r"^([0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]+)", line)
            if m:
                ts_iso = m.group(1)[:26]
                return dt.datetime.fromisoformat(ts_iso).replace(tzinfo=dt.timezone.utc).timestamp()
    return None

row_re = re.compile(
    r"^\s*([12])\s+[0-9a-fA-F]+\s*\|\s*([0-9]+|n/a)\s+\S+\s+([0-9]+|n/a)\s+\S+\s+\d+\s+\d+\s+\S+\s+\d+\s*\|\s*([-\d.]+|n/a)\s+\S+\s+\S+\s+([0-9]+|n/a)"
)

def parse_gnb_metrics(stdout_path: str, anchor_ts: float | None, pci_filter: int):
    p = Path(stdout_path)
    if not p.exists() or anchor_ts is None:
        return []
    out = []
    idx = 0
    for line in p.read_text(errors="ignore").splitlines():
        m = row_re.match(line)
        if m and int(m.group(1)) == pci_filter:
            out.append({
                "ts": anchor_ts + idx * 1.0,
                "cqi": "" if m.group(2) == "n/a" else m.group(2),
                "dl_mcs": "" if m.group(3) == "n/a" else m.group(3),
                "pusch_sinr": "" if m.group(4) == "n/a" else m.group(4),
                "ul_mcs": "" if m.group(5) == "n/a" else m.group(5),
            })
            idx += 1
    return out

m1 = parse_gnb_metrics("${IPC_DIR}/gnb1_stdout.log", first_log_ts("${IPC_DIR}/gnb_m5_sat1.log", r"c-rnti=0x"), 1)
m2 = parse_gnb_metrics("${IPC_DIR}/gnb2_stdout.log", first_log_ts("${IPC_DIR}/gnb_m5_sat2.log", r"PRACH:"), 2)

def nearest_metric(rows, ts_s: float):
    if not rows:
        return {"cqi": "", "dl_mcs": "", "pusch_sinr": "", "ul_mcs": ""}
    best = min(rows, key=lambda r: abs(r["ts"] - ts_s))
    return best if abs(best["ts"] - ts_s) <= 2.0 else {"cqi": "", "dl_mcs": "", "pusch_sinr": "", "ul_mcs": ""}

def ho_weights_at(ts_s: float):
    if t_ramp <= 0.0 or ts_s <= t_ramp:
        return 0.85, 0.15
    if ts_s >= t_ramp + ramp_s:
        return 0.15, 0.85
    alpha = 0.5 * (1.0 - math.cos(math.pi * (ts_s - t_ramp) / ramp_s))
    return (1.0 - alpha) * 0.85 + alpha * 0.15, (1.0 - alpha) * 0.15 + alpha * 0.85

pings = []
for line in Path("${PING_LOG}").read_text(errors="ignore").splitlines():
    m = re.search(r"\[([0-9.]+)\].*icmp_seq=([0-9]+).*(?:time|tempo)=([0-9.]+)\s*ms", line)
    if m:
        pings.append((float(m.group(1)), int(m.group(2)), float(m.group(3))))

if len(pings) >= 2:
    gaps_ms = [(pings[i][0] - pings[i - 1][0]) * 1000.0 for i in range(1, len(pings))]
    max_gap_ms = max(gaps_ms)
    seqs = [p[1] for p in pings]
    missing = (max(seqs) - min(seqs) + 1) - len(seqs)
    ho_gap_ms = 0.0
    if t_trigger > 0.0:
        for i in range(1, len(pings)):
            if pings[i][0] >= t_trigger - 0.5 and pings[i - 1][0] <= t_ramp + ramp_s + 5.0:
                ho_gap_ms = max(ho_gap_ms, (pings[i][0] - pings[i - 1][0]) * 1000.0)
    print(f"HIT (maior gap na janela HO): {ho_gap_ms:.1f} ms | maior gap global: {max_gap_ms:.1f} ms | seqs ausentes: {missing}")
else:
    print("Poucos pings recebidos para estimar HIT.")

snr_vals, cqi_vals, mcs_vals, pusch_vals = [], [], [], []
with open("${OUT_CSV}", "w", encoding="utf-8", newline="") as f:
    w = csv.writer(f)
    w.writerow([
        "timestamp", "sat1_elev_deg", "sat2_elev_deg",
        "w1", "w2", "delta_rsrp_db",
        "isl_delay_ms", "active_pci", "rtt_ms", "dl_loop_us",
        "snr_dl_db", "cqi", "dl_mcs", "pusch_sinr", "ul_mcs",
    ])
    for ts_s, _seq, rtt_ms in pings:
        ts_ms = ts_s * 1000.0
        best = min(tel_rows, key=lambda r: abs(float(r["epoch_ms"]) - ts_ms)) if tel_rows else None
        w1, w2 = ho_weights_at(ts_s)
        delta_db = 20.0 * math.log10(max(w2, 1e-6) / max(w1, 1e-6))
        pci_now = 2 if (ho_to_pci2 and t_ramp > 0.0 and ts_s >= t_ramp) else 1
        met = nearest_metric(m2 if pci_now == 2 else m1, ts_s)
        snr_val = None
        if best:
            if pci_now == 2 and best.get("sat2_elev_deg"):
                snr_val = eval_snr_db(float(best["sat2_elev_deg"]), float(best.get("sat2_range_m", 0) or 0))
            else:
                snr_val = eval_snr_db(float(best["elevation_deg"]), float(best.get("slant_range_m", 0) or 0))
        if snr_val is not None:
            snr_vals.append(snr_val)
        if met["cqi"]:
            cqi_vals.append(int(met["cqi"]))
        if met["dl_mcs"]:
            mcs_vals.append(int(met["dl_mcs"]))
        if met["pusch_sinr"]:
            pusch_vals.append(float(met["pusch_sinr"]))
        if best:
            w.writerow([
                f"{ts_s:.3f}",
                best["elevation_deg"],
                best.get("sat2_elev_deg", ""),
                f"{w1:.3f}",
                f"{w2:.3f}",
                f"{delta_db:+.2f}",
                best["isl_delay_ms"],
                pci_now,
                f"{rtt_ms:.3f}",
                dl_loop_avg,
                f"{snr_val:.2f}" if snr_val is not None else "",
                met["cqi"],
                met["dl_mcs"],
                met["pusch_sinr"],
                met["ul_mcs"],
            ])
if snr_vals:
    print(f"SNR_DL (ativo): {min(snr_vals):.2f} .. {max(snr_vals):.2f} dB")
if cqi_vals:
    print(f"CQI (observado): {min(cqi_vals)} .. {max(cqi_vals)}")
if mcs_vals:
    print(f"DL_MCS (observado): {min(mcs_vals)} .. {max(mcs_vals)}")
if pusch_vals:
    print(f"PUSCH_SINR (observado): {min(pusch_vals):.1f} .. {max(pusch_vals):.1f} dB")
print(f"CSV consolidado salvo em ${OUT_CSV} ({len(pings)} linhas).")
PY

echo "--- channel_engine_cpp (sample_slip deve ser 0) ---"
grep -E "HO trigger|w=" "${CH_LOG}" | tail -n 15 || true
echo "--- SIB19 Updater ---"
tail -n 6 "${SIB_LOG}" || true
echo "--- Checagem pós-HO: RLC max RETX / RRC re-establishment (OAI UE) ---"
grep -E "max RETX|re-establishment|NTN Config Rxd|SIB1 decoded" "${IPC_DIR}/oaiue_stdout.log" 2>/dev/null | head -n 20 || true
echo "--- Métricas finais gNB2 (PCI=2, pusch SINR / UL BLER) ---"
tail -n 15 "${IPC_DIR}/gnb2_stdout.log" 2>/dev/null || true
echo "=== MARCO 5 FINALIZADO ==="
