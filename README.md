# Testbed 5G NR NTN (LEO) — OCUDU gNB + OAI UE + OpenCL 3.0 + `ns-3.43` ISL

Testbed real 5G SA NTN (3GPP Release 17) com payload regenerativo a bordo de satélites LEO:
- **Satélites (OCUDU gNB `26.12.0`):** banda `n256`, `5 MHz`, SCS `15 kHz`, `7.68 Msps`, `prach_config_index: 27`, `tx_gain: -12`, `ta_common: 0`, SIB19 dinâmico via WebSocket `:8001` (submódulo `ocudu/` mantido **intocado**).
- **UE Terrestre (OAI `2026.w51`):** `nr-uesoftmodem` com `oai_zmqdevif` e `position0` GNSS.
- **Core 5G (Open5GS `v2.8.0`):** container Podman rootful (`configs/open5gs/compose.yml`).
- **Motor de Canal Próprio (`channel_engine_cpp/`):** C++20 + ZeroMQ `ipc://` (sem `blocks.throttle`), Farrow cúbico 4-taps + Doppler contínuo + FSPL + AWGN, acelerado em **OpenCL 3.0 (*Unified Memory*)**.
- **Backhaul ISL Dinâmico (`orbital_hypatia_ns3/`):** `ns-3.43` (`RealtimeSimulatorImpl` + `TapBridge`) ligando `ns-sat-1` (`10.53.10.1/24`) e `ns-sat-2` (`10.53.20.1/24`) ao Open5GS (`10.53.1.2/24`).

Consulte [AGENTS.md](AGENTS.md), [ARCHITECTURE.md](ARCHITECTURE.md) e [docs/RESULTS_M1_M4.md](docs/RESULTS_M1_M4.md).

---

## Status dos Marcos

| Marco | Cenário | Status | Resultado Principal |
| :--- | :--- | :---: | :--- |
| **M1** | Terrestre SA | Validado | Attach 2 s, ping 10/10 (0% perda, RTT `11.97 ms`), iPerf3 `25.7 / 10.9 Mbps` |
| **M2** | LEO Estático + `channel_engine_cpp` | Validado | Attach 2 s, ping 10/10 (0% perda, RTT `17.24 ms`), `sample_slip=0` |
| **M3A** | LEO Dinâmico + OpenCL 3.0 (sem ISL) | Validado | Attach 4 s, ping 45/45 (0% perda, RTT `96.24 ms`), 10/10 SIB19, `sample_slip=0` |
| **M3B** | LEO Dinâmico + `ns-3.43` 3-hop ISL | Validado | Attach 4 s, ping 45/45 (0% perda, RTT `137.83 ms`), 10/10 SIB19, `sample_slip=0` |
| **M4** | Dual-Sat (`ns-sat-1` + `ns-sat-2` + XnAP via ISL) | Validado | Attach 4 s, ping 60/60 (0% perda, RTT `143.76 ms`), 13/13 SIB19 em ambos, `w=(0.62,0.38)→(0.48,0.52)`, `sample_slip=0` |
| **M5** | Handover XnAP Real (`Event A3`, `PCI=1 → PCI=2`) | Em andamento | Configs `gnb_ntn_leo_m5_sat{1,2}.yml` com `ssb_duration: 5` e `--ho-gain-profile` prontos; 1ª captura salva em `logs/m5_handover_telemetry.csv` (`286/500`, `42.8%` perda — falta analisar/ajustar transição) |

---

## Como Clonar e Continuar em Outro Computador

Os repositórios upstream (`ocudu` e `openairinterface5g`) estão registrados como **Git Submodules** nos commits exatos validados:
- `ocudu` @ `dd68007f3d64724f309324204a9af678ee688b03`
- `openairinterface5g` @ `c5d3ed26ded26cf8ac46e47dc6d9afc807c6dc93` (`2026.w51`)

Artefatos de build (`build/`, imagens `.tar` > 100 MB, binários compilados e sockets `.ipc`) ficam fora do Git (limite do GitHub) e são reconstruídos de forma determinística pelo script abaixo:

```bash
# 1. Clone trazendo o projeto + submódulos exatamente nos commits validados
git clone --recurse-submodules git@github.com:EduardoMosca/NTN_vibes.git
cd NTN_vibes

# 2. Compila channel_engine_cpp nativamente no host (OpenCL auto-detectado) e roda testes
./scripts/bootstrap.sh

# 3. Constrói imagens Podman (Open5GS, Ubuntu 24.04 RAN, ns-3.43) + compila OCUDU e OAI UE
sudo ./scripts/bootstrap.sh --all
```

> Se você clonou sem `--recurse-submodules`, o `./scripts/bootstrap.sh` executa `git submodule update --init --recursive` automaticamente.

### Pré-requisitos do Host
- Linux com `git`, `cmake`, `ninja`, `g++`, `zeromq`/`cppzmq`, `gtest`, `python3` (`pyzmq`, `numpy`, `websockets`, `matplotlib`, `pyyaml`), `podman`, `podman-compose`, `iproute2`, `tcpdump`.
- Opcional (GPU offload): `opencl-headers`, `ocl-icd`, `intel-compute-runtime` (ou driver OpenCL 3.0 compatível).

---

## Executando Validações, Benchmark e Gráficos

```bash
# Marcos
sudo ./scripts/validate_m1.sh
sudo ./scripts/validate_m2.sh
sudo ./scripts/validate_m3a.sh opencl
sudo ./scripts/test_m3b_tapbridge.sh
sudo ./scripts/validate_m3.sh opencl
sudo ./scripts/validate_m4.sh opencl
sudo ./scripts/validate_m5_handover.sh opencl

# Benchmark sintético CPU (-O3 -march=native) vs. OpenCL 3.0
./scripts/bench_channel_engine.sh logs/bench_cpu_vs_opencl.csv

# Regenerar as 4 figuras IEEE (PNG 300 DPI + PDF vetorial em docs/figures/)
python3 scripts/plot_results.py
```

---

## Estrutura do Repositório

- `channel_engine_cpp/` — Motor de canal C++20/OpenCL 3.0 (`static`, `leo`, `multi-leo`, `--ho-gain-profile`), testes GTest e benchmark.
- `configs/ocudu/` — Configurações gNB para M1–M5.
- `configs/oai/` — Configurações `nr-uesoftmodem` (`oai_zmqdevif` + `position0` GNSS).
- `configs/open5gs/` — `compose.yml` (reusa `ocudu/docker/open5gs`) e `subscriber_db.csv`.
- `orbital_hypatia_ns3/` — Publicador `ntn.telemetry.v1`, `Dockerfile.ns3` e `ns3_leo_isl_bridge.cc`.
- `ran/` — `Dockerfile.ubuntu24` e `sib19_updater.py` (WebSocket `:8001`).
- `scripts/` — Bootstrap, `setup_netns.sh`, validações M1–M5, benchmark e gráficos.
- `docs/` — [RESULTS_M1_M4.md](docs/RESULTS_M1_M4.md) e figuras em `docs/figures/`.
- `logs/` — CSVs consolidados e logs de `ping` dos Marcos M3A–M5.
