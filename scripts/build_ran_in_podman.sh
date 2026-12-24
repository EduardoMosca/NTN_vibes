#!/usr/bin/env bash
set -euo pipefail

# Script de build do Marco 1 (executado dentro do container Ubuntu 24.04):
#  1) OCUDU gNB out-of-tree em /workspace/build/ocudu (sem modificar /workspace/ocudu)
#  2) OAI 5G NR UE (nr-uesoftmodem + oai_zmqdevif)

WORKSPACE="${WORKSPACE:-/workspace}"
JOBS="${JOBS:-$(nproc)}"
TARGET="${1:-all}"

build_ocudu() {
  echo "=== [OCUDU] Configurando CMake (CPU/SIMD, ZeroMQ ON, CUDA OFF, MARCH=native) ==="
  cmake -S "${WORKSPACE}/ocudu" -B "${WORKSPACE}/build/ocudu" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DENABLE_ZEROMQ=ON \
    -DENABLE_FFTW=ON \
    -DENABLE_UHD=OFF \
    -DENABLE_SIDEKIQ=OFF \
    -DENABLE_DPDK=OFF \
    -DENABLE_CUDA=OFF \
    -DENABLE_EXPORT=ON \
    -DENABLE_WERROR=OFF \
    -DBUILD_TESTING=OFF \
    -DMARCH=native

  echo "=== [OCUDU] Compilando target gnb (-j ${JOBS}) ==="
  cmake --build "${WORKSPACE}/build/ocudu" -j "${JOBS}" --target gnb
  ls -lh "${WORKSPACE}/build/ocudu/apps/gnb/gnb"
}

build_oai_ue() {
  echo "=== [OAI UE] Compilando nr-uesoftmodem + oai_zmqdevif (-j ${JOBS}) ==="
  export PATH="/opt/asn1c/bin:${PATH}"
  cd "${WORKSPACE}/openairinterface5g/cmake_targets"
  ./build_oai --nrUE -w ZMQ --ninja --build-tool-opt "-j${JOBS}"
  ls -lh "${WORKSPACE}/openairinterface5g/cmake_targets/ran_build/build/nr-uesoftmodem"
  ls -lh "${WORKSPACE}/openairinterface5g/cmake_targets/ran_build/build/liboai_zmqdevif.so"
}

case "${TARGET}" in
  ocudu) build_ocudu ;;
  oai)   build_oai_ue ;;
  all)   build_ocudu && build_oai_ue ;;
  *)     echo "Uso: $0 [ocudu|oai|all]"; exit 1 ;;
esac
