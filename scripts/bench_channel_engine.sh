#!/usr/bin/env bash
set -euo pipefail

# Benchmark isolado CPU (-O3 -march=native: AVX2/AVX-512) vs. OpenCL 3.0 (Intel Arc ou NVIDIA GPU)
# fora do lockstep ZMQ/realtime-pace, exercitando Farrow cúbico + Doppler + FSPL + AWGN (+ NTN-TDL-D opcional).
#
# Uso:
#   ./scripts/bench_channel_engine.sh [OUT_CSV]
#   ./scripts/bench_channel_engine.sh --mode host [--tdl-profile none|ntn-tdl-d] [--csv path]
#   ./scripts/bench_channel_engine.sh --mode docker [--tdl-profile ntn-tdl-d] [--csv path]

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

MODE="${NTN_MODE:-host}"
TDL_PROFILE=""
NOISE_STD="${NOISE_STD:-0.005}"
ITERS_ARG=()
OUT_CSV=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --mode)
      MODE="${2:?Falta valor para --mode (host|docker)}"
      shift 2
      ;;
    --mode=*)
      MODE="${1#*=}"
      shift
      ;;
    --tdl-profile)
      TDL_PROFILE="${2:?Falta valor para --tdl-profile (none|ntn-tdl-d)}"
      shift 2
      ;;
    --tdl-profile=*)
      TDL_PROFILE="${1#*=}"
      shift
      ;;
    --csv)
      OUT_CSV="${2:?Falta valor para --csv}"
      shift 2
      ;;
    --csv=*)
      OUT_CSV="${1#*=}"
      shift
      ;;
    --noise-std)
      NOISE_STD="${2:?Falta valor para --noise-std}"
      shift 2
      ;;
    --iters)
      ITERS_ARG=(--iters "${2:?Falta valor para --iters}")
      shift 2
      ;;
    -h|--help)
      echo "Uso: $0 [--mode host|docker] [--tdl-profile none|ntn-tdl-d] [--noise-std f] [--iters N] [--csv path]"
      exit 0
      ;;
    *)
      if [[ -z "${OUT_CSV}" ]]; then
        OUT_CSV="$1"
        shift
      else
        echo "ERRO: argumento desconhecido '$1'" >&2
        exit 2
      fi
      ;;
  esac
done

mkdir -p "${PROJECT_ROOT}/logs"

if [[ "${MODE}" == "host" ]]; then
  TDL_PROFILE="${TDL_PROFILE:-none}"
  OUT_CSV="${OUT_CSV:-${PROJECT_ROOT}/logs/bench_cpu_vs_opencl.csv}"
  BUILD_DIR="${PROJECT_ROOT}/build/channel_engine_cpp"
  JOBS="${JOBS:-$(nproc)}"

  cmake -S "${PROJECT_ROOT}/channel_engine_cpp" -B "${BUILD_DIR}" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DENABLE_OPENCL=ON -DENABLE_NATIVE_ARCH=ON -DBUILD_TESTING=ON
  cmake --build "${BUILD_DIR}" -j "${JOBS}"
  ctest --test-dir "${BUILD_DIR}" --output-on-failure

  "${BUILD_DIR}/bench_channel_engine" \
    --csv "${OUT_CSV}" --noise-std "${NOISE_STD}" --tdl-profile "${TDL_PROFILE}" "${ITERS_ARG[@]}"
  exit 0
fi

if [[ "${MODE}" != "docker" ]]; then
  echo "ERRO: --mode inválido '${MODE}' (use host ou docker)" >&2
  exit 2
fi

# Modo Docker rootless (prefixo ntn-*, sem sudo, com GPU NVIDIA via --gpus all)
TDL_PROFILE="${TDL_PROFILE:-ntn-tdl-d}"
OUT_CSV="${OUT_CSV:-${PROJECT_ROOT}/logs/bench_cpu_vs_opencl_docker.csv}"
CHANNEL_IMAGE="${NTN_CHANNEL_IMAGE:-ntn-channel:latest}"
JOBS="${JOBS:-$(nproc)}"

if ! docker info >/dev/null 2>&1; then
  echo "ERRO: daemon Docker inacessível." >&2
  exit 1
fi

if ! docker image inspect "${CHANNEL_IMAGE}" >/dev/null 2>&1; then
  echo "=== [Docker] Construindo imagem ${CHANNEL_IMAGE} ==="
  docker build --network="${DOCKER_BUILD_NET:-default}" -t "${CHANNEL_IMAGE}" -f "${PROJECT_ROOT}/docker/Dockerfile.channel" "${PROJECT_ROOT}/docker"
fi

# Resolve caminho de saída dentro de /workspace quando relativo ou sob PROJECT_ROOT
ABS_OUT_CSV="$(python3 -c "import os, sys; print(os.path.abspath(sys.argv[1]))" "${OUT_CSV}")"
if [[ "${ABS_OUT_CSV}" != "${PROJECT_ROOT}"/* ]]; then
  echo "ERRO: em --mode docker, --csv deve estar dentro do workspace (${PROJECT_ROOT})." >&2
  exit 2
fi
CTR_CSV="/workspace/${ABS_OUT_CSV#"${PROJECT_ROOT}/"}"

CPU_ARGS=()
if [[ -n "${NTN_CH_CPUS:-}" ]]; then
  CPU_ARGS=(--cpuset-cpus="${NTN_CH_CPUS}")
fi

# Garante permissão de escrita em logs/ sob Docker userns-remap
mkdir -p "${PROJECT_ROOT}/logs"
chmod 0777 "${PROJECT_ROOT}/logs" 2>/dev/null || true

docker rm -f ntn-bench >/dev/null 2>&1 || true

echo "=== [Docker Bench 2b] Compilando e testando channel_engine_cpp em ${CHANNEL_IMAGE} (GPU + AVX-512) ==="
docker run --rm --name ntn-bench \
  "${CPU_ARGS[@]}" \
  --gpus all \
  -e NVIDIA_VISIBLE_DEVICES=all \
  -e NVIDIA_DRIVER_CAPABILITIES=compute,utility \
  -v "${PROJECT_ROOT}:/workspace" \
  -v ntn-build:/workspace/build \
  "${CHANNEL_IMAGE}" \
  bash -euo pipefail -c "
    echo '--- CPU ---'
    lscpu | grep -E 'Model name|CPU\(s\)|AVX512|avx512' | head -n 5 || true
    echo '--- OpenCL (clinfo -l) ---'
    clinfo -l
    echo '--- CMake + Ninja (-DENABLE_OPENCL=ON -DENABLE_NATIVE_ARCH=ON) ---'
    cmake -S /workspace/channel_engine_cpp -B /workspace/build/channel_engine_cpp_docker -G Ninja \
      -DCMAKE_BUILD_TYPE=Release -DENABLE_OPENCL=ON -DENABLE_NATIVE_ARCH=ON -DBUILD_TESTING=ON
    cmake --build /workspace/build/channel_engine_cpp_docker -j ${JOBS}
    echo '--- CTest ---'
    ctest --test-dir /workspace/build/channel_engine_cpp_docker --output-on-failure
    echo '--- Benchmark (tdl=${TDL_PROFILE}, noise_std=${NOISE_STD}) ---'
    /workspace/build/channel_engine_cpp_docker/bench_channel_engine \
      --csv '${CTR_CSV}' --noise-std '${NOISE_STD}' --tdl-profile '${TDL_PROFILE}' ${ITERS_ARG[*]:-}
  "
