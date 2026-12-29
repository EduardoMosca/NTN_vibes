#!/usr/bin/env bash
set -euo pipefail

# Validação do Marco 6 — Constelação LEO em cadeia com 3 satélites regenerativos
# (ns-sat-1 -> ns-sat-2 -> ns-sat-3), ISL multi-hop ns-3.43, canal OpenCL 3.0
# NTN-TDL-D + orçamento de enlace 3GPP TR 38.821/38.811 rural, e dois handovers
# XnAP sequenciais (PCI=1 -> PCI=2 -> PCI=3) mantendo oaitun_ue1 = 10.45.1.2.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
MODE="${NTN_MODE:-podman}"
BACKEND="opencl"
while [[ $# -gt 0 ]]; do
  case "$1" in
    --mode)
      MODE="${2:?Falta valor para --mode (podman|docker)}"
      shift 2
      ;;
    --mode=*)
      MODE="${1#*=}"
      shift
      ;;
    opencl|cpu)
      BACKEND="$1"
      shift
      ;;
    -h|--help)
      echo "Uso: [sudo] $0 [--mode podman|docker] [opencl|cpu]"
      exit 0
      ;;
    *)
      echo "ERRO: argumento desconhecido '$1' (uso: $0 [--mode podman|docker] [opencl|cpu])" >&2
      exit 2
      ;;
  esac
done

if [[ "${MODE}" != "podman" && "${MODE}" != "docker" ]]; then
  echo "ERRO: --mode inválido '${MODE}' (use podman ou docker)" >&2
  exit 2
fi

PING_COUNT="${PING_COUNT:-650}"         # 650 x 0.1 s = ~65 s
HO1_DELAY_S="${HO1_DELAY_S:-10.0}"
HO2_DELAY_S="${HO2_DELAY_S:-18.0}"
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
NS3_CTR="ntn5g-ns3-m6"
GNB1_CTR="ntn5g-gnb-m6-sat1"
GNB2_CTR="ntn5g-gnb-m6-sat2"
GNB3_CTR="ntn5g-gnb-m6-sat3"
UE_CTR="ntn5g-ue-m6"
IPC_DIR="/tmp/ntn5g"
LOG_DIR="${PROJECT_ROOT}/logs"
mkdir -p "${LOG_DIR}" "${IPC_DIR}" && chmod 0777 "${IPC_DIR}"

CH_BIN="${PROJECT_ROOT}/build/channel_engine_cpp/channel_engine"
CH_LOG="${IPC_DIR}/channel_engine_m6.log"
TEL_LOG="${IPC_DIR}/telemetry_m6.log"
SIB_LOG="${IPC_DIR}/sib19_updater_m6.log"
HO_LOG="${IPC_DIR}/ho_trigger_m6.log"
HO_TRIG_FILE1="${IPC_DIR}/ho_ramp_start"
HO_TRIG_FILE2="${IPC_DIR}/ho_ramp_start_2"
HO_EVENTS_JSON="${IPC_DIR}/ho_events_m6.json"
TEL_RAW_CSV="${IPC_DIR}/m6_raw_tel.csv"
PING_LOG="${LOG_DIR}/m6_ping.log"
OUT_CSV="${LOG_DIR}/m6_constellation_telemetry.csv"
ISL_STATE="${IPC_DIR}/isl_state.json"

TEL_PID=""
CH_PID=""
SIB_PID=""
HO_PID=""

consolidate_m6_results() {
  echo "--- Resultado do HO Trigger (Cadeia 1->2->3) ---"
  if [[ -f "${HO_LOG}" ]]; then
    cat "${HO_LOG}"
  else
    echo "ERRO: ${HO_LOG} não encontrado (ho_trigger.py não iniciou ou falhou antes de abrir o log)." >&2
  fi
  echo "--- Resumo ping 10 Hz ---"
  tail -n 5 "${PING_LOG}" || true
  echo "--- Eventos XnAP / NGAP / RRC / CU-CP / CU-UP (gNB1 PCI=1) ---"
  grep -E "XNAP|NGAP|RRC|CU-CP|CU-UP|Handover|SNStatusTransfer|UEContextRelease|rrcReconfiguration|rrcReestablishment|UE created" "${IPC_DIR}/gnb_m6_sat1.log" 2>/dev/null \
    | grep -Ev "PRACH:|measurementReport|SIB19 msg update|Run periodic" || true
  echo "--- Eventos XnAP / NGAP / RRC / CU-CP / CU-UP (gNB2 PCI=2) ---"
  grep -E "XNAP|NGAP|RRC|CU-CP|CU-UP|Handover|SNStatusTransfer|UEContextRelease|PathSwitch|rrcReconfiguration|rrcReestablishment|UE created" "${IPC_DIR}/gnb_m6_sat2.log" 2>/dev/null \
    | grep -Ev "PRACH:|measurementReport|SIB19 msg update|Run periodic" || true
  echo "--- Eventos XnAP / NGAP / RRC / CU-CP / CU-UP (gNB3 PCI=3) ---"
  grep -E "XNAP|NGAP|RRC|CU-CP|CU-UP|Handover|SNStatusTransfer|UEContextRelease|PathSwitch|rrcReconfiguration|rrcReestablishment|UE created" "${IPC_DIR}/gnb_m6_sat3.log" 2>/dev/null \
    | grep -Ev "PRACH:|measurementReport|SIB19 msg update|Run periodic" || true
  echo "--- Detecções reais de PRACH (detection_metric >= 3.0) ---"
  python3 - <<PY
import re
from pathlib import Path
pat = re.compile(r"detection_metric=([0-9]+(?:\.[0-9]+)?)")
for idx in (1, 2, 3):
    p = Path(f"${IPC_DIR}/gnb_m6_sat{idx}.log")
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
    print(f"  [gNB{idx} PCI={idx}] PRACH reais (>=3.0): {len(hits)} (total bruto={total_prach})")
    for h in hits[:15]:
        print(f"    {h}")
PY
  echo "--- Checagem pós-HO: Sync / RA / RLC max RETX / RRC re-establishment (OAI UE) ---"
  grep -E "max RETX|re-establishment|Initial sync successful|reconfigurationWithSync|4-Step RA|Timer T304|Timer T430|Got RAPID RAR|RA succeeded|handoverFailure|setting epoch_hfn|timing_advance_ntn" "${IPC_DIR}/oaiue_stdout.log" 2>/dev/null | head -n 80 || true

  python3 - <<PY
import csv, datetime as dt, json, math, re
from pathlib import Path

tel_rows = list(csv.DictReader(open("${TEL_RAW_CSV}", encoding="utf-8"))) if Path("${TEL_RAW_CSV}").exists() else []
ch_txt = Path("${CH_LOG}").read_text(errors="ignore") if Path("${CH_LOG}").exists() else ""
dl_loops = re.findall(r"dl_loop_us\(avg/max\)=([0-9]+)/", ch_txt)
dl_loop_avg = dl_loops[-1] if dl_loops else "0"
slips = re.findall(r"sample_slip=([0-9]+)", ch_txt)
last_slip = slips[-1] if slips else "?"

ue_txt = Path("${IPC_DIR}/oaiue_stdout.log").read_text(errors="ignore") if Path("${IPC_DIR}/oaiue_stdout.log").exists() else ""
pcis = re.findall(r"Initial sync successful, PCI:\s*([0-9]+)", ue_txt)
n_retx = len(re.findall(r"max RETX", ue_txt))
n_reest = len(re.findall(r"Initiating RRC re-establishment", ue_txt))
print(f"PCIs percorridos no OAI UE: {pcis} | RLC max RETX={n_retx} | RRC re-establishment={n_reest} | sample_slip={last_slip}")

events = json.loads(Path("${HO_EVENTS_JSON}").read_text()) if Path("${HO_EVENTS_JSON}").exists() else {}
hops = events.get("hops", [])
t_r1 = float(hops[0]["t_ramp_start"]) if len(hops) >= 1 else 0.0
t_r2 = float(hops[1]["t_ramp_start"]) if len(hops) >= 2 else 0.0
t_tr1 = float(hops[0]["t_trigger"]) if len(hops) >= 1 else 0.0
t_tr2 = float(hops[1]["t_trigger"]) if len(hops) >= 2 else 0.0
ramp_s = float("${HO_RAMP_S}")

snr_zenith_str = "${SNR_ZENITH_DB}".strip()
ntn_profile = "${NTN_PROFILE}".strip()
alt_m = 600000.0

def eval_snr_db(elev_deg: float, range_m: float):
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

def cos_alpha(ts_s: float, t0: float) -> float:
    if t0 <= 0.0 or ts_s <= t0: return 0.0
    if ts_s >= t0 + ramp_s: return 1.0
    return 0.5 * (1.0 - math.cos(math.pi * (ts_s - t0) / ramp_s))

def weights_at(ts_s: float):
    if t_r2 > 0.0 and ts_s >= t_r2:
        a = cos_alpha(ts_s, t_r2)
        return 0.0, (1.0 - a) * 0.85 + a * 0.15, (1.0 - a) * 0.15 + a * 0.85
    if t_r1 > 0.0 and ts_s >= t_r1:
        a = cos_alpha(ts_s, t_r1)
        return (1.0 - a) * 0.85, (1.0 - a) * 0.15 + a * 0.85, a * 0.15
    return 0.85, 0.15, 0.00

def first_log_ts(log_path: str, pattern: str):
    p = Path(log_path)
    if not p.exists(): return None
    for line in p.read_text(errors="ignore").splitlines():
        if re.search(pattern, line):
            m = re.match(r"^([0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]+)", line)
            if m:
                return dt.datetime.fromisoformat(m.group(1)[:26]).replace(tzinfo=dt.timezone.utc).timestamp()
    return None

row_re = re.compile(
    r"^\s*([123])\s+[0-9a-fA-F]+\s*\|\s*([0-9]+|n/a)\s+\S+\s+([0-9]+|n/a)\s+\S+\s+\d+\s+\d+\s+\S+\s+\d+\s*\|\s*([-\d.]+|n/a)\s+\S+\s+\S+\s+([0-9]+|n/a)"
)

def parse_gnb_metrics(stdout_path: str, anchor_ts, pci_filter: int):
    p = Path(stdout_path)
    if not p.exists() or anchor_ts is None: return []
    out, idx = [], 0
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

metrics_by_pci = {
    1: parse_gnb_metrics("${IPC_DIR}/gnb1_stdout.log", first_log_ts("${IPC_DIR}/gnb_m6_sat1.log", r"c-rnti=0x"), 1),
    2: parse_gnb_metrics("${IPC_DIR}/gnb2_stdout.log", first_log_ts("${IPC_DIR}/gnb_m6_sat2.log", r"c-rnti=0x"), 2),
    3: parse_gnb_metrics("${IPC_DIR}/gnb3_stdout.log", first_log_ts("${IPC_DIR}/gnb_m6_sat3.log", r"c-rnti=0x"), 3),
}

def nearest_metric(rows, ts_s: float):
    if not rows: return {"cqi": "", "dl_mcs": "", "pusch_sinr": "", "ul_mcs": ""}
    best = min(rows, key=lambda r: abs(r["ts"] - ts_s))
    return best if abs(best["ts"] - ts_s) <= 2.0 else {"cqi": "", "dl_mcs": "", "pusch_sinr": "", "ul_mcs": ""}

pings = []
for line in Path("${PING_LOG}").read_text(errors="ignore").splitlines():
    m = re.search(r"\[([0-9.]+)\].*icmp_seq=([0-9]+).*(?:time|tempo)=([0-9.]+)\s*ms", line)
    if m:
        pings.append((float(m.group(1)), int(m.group(2)), float(m.group(3))))

def max_gap_in(t_start: float, t_end: float) -> float:
    best = 0.0
    for i in range(1, len(pings)):
        if pings[i][0] >= t_start and pings[i - 1][0] <= t_end:
            best = max(best, (pings[i][0] - pings[i - 1][0]) * 1000.0)
    return best

if len(pings) >= 2:
    hit1 = max_gap_in(t_tr1 - 0.5, t_r1 + ramp_s + 5.0) if t_tr1 > 0 else 0.0
    hit2 = max_gap_in(t_tr2 - 0.5, t_r2 + ramp_s + 5.0) if t_tr2 > 0 else 0.0
    print(f"HIT #1 (PCI 1->2): {hit1:.1f} ms | HIT #2 (PCI 2->3): {hit2:.1f} ms | Recebidos: {len(pings)}/${PING_COUNT}")

snr_vals, cqi_vals, mcs_vals, pusch_vals = [], [], [], []
with open("${OUT_CSV}", "w", encoding="utf-8", newline="") as f:
    w = csv.writer(f)
    w.writerow([
        "timestamp", "sat1_elev_deg", "sat2_elev_deg", "sat3_elev_deg",
        "w1", "w2", "w3", "isl_delay_ms", "active_pci", "rtt_ms", "dl_loop_us",
        "snr_dl_db", "cqi", "dl_mcs", "pusch_sinr", "ul_mcs",
    ])
    for ts_s, _seq, rtt_ms in pings:
        ts_ms = ts_s * 1000.0
        best = min(tel_rows, key=lambda r: abs(float(r["epoch_ms"]) - ts_ms)) if tel_rows else None
        w1, w2, w3 = weights_at(ts_s)
        pci_now = 3 if (t_r2 > 0 and ts_s >= t_r2) else (2 if (t_r1 > 0 and ts_s >= t_r1) else 1)
        met = nearest_metric(metrics_by_pci[pci_now], ts_s)
        snr_val = None
        if best:
            if pci_now == 3 and best.get("sat3_elev_deg"):
                snr_val = eval_snr_db(float(best["sat3_elev_deg"]), float(best.get("sat3_range_m", 0) or 0))
            elif pci_now == 2 and best.get("sat2_elev_deg"):
                snr_val = eval_snr_db(float(best["sat2_elev_deg"]), float(best.get("sat2_range_m", 0) or 0))
            else:
                snr_val = eval_snr_db(float(best["elevation_deg"]), float(best.get("slant_range_m", 0) or 0))
        if snr_val is not None: snr_vals.append(snr_val)
        if met["cqi"]: cqi_vals.append(int(met["cqi"]))
        if met["dl_mcs"]: mcs_vals.append(int(met["dl_mcs"]))
        if met["pusch_sinr"]: pusch_vals.append(float(met["pusch_sinr"]))
        if best:
            w.writerow([
                f"{ts_s:.3f}",
                best["elevation_deg"],
                best.get("sat2_elev_deg", ""),
                best.get("sat3_elev_deg", ""),
                f"{w1:.3f}", f"{w2:.3f}", f"{w3:.3f}",
                best["isl_delay_ms"], pci_now, f"{rtt_ms:.3f}", dl_loop_avg,
                f"{snr_val:.2f}" if snr_val is not None else "",
                met["cqi"], met["dl_mcs"], met["pusch_sinr"], met["ul_mcs"],
            ])
if snr_vals: print(f"SNR_DL (ativo): {min(snr_vals):.2f} .. {max(snr_vals):.2f} dB")
if cqi_vals: print(f"CQI (observado): {min(cqi_vals)} .. {max(cqi_vals)}")
if mcs_vals: print(f"DL_MCS (observado): {min(mcs_vals)} .. {max(mcs_vals)}")
if pusch_vals: print(f"PUSCH_SINR (observado): {min(pusch_vals):.1f} .. {max(pusch_vals):.1f} dB")
print(f"CSV consolidado salvo em ${OUT_CSV} ({len(pings)} linhas).")
PY

  echo "--- channel_engine_cpp (sample_slip deve ser 0) ---"
  grep -E "HO #[12] trigger|w=" "${CH_LOG}" | tail -n 15 || true
  echo "--- SIB19 Updater (3 sats) ---"
  tail -n 9 "${SIB_LOG}" || true
}

run_docker_mode() {
  if ! docker info >/dev/null 2>&1; then
    echo "ERRO: daemon Docker inacessível em --mode docker." >&2
    exit 1
  fi

  local d_ran_img="${NTN_RAN_IMAGE:-ntn-ran:latest}"
  local d_ch_img="${NTN_CHANNEL_IMAGE:-ntn-channel:latest}"
  local d_ch_bin="/workspace/build/channel_engine_cpp_docker/channel_engine"
  local rt_args=()
  if [[ "${NTN_ENABLE_RTPRIO:-0}" == "1" ]]; then
    rt_args=(--cap-add=SYS_NICE --ulimit rtprio=99)
  fi
  local ch_cpu_args=() ue_cpu_args=()
  if [[ -n "${NTN_CH_CPUS:-}" ]]; then ch_cpu_args=(--cpuset-cpus="${NTN_CH_CPUS}"); fi
  if [[ -n "${NTN_UE_CPUS:-}" ]]; then ue_cpu_args=(--cpuset-cpus="${NTN_UE_CPUS}"); fi

  cleanup_docker() {
    echo "=== [Cleanup Docker] Encerrando exclusivamente containers e redes ntn-* ==="
    "${SCRIPT_DIR}/setup_docker_net.sh" down >/dev/null 2>&1 || true
  }
  trap cleanup_docker EXIT

  # Limpa IPC/logs anteriores (usa ntn-channel como fallback caso haja arquivos criados por UID 0)
  rm -f "${IPC_DIR}"/*.ipc \
    "${IPC_DIR}/gnb1_stdout.log" "${IPC_DIR}/gnb2_stdout.log" "${IPC_DIR}/gnb3_stdout.log" \
    "${IPC_DIR}/gnb_m6_sat1.log" "${IPC_DIR}/gnb_m6_sat2.log" "${IPC_DIR}/gnb_m6_sat3.log" \
    "${IPC_DIR}/oaiue_stdout.log" \
    "${CH_LOG}" "${TEL_LOG}" "${SIB_LOG}" "${HO_LOG}" \
    "${HO_TRIG_FILE1}" "${HO_TRIG_FILE1}.tmp" "${HO_TRIG_FILE2}" "${HO_TRIG_FILE2}.tmp" \
    "${HO_EVENTS_JSON}" "${TEL_RAW_CSV}" "${PING_LOG}" "${ISL_STATE}" 2>/dev/null || \
  docker run --rm --name ntn-clean-ipc -v "${IPC_DIR}:${IPC_DIR}" "${d_ch_img}" \
    rm -f "${IPC_DIR}"/*.ipc "${IPC_DIR}"/*.log "${IPC_DIR}"/*.csv "${IPC_DIR}"/*.json "${IPC_DIR}"/ho_ramp_start* "${IPC_DIR}"/*_rt.yml

  mkdir -p "${LOG_DIR}" "${IPC_DIR}"
  chmod 0777 "${LOG_DIR}" "${IPC_DIR}" 2>/dev/null || true

  echo "=== [Prep Docker] Garantindo build incremental de channel_engine_cpp em ${d_ch_img} ==="
  docker run --rm --name ntn-ch-build \
    -v "${PROJECT_ROOT}:/workspace" \
    -v ntn-build:/workspace/build \
    "${d_ch_img}" \
    bash -euo pipefail -c "
      if [[ ! -f /workspace/build/channel_engine_cpp_docker/build.ninja ]]; then
        cmake -S /workspace/channel_engine_cpp -B /workspace/build/channel_engine_cpp_docker -G Ninja \
          -DCMAKE_BUILD_TYPE=Release -DENABLE_OPENCL=ON -DENABLE_NATIVE_ARCH=ON -DBUILD_TESTING=OFF
      fi
      cmake --build /workspace/build/channel_engine_cpp_docker -j \$(nproc)
    "

  echo "=== [1-3/7 Docker] Subindo ntn-underlay, ntn-mgmt, ntn-open5gs, ntn-ns3 e ntn-sat1..3 ==="
  NUM_SATS=3 BASE_ISL_MS="${BASE_ISL_MS}" AMP_ISL_MS="${AMP_ISL_MS}" NS3_DURATION_S=260 START_SATS=1 \
    "${SCRIPT_DIR}/setup_docker_net.sh" up

  echo "=== [4/7 Docker] Validando conectividade ISL VXLAN + ns-3.43 TapBridge ==="
  docker exec ntn-sat1 env LC_ALL=C ping -c 2 -W 2 10.53.20.1
  docker exec ntn-sat2 env LC_ALL=C ping -c 2 -W 2 10.53.30.1
  docker exec ntn-sat1 env LC_ALL=C ping -c 2 -W 2 10.53.1.2
  docker exec ntn-sat2 env LC_ALL=C ping -c 2 -W 2 10.53.1.2
  docker exec ntn-sat3 env LC_ALL=C ping -c 2 -W 2 10.53.1.2

  echo "=== [5/7 Docker] Iniciando ntn-channel (GPU OpenCL + telemetria 3-sat + channel_engine_cpp) ==="
  docker rm -f ntn-channel >/dev/null 2>&1 || true
  docker run -d --name ntn-channel \
    "${ch_cpu_args[@]}" "${rt_args[@]}" \
    --gpus all \
    -e NVIDIA_VISIBLE_DEVICES=all \
    -e NVIDIA_DRIVER_CAPABILITIES=compute,utility \
    --network ntn-mgmt --ip 10.99.0.2 \
    -v "${PROJECT_ROOT}:/workspace" \
    -v ntn-build:/workspace/build \
    -v "${IPC_DIR}:${IPC_DIR}" \
    "${d_ch_img}" sleep infinity >/dev/null

  docker exec -d ntn-channel bash -c "
    python3 /workspace/orbital_hypatia_ns3/leo_telemetry_publisher.py \
      --endpoint ipc://${IPC_DIR}/orbital_telemetry.ipc \
      --source analytic --num-sats 3 --sat-sep-s ${SAT_SEP_S} \
      --interval-ms 100 --t-start-s ${T_START_S} --duration-s 200 \
      --gnb-ws ws://10.99.0.11:8001 --gnb2-ws ws://10.99.0.12:8001 --gnb3-ws ws://10.99.0.13:8001 \
      --isl-state ${ISL_STATE} --log-csv ${TEL_RAW_CSV} --print-first \
      > ${TEL_LOG} 2>&1
  "
  for i in $(seq 1 25); do
    if grep -q "\[INIT-SAT3\]" "${TEL_LOG}" 2>/dev/null; then break; fi
    sleep 0.2
  done

  EPOCH_UTC="$(date -u '+%Y-%m-%dT%H:%M:%S.000')"
  RUN_START_ISO="$(date -u '+%Y-%m-%dT%H:%M:%SZ')"
  INIT_LINE="$(grep "\[INIT\]" "${TEL_LOG}" | head -n 1)"
  INIT2_LINE="$(grep "\[INIT-SAT2\]" "${TEL_LOG}" | head -n 1)"
  INIT3_LINE="$(grep "\[INIT-SAT3\]" "${TEL_LOG}" | head -n 1)"
  echo "  ${INIT_LINE}"
  echo "  ${INIT2_LINE}"
  echo "  ${INIT3_LINE}"

  INIT_DELAY_MS="$(python3 -c "import re; m=re.search(r'delay_us=([0-9.]+)', '${INIT_LINE}'); print(f'{float(m.group(1))/1000.0:.6f}')")"
  INIT_POS="$(python3 -c "import re; m=re.search(r'pos=\(([^)]+)\)', '${INIT_LINE}'); print(m.group(1))")"
  INIT_VEL="$(python3 -c "import re; m=re.search(r'vel=\(([^)]+)\)', '${INIT_LINE}'); print(m.group(1))")"
  INIT2_POS="$(python3 -c "import re; m=re.search(r'pos=\(([^)]+)\)', '${INIT2_LINE}'); print(m.group(1))")"
  INIT2_VEL="$(python3 -c "import re; m=re.search(r'vel=\(([^)]+)\)', '${INIT2_LINE}'); print(m.group(1))")"
  INIT3_POS="$(python3 -c "import re; m=re.search(r'pos=\(([^)]+)\)', '${INIT3_LINE}'); print(m.group(1))")"
  INIT3_VEL="$(python3 -c "import re; m=re.search(r'vel=\(([^)]+)\)', '${INIT3_LINE}'); print(m.group(1))")"
  IFS=',' read -r PX1 PY1 PZ1 <<< "${INIT_POS}"
  IFS=',' read -r VX1 VY1 VZ1 <<< "${INIT_VEL}"
  IFS=',' read -r PX2 PY2 PZ2 <<< "${INIT2_POS}"
  IFS=',' read -r VX2 VY2 VZ2 <<< "${INIT2_VEL}"
  IFS=',' read -r PX3 PY3 PZ3 <<< "${INIT3_POS}"
  IFS=',' read -r VX3 VY3 VZ3 <<< "${INIT3_VEL}"

  python3 - <<PY
from pathlib import Path
for sat, px, py, pz, vx, vy, vz in [
    ("sat1", "${PX1}", "${PY1}", "${PZ1}", "${VX1}", "${VY1}", "${VZ1}"),
    ("sat2", "${PX2}", "${PY2}", "${PZ2}", "${VX2}", "${VY2}", "${VZ2}"),
    ("sat3", "${PX3}", "${PY3}", "${PZ3}", "${VX3}", "${VY3}", "${VZ3}"),
]:
    txt = Path(f"${PROJECT_ROOT}/configs/ocudu/gnb_ntn_leo_m6_{sat}.yml").read_text()
    txt = txt.replace('epoch_timestamp: "2026-12-24T07:00:00.000"', 'epoch_timestamp: "${EPOCH_UTC}"')
    txt = txt.replace('pos_x: 4402751', f'pos_x: {px}')
    txt = txt.replace('pos_y: -4559182', f'pos_y: {py}')
    txt = txt.replace('pos_z: -2910651', f'pos_z: {pz}')
    txt = txt.replace('vel_x: 0', f'vel_x: {vx}')
    txt = txt.replace('vel_y: 0', f'vel_y: {vy}')
    txt = txt.replace('vel_z: 0', f'vel_z: {vz}')
    Path(f"${IPC_DIR}/gnb_m6_{sat}_rt.yml").write_text(txt)
PY

  local lb_flags=""
  if [[ -n "${SNR_ZENITH_DB}" ]]; then
    lb_flags+=" --snr-zenith-db ${SNR_ZENITH_DB} --ntn-profile ${NTN_PROFILE}"
  fi
  if [[ "${TDL_PROFILE}" != "none" ]]; then
    lb_flags+=" --tdl-profile ${TDL_PROFILE}"
  fi

  docker exec -d ntn-channel bash -c "
    stdbuf -oL -eL ${d_ch_bin} \
      --mode multi-leo --num-sats 3 --backend ${BACKEND} --realtime-pace \
      --ho-gain-profile --ho-trigger-file ${HO_TRIG_FILE1} --ho-trigger-file2 ${HO_TRIG_FILE2} \
      --ho-ramp-s ${HO_RAMP_S} \
      --srate 7.68e6 --delay-ms ${INIT_DELAY_MS} --max-delay-ms 12.0 --ta-margin-us ${TA_MARGIN_US} \
      --telemetry ipc://${IPC_DIR}/orbital_telemetry.ipc \
      --kernel /workspace/channel_engine_cpp/kernels/ntn_channel.cl \
      ${lb_flags} \
      --stats-ms 500 > ${CH_LOG} 2>&1
  "
  sleep 1

  echo "=== [6/7 Docker] Iniciando gNB1..3 (ntn-sat1..3) + sib19_updater + ntn-oaiue ==="
  for i in 1 2 3; do
    docker exec -d "ntn-sat${i}" bash -c \
      "stdbuf -oL -eL /workspace/build/ocudu/apps/gnb/gnb -c ${IPC_DIR}/gnb_m6_sat${i}_rt.yml > ${IPC_DIR}/gnb${i}_stdout.log 2>&1"
  done

  for i in $(seq 1 35); do
    if grep -q "Waiting for request" "${IPC_DIR}/gnb_m6_sat1.log" 2>/dev/null && \
       grep -q "Waiting for request" "${IPC_DIR}/gnb_m6_sat2.log" 2>/dev/null && \
       grep -q "Waiting for request" "${IPC_DIR}/gnb_m6_sat3.log" 2>/dev/null; then
      echo "Todos os 3 gNBs M6 Docker (PCI=1 <-> PCI=2 <-> PCI=3) prontos (${i}s)!"
      break
    fi
    if [[ "${i}" -eq 35 ]]; then
      echo "ERRO: gNB1/gNB2/gNB3 M6 não iniciaram em 35s."
      tail -n 20 "${IPC_DIR}/gnb1_stdout.log" || true
      tail -n 20 "${IPC_DIR}/gnb2_stdout.log" || true
      tail -n 20 "${IPC_DIR}/gnb3_stdout.log" || true
      exit 1
    fi
    sleep 1
  done

  echo "--- Open5GS AMF (Number of gNBs is now 3) ---"
  docker logs --since "${RUN_START_ISO}" ntn-open5gs 2>&1 | grep -E "gNB|Number of gNB|10\.53\.(10|20|30)" || true

  docker exec -d ntn-channel bash -c "
    python3 /workspace/ran/sib19_updater.py \
      --telemetry ipc://${IPC_DIR}/orbital_telemetry.ipc \
      --ws-url ws://10.99.0.11:8001 --ws2-url ws://10.99.0.12:8001 --ws3-url ws://10.99.0.13:8001 \
      --satellite-idx 0 --period-s 5.0 > ${SIB_LOG} 2>&1
  "

  LIVE_DOPPLER_DL="$(python3 -c "
import re, pathlib
m = re.findall(r'doppler_dl=([+-]?[0-9.]+)Hz', pathlib.Path('${TEL_LOG}').read_text())
print(m[-1] if m else '0')
")"

  docker rm -f ntn-oaiue >/dev/null 2>&1 || true
  docker run -d --name ntn-oaiue \
    "${ue_cpu_args[@]}" "${rt_args[@]}" \
    --network none \
    --cap-add=NET_ADMIN --cap-add=NET_RAW \
    --device /dev/net/tun:/dev/net/tun \
    --sysctl net.ipv4.conf.all.rp_filter=0 \
    --sysctl net.ipv4.conf.default.rp_filter=0 \
    -v "${PROJECT_ROOT}:/workspace" \
    -v ntn-build:/workspace/build \
    -v ntn-oai-ran-build:/workspace/openairinterface5g/cmake_targets/ran_build \
    -v "${IPC_DIR}:${IPC_DIR}" \
    "${d_ran_img}" \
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
      echo "Attach M6 Docker concluído em ${i}s! oaitun_ue1 = 10.45.1.2"
      break
    fi
    sleep 1
  done

  if ! docker exec ntn-oaiue ip -4 addr show dev oaitun_ue1 2>/dev/null | grep -q "10.45.1.2"; then
    echo "ERRO: oaitun_ue1 não obteve 10.45.1.2 em 60s dentro de ntn-oaiue."
    tail -n 25 "${IPC_DIR}/oaiue_stdout.log" || true
    tail -n 15 "${CH_LOG}" || true
    exit 1
  fi

  docker exec ntn-oaiue ip route replace 10.53.1.0/24 dev oaitun_ue1

  echo "=== [7/7 Docker] Executando ping 10 Hz (${PING_COUNT} x 0.1 s) + cadeia HO 1->2 (${HO1_DELAY_S}s) e 2->3 (${HO2_DELAY_S}s) ==="
  local ho_rc=0
  docker exec ntn-channel bash -c "
    python3 -u /workspace/ran/ho_trigger.py \
      --chain '1->2,2->3' \
      --ws-urls '1=ws://10.99.0.11:8001,2=ws://10.99.0.12:8001,3=ws://10.99.0.13:8001' \
      --gnb-logs '1=${IPC_DIR}/gnb_m6_sat1.log,2=${IPC_DIR}/gnb_m6_sat2.log,3=${IPC_DIR}/gnb_m6_sat3.log' \
      --ue-log '${IPC_DIR}/oaiue_stdout.log' \
      --plmn 00101 --tac 7 \
      --hop-delays '${HO1_DELAY_S},${HO2_DELAY_S}' --ramp-lead-ms '${HO_RAMP_LEAD_MS}' \
      --epoch-lead-frames 12 --epoch-timeout-s 15.0 \
      --trigger-files '${HO_TRIG_FILE1},${HO_TRIG_FILE2}' \
      --events-json '${HO_EVENTS_JSON}' \
      > '${HO_LOG}' 2>&1
  " &
  local d_ho_pid=$!

  docker exec ntn-oaiue env LC_ALL=C ping -D -I oaitun_ue1 -i 0.1 -c "${PING_COUNT}" 10.53.1.2 > "${PING_LOG}" 2>&1 || true
  wait "${d_ho_pid}" || ho_rc=$?
  if [[ "${ho_rc}" -ne 0 ]]; then
    echo "AVISO: ho_trigger.py encerrou com código de saída ${ho_rc} (veja ${HO_LOG})." >&2
  fi
  consolidate_m6_results
  return "${ho_rc}"
}

if [[ "${MODE}" == "docker" ]]; then
  run_docker_mode
  exit 0
fi

if [[ "$(id -u)" -ne 0 ]]; then
  echo "ERRO: Em modo podman, execute como root: sudo $0 [opencl|cpu] (ou use --mode docker sem sudo)"
  exit 1
fi

cleanup() {
  echo "=== [Cleanup] Encerrando processos do Marco 6 ==="
  for pid in "${HO_PID}" "${SIB_PID}" "${CH_PID}" "${TEL_PID}"; do
    if [[ -n "${pid}" ]] && kill -0 "${pid}" 2>/dev/null; then
      kill "${pid}" 2>/dev/null || true
      wait "${pid}" 2>/dev/null || true
    fi
  done
  podman rm -f "${UE_CTR}" "${GNB1_CTR}" "${GNB2_CTR}" "${GNB3_CTR}" "${NS3_CTR}" >/dev/null 2>&1 || true
  ip rule del from 10.45.1.2 lookup 100 >/dev/null 2>&1 || true
  ip route flush table 100 >/dev/null 2>&1 || true
  "${SCRIPT_DIR}/setup_netns.sh" down >/dev/null 2>&1 || true
}
trap cleanup EXIT

rm -f "${IPC_DIR}"/*.ipc \
  "${IPC_DIR}/gnb1_stdout.log" "${IPC_DIR}/gnb2_stdout.log" "${IPC_DIR}/gnb3_stdout.log" \
  "${IPC_DIR}/gnb_m6_sat1.log" "${IPC_DIR}/gnb_m6_sat2.log" "${IPC_DIR}/gnb_m6_sat3.log" \
  "${IPC_DIR}/oaiue_stdout.log" \
  "${CH_LOG}" "${TEL_LOG}" "${SIB_LOG}" "${HO_LOG}" \
  "${HO_TRIG_FILE1}" "${HO_TRIG_FILE1}.tmp" "${HO_TRIG_FILE2}" "${HO_TRIG_FILE2}.tmp" \
  "${HO_EVENTS_JSON}" "${TEL_RAW_CSV}" "${PING_LOG}" "${ISL_STATE}"

# Garante imagem ns-3 com suporte a --tap-sat3 (rebuild incremental offline ~5 s se necessário).
if ! podman image exists "${NS3_IMAGE}" && [[ -f "${NS3_TAR}" ]]; then
  podman load -i "${NS3_TAR}" >/dev/null
fi
if ! podman run --rm "${NS3_IMAGE}" --help 2>&1 | grep -q "tap-sat3"; then
  echo "=== [Prep] Rebuild incremental offline de ${NS3_IMAGE} (--tap-sat3) ==="
  podman build --network none \
    -f "${PROJECT_ROOT}/orbital_hypatia_ns3/Dockerfile.ns3.incremental" \
    -t "${NS3_IMAGE}" \
    "${PROJECT_ROOT}/orbital_hypatia_ns3"
  rm -f "${NS3_TAR}.tmp"
  podman save -o "${NS3_TAR}.tmp" "${NS3_IMAGE}"
  mv -f "${NS3_TAR}.tmp" "${NS3_TAR}"
fi

echo "=== [1/7] Garantindo Open5GS 5GC (10.53.1.2) ==="
PODMAN_COMPOSE_PROVIDER=podman-compose podman compose \
  -f "${PROJECT_ROOT}/configs/open5gs/compose.yml" up -d --no-build 5gc
for i in $(seq 1 60); do
  if podman exec open5gs_5gc nc -z 127.0.0.20 7777 >/dev/null 2>&1; then break; fi
  sleep 1
done

echo "=== [2/7] Configurando ns-sat-1 (10.53.10.1) + ns-sat-2 (10.53.20.1) + ns-sat-3 (10.53.30.1) ==="
"${SCRIPT_DIR}/setup_netns.sh" up-constellation

echo "=== [3/7] Iniciando ns-3.43 TapBridge 3-sat (tap-sat-1 + tap-sat-2 + tap-sat-3 + tap-gw-1) ==="
podman rm -f "${NS3_CTR}" >/dev/null 2>&1 || true
podman run -d --name "${NS3_CTR}" \
  --network host \
  --privileged \
  --device /dev/net/tun:/dev/net/tun \
  -v "${IPC_DIR}:${IPC_DIR}" \
  "${NS3_IMAGE}" \
  --tap-sat=tap-sat-1 --tap-sat2=tap-sat-2 --tap-sat3=tap-sat-3 --tap-gw=tap-gw-1 \
  --base-isl-ms="${BASE_ISL_MS}" --amp-isl-ms="${AMP_ISL_MS}" --period-s=60 \
  --duration-s=260 --state-file="${ISL_STATE}"
sleep 2

echo "=== [4/7] Validando conectividade ISL entre ns-sat-1, ns-sat-2, ns-sat-3 e Open5GS ==="
ip netns exec ns-sat-1 ping -c 2 -W 2 10.53.20.1
ip netns exec ns-sat-2 ping -c 2 -W 2 10.53.30.1
ip netns exec ns-sat-1 ping -c 2 -W 2 10.53.1.2
ip netns exec ns-sat-2 ping -c 2 -W 2 10.53.1.2
ip netns exec ns-sat-3 ping -c 2 -W 2 10.53.1.2

echo "=== [5/7] Iniciando telemetria 3-sat (sep=${SAT_SEP_S}s) + channel_engine_cpp (--mode multi-leo --num-sats 3) ==="
python3 "${PROJECT_ROOT}/orbital_hypatia_ns3/leo_telemetry_publisher.py" \
  --endpoint "ipc://${IPC_DIR}/orbital_telemetry.ipc" \
  --source analytic --num-sats 3 --sat-sep-s "${SAT_SEP_S}" \
  --interval-ms 100 --t-start-s "${T_START_S}" --duration-s 200 \
  --gnb-ws "ws://10.99.0.11:8001" --gnb2-ws "ws://10.99.0.12:8001" --gnb3-ws "ws://10.99.0.13:8001" \
  --isl-state "${ISL_STATE}" --log-csv "${TEL_RAW_CSV}" --print-first \
  > "${TEL_LOG}" 2>&1 &
TEL_PID=$!
for i in $(seq 1 20); do
  if grep -q "\[INIT-SAT3\]" "${TEL_LOG}" 2>/dev/null; then break; fi
  sleep 0.2
done

EPOCH_UTC="$(date -u '+%Y-%m-%dT%H:%M:%S.000')"
RUN_START_ISO="$(date -u '+%Y-%m-%dT%H:%M:%SZ')"
INIT_LINE="$(grep "\[INIT\]" "${TEL_LOG}" | head -n 1)"
INIT2_LINE="$(grep "\[INIT-SAT2\]" "${TEL_LOG}" | head -n 1)"
INIT3_LINE="$(grep "\[INIT-SAT3\]" "${TEL_LOG}" | head -n 1)"
echo "  ${INIT_LINE}"
echo "  ${INIT2_LINE}"
echo "  ${INIT3_LINE}"

INIT_DELAY_MS="$(python3 -c "import re; m=re.search(r'delay_us=([0-9.]+)', '${INIT_LINE}'); print(f'{float(m.group(1))/1000.0:.6f}')")"
INIT_POS="$(python3 -c "import re; m=re.search(r'pos=\(([^)]+)\)', '${INIT_LINE}'); print(m.group(1))")"
INIT_VEL="$(python3 -c "import re; m=re.search(r'vel=\(([^)]+)\)', '${INIT_LINE}'); print(m.group(1))")"
INIT2_POS="$(python3 -c "import re; m=re.search(r'pos=\(([^)]+)\)', '${INIT2_LINE}'); print(m.group(1))")"
INIT2_VEL="$(python3 -c "import re; m=re.search(r'vel=\(([^)]+)\)', '${INIT2_LINE}'); print(m.group(1))")"
INIT3_POS="$(python3 -c "import re; m=re.search(r'pos=\(([^)]+)\)', '${INIT3_LINE}'); print(m.group(1))")"
INIT3_VEL="$(python3 -c "import re; m=re.search(r'vel=\(([^)]+)\)', '${INIT3_LINE}'); print(m.group(1))")"
IFS=',' read -r PX1 PY1 PZ1 <<< "${INIT_POS}"
IFS=',' read -r VX1 VY1 VZ1 <<< "${INIT_VEL}"
IFS=',' read -r PX2 PY2 PZ2 <<< "${INIT2_POS}"
IFS=',' read -r VX2 VY2 VZ2 <<< "${INIT2_VEL}"
IFS=',' read -r PX3 PY3 PZ3 <<< "${INIT3_POS}"
IFS=',' read -r VX3 VY3 VZ3 <<< "${INIT3_VEL}"

python3 - <<PY
from pathlib import Path
for sat, px, py, pz, vx, vy, vz in [
    ("sat1", "${PX1}", "${PY1}", "${PZ1}", "${VX1}", "${VY1}", "${VZ1}"),
    ("sat2", "${PX2}", "${PY2}", "${PZ2}", "${VX2}", "${VY2}", "${VZ2}"),
    ("sat3", "${PX3}", "${PY3}", "${PZ3}", "${VX3}", "${VY3}", "${VZ3}"),
]:
    txt = Path(f"${PROJECT_ROOT}/configs/ocudu/gnb_ntn_leo_m6_{sat}.yml").read_text()
    txt = txt.replace('epoch_timestamp: "2026-12-24T07:00:00.000"', 'epoch_timestamp: "${EPOCH_UTC}"')
    txt = txt.replace('pos_x: 4402751', f'pos_x: {px}')
    txt = txt.replace('pos_y: -4559182', f'pos_y: {py}')
    txt = txt.replace('pos_z: -2910651', f'pos_z: {pz}')
    txt = txt.replace('vel_x: 0', f'vel_x: {vx}')
    txt = txt.replace('vel_y: 0', f'vel_y: {vy}')
    txt = txt.replace('vel_z: 0', f'vel_z: {vz}')
    Path(f"${IPC_DIR}/gnb_m6_{sat}_rt.yml").write_text(txt)
PY

LINK_BUDGET_ARGS=()
if [[ -n "${SNR_ZENITH_DB}" ]]; then
  LINK_BUDGET_ARGS+=(--snr-zenith-db "${SNR_ZENITH_DB}" --ntn-profile "${NTN_PROFILE}")
fi
if [[ "${TDL_PROFILE}" != "none" ]]; then
  LINK_BUDGET_ARGS+=(--tdl-profile "${TDL_PROFILE}")
fi

stdbuf -oL -eL "${CH_BIN}" \
  --mode multi-leo --num-sats 3 --backend "${BACKEND}" --realtime-pace \
  --ho-gain-profile --ho-trigger-file "${HO_TRIG_FILE1}" --ho-trigger-file2 "${HO_TRIG_FILE2}" \
  --ho-ramp-s "${HO_RAMP_S}" \
  --srate 7.68e6 --delay-ms "${INIT_DELAY_MS}" --max-delay-ms 12.0 --ta-margin-us "${TA_MARGIN_US}" \
  --telemetry "ipc://${IPC_DIR}/orbital_telemetry.ipc" \
  --kernel "${PROJECT_ROOT}/channel_engine_cpp/kernels/ntn_channel.cl" \
  "${LINK_BUDGET_ARGS[@]}" \
  --stats-ms 500 > "${CH_LOG}" 2>&1 &
CH_PID=$!
sleep 1

echo "=== [6/7] Subindo gNB1 (PCI=1) + gNB2 (PCI=2) + gNB3 (PCI=3) + sib19_updater 3-sat ==="
podman run -d --name "${GNB1_CTR}" \
  --network="ns:/run/netns/ns-sat-1" \
  --cap-add=NET_ADMIN --cap-add=SYS_ADMIN --cap-add=SYS_NICE --cap-add=NET_RAW \
  -v "${PROJECT_ROOT}:/workspace" -v "${IPC_DIR}:${IPC_DIR}" "${RAN_IMAGE}" \
  bash -c "stdbuf -oL -eL /workspace/build/ocudu/apps/gnb/gnb -c ${IPC_DIR}/gnb_m6_sat1_rt.yml > ${IPC_DIR}/gnb1_stdout.log 2>&1"

podman run -d --name "${GNB2_CTR}" \
  --network="ns:/run/netns/ns-sat-2" \
  --cap-add=NET_ADMIN --cap-add=SYS_ADMIN --cap-add=SYS_NICE --cap-add=NET_RAW \
  -v "${PROJECT_ROOT}:/workspace" -v "${IPC_DIR}:${IPC_DIR}" "${RAN_IMAGE}" \
  bash -c "stdbuf -oL -eL /workspace/build/ocudu/apps/gnb/gnb -c ${IPC_DIR}/gnb_m6_sat2_rt.yml > ${IPC_DIR}/gnb2_stdout.log 2>&1"

podman run -d --name "${GNB3_CTR}" \
  --network="ns:/run/netns/ns-sat-3" \
  --cap-add=NET_ADMIN --cap-add=SYS_ADMIN --cap-add=SYS_NICE --cap-add=NET_RAW \
  -v "${PROJECT_ROOT}:/workspace" -v "${IPC_DIR}:${IPC_DIR}" "${RAN_IMAGE}" \
  bash -c "stdbuf -oL -eL /workspace/build/ocudu/apps/gnb/gnb -c ${IPC_DIR}/gnb_m6_sat3_rt.yml > ${IPC_DIR}/gnb3_stdout.log 2>&1"

for i in $(seq 1 35); do
  if grep -q "Waiting for request" "${IPC_DIR}/gnb_m6_sat1.log" 2>/dev/null && \
     grep -q "Waiting for request" "${IPC_DIR}/gnb_m6_sat2.log" 2>/dev/null && \
     grep -q "Waiting for request" "${IPC_DIR}/gnb_m6_sat3.log" 2>/dev/null; then
    echo "Todos os 3 gNBs M6 (PCI=1 <-> PCI=2 <-> PCI=3) prontos (${i}s)!"
    break
  fi
  if [[ "${i}" -eq 35 ]]; then
    echo "ERRO: gNB1/gNB2/gNB3 M6 não iniciaram em 35s."
    tail -n 20 "${IPC_DIR}/gnb1_stdout.log" || true
    tail -n 20 "${IPC_DIR}/gnb2_stdout.log" || true
    tail -n 20 "${IPC_DIR}/gnb3_stdout.log" || true
    exit 1
  fi
  sleep 1
done

echo "--- Open5GS AMF (Number of gNBs is now 3) ---"
podman logs --since "${RUN_START_ISO}" open5gs_5gc 2>&1 | grep -E "gNB|Number of gNB|10\.53\.(10|20|30)" || true

python3 "${PROJECT_ROOT}/ran/sib19_updater.py" \
  --telemetry "ipc://${IPC_DIR}/orbital_telemetry.ipc" \
  --ws-url "ws://10.99.0.11:8001" --ws2-url "ws://10.99.0.12:8001" --ws3-url "ws://10.99.0.13:8001" \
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
    echo "Attach M6 concluído em ${i}s! oaitun_ue1 = 10.45.1.2"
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

echo "=== [7/7] Executando ping 10 Hz (${PING_COUNT} x 0.1 s) + cadeia HO 1->2 (${HO1_DELAY_S}s) e 2->3 (${HO2_DELAY_S}s) ==="
python3 "${PROJECT_ROOT}/ran/ho_trigger.py" \
  --chain "1->2,2->3" \
  --ws-urls "1=ws://10.99.0.11:8001,2=ws://10.99.0.12:8001,3=ws://10.99.0.13:8001" \
  --gnb-logs "1=${IPC_DIR}/gnb_m6_sat1.log,2=${IPC_DIR}/gnb_m6_sat2.log,3=${IPC_DIR}/gnb_m6_sat3.log" \
  --ue-log "${IPC_DIR}/oaiue_stdout.log" \
  --plmn 00101 --tac 7 \
  --hop-delays "${HO1_DELAY_S},${HO2_DELAY_S}" --ramp-lead-ms "${HO_RAMP_LEAD_MS}" \
  --epoch-lead-frames 12 --epoch-timeout-s 15.0 \
  --trigger-files "${HO_TRIG_FILE1},${HO_TRIG_FILE2}" \
  --events-json "${HO_EVENTS_JSON}" \
  > "${HO_LOG}" 2>&1 &
HO_PID=$!

LC_ALL=C ping -D -I oaitun_ue1 -i 0.1 -c "${PING_COUNT}" 10.53.1.2 > "${PING_LOG}" 2>&1 || true
wait "${HO_PID}" 2>/dev/null || true

consolidate_m6_results
