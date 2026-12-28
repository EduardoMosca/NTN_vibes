# Migração do Testbed 5G NR NTN para Servidor Linux + GPU NVIDIA

Guia direto para subir os Marcos **M1–M6** (incluindo constelação 3-satélite LEO `PCI=1 -> PCI=2 -> PCI=3`, `ns-3.43` ISL multi-hop e `channel_engine_cpp` com `NTN-TDL-D` + OpenCL) em um servidor Linux com mais núcleos de CPU e GPU NVIDIA.

> **Restrição preservada:** `ocudu/` e `openairinterface5g/` permanecem **intocados** (`git status --short` vazio). O offload GPU permanece exclusivamente em `channel_engine_cpp/`.

---

## 1. Dependências do Host

### Ubuntu / Debian
```bash
sudo apt-get update && sudo apt-get install -y --no-install-recommends \
  git cmake ninja-build g++ pkg-config \
  libzmq3-dev libgtest-dev \
  python3 python3-yaml python3-numpy python3-matplotlib python3-zmq python3-websockets \
  podman podman-compose iproute2 iputils-ping tcpdump \
  opencl-headers ocl-icd-opencl-dev clinfo
```
- **Driver NVIDIA OpenCL:** garanta o driver proprietário NVIDIA instalado (`nvidia-opencl-icd` / CUDA Toolkit), expondo o ICD em `/etc/OpenCL/vendors/nvidia.icd`.

### Arch Linux (caso aplicável)
```bash
sudo pacman -S --needed git cmake ninja gcc pkgconf zeromq gtest \
  python python-yaml python-numpy python-matplotlib python-pyzmq python-websockets \
  podman podman-compose iproute2 iputils tcpdump \
  opencl-headers ocl-icd clinfo opencl-nvidia
```

### Verificação rápida da GPU OpenCL
```bash
clinfo | grep -E "Platform Name|Device Name|Device Type|Device Version"
```
Deve listar a GPU NVIDIA como `CL_DEVICE_TYPE_GPU` (ex.: `NVIDIA CUDA` / `OpenCL 3.0`). O `OpenCLLeoDsp` seleciona automaticamente a primeira GPU OpenCL disponível e executa `channel_engine_cpp/kernels/ntn_channel.cl` (OpenCL padrão, sem extensões exclusivas da Intel).

---

## 2. Transferência do Repositório e Imagens Podman

### Opção A — Reutilizar imagens pré-construídas (mais rápido)
1. Copie o repositório e os tars de imagem (`build/ntn5g-ran-ubuntu24.tar` ~1.4 GB e `build/ntn5g-ns3-ubuntu24.tar` ~677 MB) para o servidor:
   ```bash
   git clone --recurse-submodules git@github.com:EduardoMosca/NTN_vibes.git ntn-5g-research
   cd ntn-5g-research
   # Do notebook, copie as imagens já prontas:
   # rsync -avP build/ntn5g-ran-ubuntu24.tar build/ntn5g-ns3-ubuntu24.tar <user>@<server>:/caminho/ntn-5g-research/build/
   ```
2. Carregue as imagens no Podman **rootful**:
   ```bash
   sudo podman load -i build/ntn5g-ran-ubuntu24.tar
   sudo podman load -i build/ntn5g-ns3-ubuntu24.tar
   ```
3. Suba/construa a imagem do Open5GS (uma única vez):
   ```bash
   sudo PODMAN_COMPOSE_PROVIDER=podman-compose podman compose \
     -f configs/open5gs/compose.yml up -d --build 5gc
   ```

> **Atenção à microarquitetura de CPU:** se os binários em `build/ocudu/` e `openairinterface5g/cmake_targets/ran_build/build/` tiverem sido copiados do notebook (compilados com `-DMARCH=native`), recompile-os no servidor para evitar `SIGILL` e aproveitar instruções AVX2/AVX-512 nativas:
> ```bash
> sudo podman run --rm --network=host -v "$PWD:/workspace" \
>   localhost/ntn5g-ran-ubuntu24:latest \
>   bash -c "JOBS=$(nproc) /workspace/scripts/build_ran_in_podman.sh all"
> ```

### Opção B — Rebuild completo via Dockerfiles / Bootstrap
```bash
git clone --recurse-submodules git@github.com:EduardoMosca/NTN_vibes.git ntn-5g-research
cd ntn-5g-research
sudo ./scripts/bootstrap.sh --all
```
Isso reconstrói `localhost/ntn5g-open5gs:latest`, `localhost/ntn5g-ran-ubuntu24:latest` ([`ran/Dockerfile.ubuntu24`](../ran/Dockerfile.ubuntu24)), `localhost/ntn5g-ns3-ubuntu24:latest` ([`orbital_hypatia_ns3/Dockerfile.ns3`](../orbital_hypatia_ns3/Dockerfile.ns3)), compila `channel_engine_cpp` nativamente e executa `scripts/build_ran_in_podman.sh all`.

---

## 3. Compilação Nativa de `channel_engine_cpp` e Benchmark NVIDIA

No **host** do servidor (fora do container):
```bash
cmake -S channel_engine_cpp -B build/channel_engine_cpp -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DENABLE_OPENCL=ON -DENABLE_NATIVE_ARCH=ON -DBUILD_TESTING=ON
cmake --build build/channel_engine_cpp -j "$(nproc)"
ctest --test-dir build/channel_engine_cpp --output-on-failure
```
Deve exibir `100% tests passed out of 4` (`FixedDelayLineTest`, `DynamicLeoDspTest`, `DualSatMixerTest`, `NtnLinkBudgetTest`).

Para medir throughput (Msps) e latência (µs/bloco) CPU vs. OpenCL 3.0 na GPU NVIDIA:
```bash
./scripts/bench_channel_engine.sh logs/bench_cpu_vs_opencl_nvidia.csv
```

> **Nota sobre `/dev/dri` em scripts M5/M6:** o OpenCL do `channel_engine_cpp` roda nativamente no host (não dentro do container do UE), então apenas o driver OpenCL do host precisa enxergar a GPU NVIDIA.

---

## 4. Sequência de Validação Rápida

Antes de rodar, garanta `/tmp/ntn5g` gravável (`sudo mkdir -p /tmp/ntn5g && sudo chmod 0777 /tmp/ntn5g`).

1. **Sanity check Marco 5 (2 satélites, `PCI=1 -> PCI=2`, `NTN-TDL-D` rural):**
   ```bash
   sudo ./scripts/validate_m5_handover.sh opencl
   ```
   Critérios esperados:
   - Attach `oaitun_ue1 = 10.45.1.2`;
   - `sample_slip=0` e `eff_msps ≈ 7.68`;
   - `0 RRC re-establishment`, `HIT ≈ 750–850 ms`, `CQI < 15` (adaptação de enlace real);
   - CSV salvo em `logs/m5_handover_telemetry.csv`.

2. **Validação Marco 6 (3 satélites em cadeia, `PCI=1 -> PCI=2 -> PCI=3`, `ns-3.43` ISL multi-hop):**
   ```bash
   sudo ./scripts/validate_m6_constellation.sh opencl
   ```
   Critérios esperados:
   - AMF registra `Number of gNBs is now 3` (`10.53.10.1`, `10.53.20.1`, `10.53.30.1`);
   - `eff_msps ≈ 7.68` estável (sem saturação de CPU) e `sample_slip=0`;
   - Dois handovers XnAP sequenciais limpos (`PCI=1 -> PCI=2 -> PCI=3`), `0 RRC re-establishment`, IP `10.45.1.2` preservado;
   - CSV consolidado salvo em `logs/m6_constellation_telemetry.csv`.

### Overrides úteis por variável de ambiente (opcional)
```bash
sudo SNR_ZENITH_DB=14.5 NTN_PROFILE=rural TDL_PROFILE=ntn-tdl-d \
  TA_MARGIN_US=1.0 HO_RAMP_S=0.25 ./scripts/validate_m6_constellation.sh opencl
```
