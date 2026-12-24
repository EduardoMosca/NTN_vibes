#!/usr/bin/env bash
set -euo pipefail

# Bootstrap do testbed 5G NR NTN em uma nova máquina Linux após `git clone`.
# Uso:
#   ./scripts/bootstrap.sh                # Inicializa submodules + verifica deps + compila channel_engine_cpp
#   sudo ./scripts/bootstrap.sh --images  # Também constrói imagens Podman (open5gs, ran-ubuntu24, ns3-ubuntu24)
#   sudo ./scripts/bootstrap.sh --all     # Tudo acima + compila OCUDU gNB e OAI UE dentro do container

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
MODE="${1:-base}"
JOBS="${JOBS:-$(nproc)}"

echo "=== [1/4] Verificando ferramentas no host ==="
for tool in git cmake ninja g++ python3 podman podman-compose; do
  if command -v "${tool}" >/dev/null 2>&1; then
    echo "  [OK] ${tool}"
  else
    echo "  [MISSING] ${tool} (instale antes de rodar os containers/builds)"
  fi
done
if [[ -f /usr/include/CL/cl.h ]]; then
  echo "  [OK] opencl-headers (aceleração GPU Intel Arc/OpenCL habilitada)"
else
  echo "  [WARN] opencl-headers ausente (channel_engine_cpp compilará em modo CPU)"
fi

echo "=== [2/4] Inicializando Git submodules (ocudu + openairinterface5g) ==="
git -C "${PROJECT_ROOT}" submodule update --init --recursive

echo "=== [3/4] Compilando channel_engine_cpp nativamente no host ==="
cmake -S "${PROJECT_ROOT}/channel_engine_cpp" -B "${PROJECT_ROOT}/build/channel_engine_cpp" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DENABLE_OPENCL=ON -DENABLE_NATIVE_ARCH=ON -DBUILD_TESTING=ON
cmake --build "${PROJECT_ROOT}/build/channel_engine_cpp" -j "${JOBS}"
ctest --test-dir "${PROJECT_ROOT}/build/channel_engine_cpp" --output-on-failure

if [[ "${MODE}" == "base" ]]; then
  echo ""
  echo "Bootstrap base concluído!"
  echo "Para construir as imagens Podman e compilar OCUDU gNB + OAI UE (demorado):"
  echo "  sudo ./scripts/bootstrap.sh --all"
  exit 0
fi

if [[ "${MODE}" != "--images" && "${MODE}" != "--all" ]]; then
  echo "Uso: $0 [--images|--all]"
  exit 2
fi

if [[ "$(id -u)" -ne 0 ]]; then
  echo "ERRO: Execute com sudo para construir imagens Podman rootful: sudo $0 ${MODE}"
  exit 1
fi

echo "=== [4/4] Construindo imagens Podman rootful (--network=host) ==="
mkdir -p "${PROJECT_ROOT}/build" /tmp/ntn5g && chmod 0777 /tmp/ntn5g

podman build --network=host \
  -t localhost/ntn5g-open5gs:latest \
  --target open5gs \
  --build-arg OS_VERSION=22.04 \
  --build-arg OPEN5GS_VERSION=v2.8.0 \
  "${PROJECT_ROOT}/ocudu/docker/open5gs"

podman build --network=host \
  -t localhost/ntn5g-ran-ubuntu24:latest \
  -f "${PROJECT_ROOT}/ran/Dockerfile.ubuntu24" \
  "${PROJECT_ROOT}/ran"
podman save -o "${PROJECT_ROOT}/build/ntn5g-ran-ubuntu24.tar" localhost/ntn5g-ran-ubuntu24:latest

podman build --network=host \
  -t localhost/ntn5g-ns3-ubuntu24:latest \
  -f "${PROJECT_ROOT}/orbital_hypatia_ns3/Dockerfile.ns3" \
  "${PROJECT_ROOT}/orbital_hypatia_ns3"
podman save -o "${PROJECT_ROOT}/build/ntn5g-ns3-ubuntu24.tar" localhost/ntn5g-ns3-ubuntu24:latest

if [[ "${MODE}" == "--all" ]]; then
  echo "=== Compilando OCUDU gNB e OAI 5G NR UE no container Ubuntu 24.04 ==="
  podman run --rm --network=host \
    -v "${PROJECT_ROOT}:/workspace" \
    localhost/ntn5g-ran-ubuntu24:latest \
    bash -c "JOBS=${JOBS} /workspace/scripts/build_ran_in_podman.sh all"
fi

echo "=== Bootstrap completo! ==="
