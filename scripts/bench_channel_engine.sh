#!/usr/bin/env bash
set -euo pipefail

# Benchmark isolado CPU (-O3 -march=native / AVX2) vs. OpenCL 3.0 (Intel Arc Unified Memory)
# fora do lockstep ZMQ/realtime-pace, exercitando Farrow cúbico + Doppler + FSPL + AWGN.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${PROJECT_ROOT}/build/channel_engine_cpp"
OUT_CSV="${1:-${PROJECT_ROOT}/logs/bench_cpu_vs_opencl.csv}"

cmake -S "${PROJECT_ROOT}/channel_engine_cpp" -B "${BUILD_DIR}" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DENABLE_OPENCL=ON -DENABLE_NATIVE_ARCH=ON -DBUILD_TESTING=ON
cmake --build "${BUILD_DIR}" -j 8
ctest --test-dir "${BUILD_DIR}" --output-on-failure

"${BUILD_DIR}/bench_channel_engine" --csv "${OUT_CSV}" --noise-std 0.005
