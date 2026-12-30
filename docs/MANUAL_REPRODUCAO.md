# Manual de Reprodução — Testbed 5G NR NTN LEO (`M1–M10` + Elevação `10°–90°`)

Este guia descreve passo a passo como clonar, compilar, executar cada marco experimental e diagnosticar os problemas conhecidos do testbed **sem modificar** os submódulos upstream `ocudu/` e `openairinterface5g/`.

---

## 1. Pré-requisitos

### Modo Servidor Docker (sem `sudo`, prefixo exclusivo `ntn-*`)
- Linux x86_64 com **Docker** acessível ao usuário (grupo `docker`), `/dev/net/tun` legível/gravável (`crw-rw-rw-`).
- **GPU NVIDIA** (opcional, recomendado para M6–M10) com `nvidia-container-toolkit` e ICD OpenCL (`/etc/OpenCL/vendors/nvidia.icd`).
- `git`, `python3` (`>= 3.10`), `bash`.
- Segurança em servidores compartilhados: todos os scripts Docker criam e removem **exclusivamente** containers e redes com prefixo `ntn-*`.

### Modo Local / Notebook (build nativo do canal + Podman rootful)
- Linux com `git`, `cmake`, `ninja`, `g++`, `libzmq3-dev`/`cppzmq`, `gtest`, `python3` (`numpy`, `pyzmq`, `websockets`, `pyyaml`, `matplotlib`, `sgp4`), `podman`, `podman-compose`, `iproute2`, `tcpdump`.
- Para aceleração GPU Intel Arc: `opencl-headers`, `ocl-icd`, `intel-compute-runtime` (NEO `>= 26.44`).

---

## 2. Clone e Submódulos

```bash
git clone --recurse-submodules git@github.com:EduardoMosca/NTN_vibes.git
cd NTN_vibes
```

Submódulos fixados exatamente nos commits validados:
- `ocudu` @ `dd68007f3d64724f309324204a9af678ee688b03` (`26.12.0`)
- `openairinterface5g` @ `c5d3ed26ded26cf8ac46e47dc6d9afc807c6dc93` (`2026.w51`)

Caso tenha clonado sem `--recurse-submodules`:
```bash
git submodule update --init --recursive
```

---

## 3. Build do `channel_engine_cpp` e Testes Unitários

### Build Nativo (Host Linux, CPU/OpenCL auto-detectado)
```bash
cmake -S channel_engine_cpp -B build/channel_engine_cpp -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DENABLE_OPENCL=ON -DBUILD_TESTING=ON
cmake --build build/channel_engine_cpp -j "$(nproc)"
ctest --test-dir build/channel_engine_cpp --output-on-failure
```
Saída esperada: **`6/6` testes CTest aprovados** (`FixedDelayLineTest`, `DynamicLeoDspTest`, `DualSatMixerTest`, `NtnLinkBudgetTest`, `MultiUe3dTest`, `Tr38811ProfilesTest`).

Testes Python (constelação wideband `n256`, gatilhos `A3/T1/D1`, extrator M10 e varredura `10°–90°`):
```bash
python3 -m unittest discover -s tests -v
```
Saída esperada: **`21/21` testes aprovados** (ou `pytest tests/ -v` se `pytest` estiver instalado).

### Build das Imagens e RAN no Servidor Docker (`ntn-*`)
```bash
# 1. Constrói ntn-channel, ntn-ns3, ntn-ran e ntn-open5gs
./scripts/setup_docker_net.sh build-images

# 2. Compila OCUDU gNB e OAI UE em volumes nomeados (ntn-build, ntn-oai-ran-build)
./scripts/setup_docker_net.sh build-ran

# 3. Smoke test de conectividade multi-hop VXLAN + TapBridge + OpenCL
./scripts/setup_docker_net.sh up
./scripts/setup_docker_net.sh smoke
./scripts/setup_docker_net.sh down
```

### Build Local (Notebook Podman rootful)
```bash
./scripts/bootstrap.sh          # compila apenas channel_engine_cpp + testes
sudo ./scripts/bootstrap.sh --all  # imagens Podman + OCUDU + OAI UE + ns-3.43
```

---

## 4. Execução dos Experimentos (`M1–M10` e Varredura `10°–90°`)

### Marcos M1–M5 (Modo Podman / Host)
```bash
sudo ./scripts/validate_m1.sh
sudo ./scripts/validate_m2.sh
sudo ./scripts/validate_m3a.sh opencl
sudo ./scripts/test_m3b_tapbridge.sh
sudo ./scripts/validate_m3.sh opencl
sudo ./scripts/validate_m4.sh opencl
sudo ./scripts/validate_m5_handover.sh opencl
```

### Marcos M6–M10 (Modo Docker rootless `ntn-*`)
```bash
# M6 — Cadeia 3-satélite (PCI=1 -> 2 -> 3)
./scripts/validate_m6_constellation.sh --mode docker opencl

# M7 — Constelação paramétrica N=5 (Walker-Delta e TLE/SGP4, 2 relays ISL)
./scripts/validate_m7_constellation.sh --mode docker --constellation walker --num-sats 5 opencl
./scripts/validate_m7_constellation.sh --mode docker --constellation tle --tle-file configs/tle/sample_leo_5sat.tle --num-sats 5 opencl

# M8 — Multi-UE 3D geográfico (N=5 x M=3, R=5 km, rampa evento 5 ms)
./scripts/validate_m8_multi_ue.sh --mode docker --constellation walker --num-sats 5 --num-ues 3 opencl

# M9 — Gatilhos NTN CHO-Ready (baseline, a3, t1, d1)
./scripts/validate_m9_cho.sh --mode docker --constellation tle --num-sats 5 --num-ues 3 --ho-mode all opencl

# M10 — Perfis 3GPP TR 38.811 em 5 MHz
./scripts/validate_m10_channel_wideband.sh --mode docker --constellation walker --num-sats 5 --num-ues 1 \
  --channel-profile all --bandwidth-mhz 5 opencl

# M10 — Escalonamento Wideband 5 / 10 / 20 MHz em rural
./scripts/validate_m10_channel_wideband.sh --mode docker --constellation walker --num-sats 5 --num-ues 1 \
  --channel-profile rural --bandwidth-mhz all opencl

# M10-Elev — Varredura de elevação 10°–90° (CQI + DL/UL MCS reais OCUDU MAC)
./scripts/validate_elevation_cqi_mcs.sh --mode docker --channel-profile rural --los-only --elev-step 5 --dwell-s 8 opencl
```

### Benchmark Isolado CPU vs. OpenCL 3.0
```bash
# Local (Intel Arc)
./scripts/bench_channel_engine.sh logs/bench_cpu_vs_opencl.csv

# Docker (NVIDIA RTX PRO 6000 Blackwell)
./scripts/bench_channel_engine.sh --mode docker --tdl-profile ntn-tdl-d logs/bench_cpu_vs_opencl_docker.csv
```

### Geração das Figuras IEEE (`PNG 300 DPI + PDF`)
```bash
python3 scripts/plot_results.py          # fig1..fig6 (fig6 exige CSV M6)
python3 scripts/plot_results_m7_m9.py    # fig7..fig11 (exige logs M7-M9 no galactus)
python3 scripts/plot_results_m10.py      # fig12..fig13 (--strict exige JSONs M10)
python3 scripts/plot_elevation_cqi_mcs.py --input logs/elev_sweep_rural_5mhz.csv --channel-profile rural
```

---

## 5. Estrutura de Diretórios e Logs

```text
NTN_vibes/
├── channel_engine_cpp/        # Motor C++20/OpenCL 3.0, kernels/ntn_channel.cl, tests/, bench/
├── configs/
│   ├── ocudu/                 # YAMLs estáticos de gNB (M1–M6)
│   ├── oai/                   # Configs OAI UE (oaiue_ntn_leo_n256.conf, uecap_ports1.xml)
│   ├── open5gs/               # compose.yml e subscriber_db.csv (001010123456789 -> 10.45.1.2)
│   ├── tle/                   # sample_leo_5sat.tle (M7–M10)
│   └── generated/             # Saída dinâmica de constellation_gen.py e ue_gen.py
├── docker/                    # Dockerfiles e scripts VXLAN (ntn-*)
├── docs/                      # Relatórios RESULTS_*.md, M9_CHO_CAPABILITY_AUDIT.md e figures/
├── logs/                      # CSVs/JSONs consolidados e logs de ping
├── orbital_hypatia_ns3/       # ns3_leo_isl_bridge.cc e leo_telemetry_publisher.py
├── ran/                       # constellation_gen.py, ue_gen.py, sib19_updater.py, ho_trigger.py,
│                              # ntn_ho_controller.py, m9_metrics.py, m10_metrics.py,
│                              # elevation_sweep_publisher.py, elevation_metrics.py
├── scripts/                   # validate_m1..m10, validate_elevation_cqi_mcs.sh, plot_*.py
├── tests/                     # Suíte Python (unittest/pytest)
├── ocudu/                     # Submódulo upstream (SOMENTE LEITURA)
└── openairinterface5g/        # Submódulo upstream (SOMENTE LEITURA)
```

Logs em tempo de execução ficam em `/tmp/ntn5g/` (montado entre containers) e são copiados para `logs/` ao término de cada validação.

---

## 6. Troubleshooting dos Problemas Conhecidos

| Sintoma | Causa Raiz | Solução |
| :--- | :--- | :--- |
| `Error decoding PBCH!` / `pbch not decoded` com SNR alta | `gain_linear > 1.0` sob *shadowing* negativo saturava a FFT de ponto fixo do OAI UE em `--mode leo`. | Já corrigido em `e25c77d` (`gain_linear <= 1.0f` + `noise_scale < 1.0f`). Recompile `channel_engine`. |
| `sib19_updater.py: ambiguous option: --ws` | `argparse` encontra `--ws-url`, `--ws2-url`, `--ws3-url`. | Use sempre `--ws-url` (corrigido em `e25c77d`). |
| `apenas 2/5 gNBs M10 iniciaram` | `sat1..sat3` já conectaram e mudaram o log de `"Waiting for request"` para `"Waiting for data"`. | Já corrigido em `a4f896e` (`grep -qE "Waiting for (request\|data)"`). |
| `PUSCH sinr=infdB` inflando `bler_pct` | Slots vazios ou pós-handover no gNB antigo. | Já filtrado em `ran/m10_metrics.py` (`a4f896e`). |
| `SyntaxError: f-string expression part cannot include a backslash` | Python `< 3.12` no servidor. | Já corrigido em `6df8a94` e evitado em todos os scripts novos. |
| `20 MHz` pára em `1/2 HO` mesmo com GPU em `188–234 µs` | Limite CPU dos softmodems (`OAI UE + 3× OCUDU`) em `20.5–28.5 Msps` (`0.69–0.92×`), causando drift de timers NAS/RRC/SIB19. | Use `10 MHz` (`0.995×`, `2/2 HO`) ou `5 MHz` (`1.00×`) para sessões completas até migração ZMQ → SHM. |
| `git commit` ou `docker build` com erro de permissão em `build/` | Containers com `userns-remap` escrevem em volumes nomeados. | Use `ntn-build` e `ntn-oai-ran-build` (configurados em `setup_docker_net.sh`). |
| Limpar ambiente Docker após interrupção | Containers `ntn-*` residuais segurando portas/IPC. | Execute `./scripts/setup_docker_net.sh down` (nunca toca em containers sem prefixo `ntn-`). |
