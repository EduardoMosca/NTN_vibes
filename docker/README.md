# Camada Docker Rootless (`ntn-*`) — Servidor Linux + NVIDIA (`galactus`)

Execução 100% sem `sudo` usando apenas o grupo `docker` e runtime NVIDIA (`--gpus all`), mantendo o modo Podman/netns do notebook intacto e isolando todos os recursos com prefixo `ntn-` (sem interferir em containers de outros usuários como `labvpn`, `llm-runtime` ou `batfish`).

## 1. Inventário de Imagens (`ntn-*`)

| Imagem | Origem | Reuso vs. Build |
| :--- | :--- | :--- |
| `ntn-channel:latest` | `docker/Dockerfile.channel` | **Construída** (~30 s): Ubuntu 24.04 + C++20/CMake/Ninja/ZMQ/GTest + `opencl-headers`/`ocl-icd-opencl-dev`/`clinfo` + `/etc/OpenCL/vendors/nvidia.icd` + Python 3 (`pyzmq`, `websockets`, `numpy`, `yaml`, `matplotlib`). |
| `ntn-ns3:latest` | `build/ntn5g-ns3-ubuntu24.tar` ou `orbital_hypatia_ns3/Dockerfile.ns3` | **Reutiliza** `build/ntn5g-ns3-ubuntu24.tar` se presente (retag automático); caso contrário constrói `ns-3.43` (~2 min). |
| `ntn-ran:latest` | `build/ntn5g-ran-ubuntu24.tar` ou `ran/Dockerfile.ubuntu24` | **Reutiliza** `build/ntn5g-ran-ubuntu24.tar` se presente (retag automático); caso contrário constrói Ubuntu 24.04 RAN. **Importante:** recompile OCUDU e OAI UE no servidor com `./scripts/setup_docker_net.sh build-ran` para instruções nativas EPYC AVX-512 (`-DMARCH=native`). |
| `ntn-open5gs:latest` | `ocudu/docker/open5gs` (somente leitura) | **Reutiliza** se `ntn-open5gs:latest` ou `localhost/ntn5g-open5gs:latest` já existir; caso contrário constrói de `ocudu/docker/open5gs` (`v2.8.0`). |

## 2. Topologia L2 VXLAN + `ns-3.43 TapBridge` (sem `ip netns` no host)

- **Redes Docker (`--internal`):**
  - `ntn-underlay` (`172.30.0.0/24`): transporte UDP/VXLAN (`ntn-ns3=.2`, `ntn-open5gs=.10`, `ntn-sat1=.11`, `ntn-sat2=.12`, `ntn-sat3=.13`).
  - `ntn-mgmt` (`10.99.0.0/24`): WebSocket SIB19/HO fora do `ns-3` (`ntn-channel=.2`, `ntn-sat1=.11`, `ntn-sat2=.12`, `ntn-sat3=.13`).
- **Túneis L2 VXLAN (MTU 1450, offload desabilitado, `--cap-add=NET_ADMIN`, `/dev/net/tun`):**
  - `VNI 100`: `ntn-open5gs` (`vxlan-gw = 10.53.1.2/24`) ↔ `ntn-ns3` (`br-gw-1` ↔ `tap-gw-1`, `GwNode 10.53.1.254`).
  - `VNI 101..103`: `ntn-sat{1..3}` (`vxlan-sat{1..3} = 10.53.{10,20,30}.1/24`) ↔ `ntn-ns3` (`br-sat-{1..3}` ↔ `tap-sat-{1..3}`, `SatNode[0..2] 10.53.{10,20,30}.254`).
- **`ntn-oaiue`:** executa em namespace isolado (`--network none`, `--cap-add=NET_ADMIN`, `/dev/net/tun`) trocando amostras I/Q via `/tmp/ntn5g/*.ipc` e enviando `ping -I oaitun_ue1 10.53.1.2` internamente (sem tocar em rotas/`sysctl` do host).
- **Volume/bind compartilhado:** `/tmp/ntn5g:/tmp/ntn5g` montado em `ntn-ns3`, `ntn-sat1..N`, `ntn-oaiue`, `ntn-channel` e host.

## 3. Pinning de CPU e `rtprio` Opcionais

Por padrão todos os containers usam os cores disponíveis livremente e sem `SCHED_FIFO` obrigatório:

```bash
# Exemplo opcional de pinning em 2x EPYC 9354 (128 threads) e RTPRIO:
NTN_ENABLE_RTPRIO=1 \
NTN_CH_CPUS="0-3" NTN_UE_CPUS="4-7" \
NTN_SAT1_CPUS="8-11" NTN_SAT2_CPUS="12-15" NTN_SAT3_CPUS="16-19" \
NTN_NS3_CPUS="20-21" \
./scripts/validate_m6_constellation.sh --mode docker opencl
```

## 4. Passo a Passo de Validação no `galactus` (sem `sudo`)

```bash
# 0) Preparar imagens ntn-* (reutiliza tars em build/ quando presentes)
./scripts/setup_docker_net.sh build-images

# 1) Etapa 2(a): Smoke test ntn-underlay + VXLAN + ns-3.43 TapBridge 3-sat + OpenCL clinfo -l
./scripts/setup_docker_net.sh smoke

# 2) Etapa 2(b): ctest + benchmark CPU (EPYC 9354 AVX-512) vs OpenCL 3.0 (RTX PRO 6000 Blackwell)
./scripts/bench_channel_engine.sh --mode docker --tdl-profile ntn-tdl-d --csv logs/bench_cpu_vs_opencl_galactus.csv

# 3) (Opcional, antes de rodar o M6) Compilar OCUDU + OAI UE nativamente no servidor (EPYC AVX-512)
./scripts/setup_docker_net.sh build-ran

# 4) Validação Marco 6 completo (PCI=1 -> PCI=2 -> PCI=3) em modo Docker rootless
./scripts/validate_m6_constellation.sh --mode docker opencl

# Limpeza segura (remove exclusivamente recursos ntn-*)
./scripts/setup_docker_net.sh down
```
