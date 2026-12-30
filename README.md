# Testbed 5G NR NTN LEO Regenerativo — OCUDU gNB + OAI UE + OpenCL 3.0 + `ns-3.43` ISL

Testbed real **5G Standalone Non-Terrestrial Network (3GPP Release 17–19)** com *payload* regenerativo a bordo de satélites **LEO** (600 km), executando pilhas 5G de código aberto **sem modificações** nos submódulos upstream (`ocudu/` e `openairinterface5g/`), acopladas a um **motor de canal C++20/OpenCL 3.0** (`channel_engine_cpp/`) e a um **backhaul ISL multi-hop em tempo real** sobre **`ns-3.43` `TapBridge`**.

- **Relatórios técnicos:** [RESULTS_M1_M4.md](docs/RESULTS_M1_M4.md) · [RESULTS_M1_M5.md](docs/RESULTS_M1_M5.md) · [RESULTS_M1_M6.md](docs/RESULTS_M1_M6.md) · [RESULTS_M7_M9.md](docs/RESULTS_M7_M9.md) · [RESULTS_M10.md](docs/RESULTS_M10.md) · [M9_CHO_CAPABILITY_AUDIT.md](docs/M9_CHO_CAPABILITY_AUDIT.md)
- **Guia operacional completo:** [MANUAL_REPRODUCAO.md](docs/MANUAL_REPRODUCAO.md)
- **Contrato de arquitetura:** [ARCHITECTURE.md](ARCHITECTURE.md) · [AGENTS.md](AGENTS.md)

---

## 1. Arquitetura do Testbed

```text
+------------------------------------------------------------------------------+
|                  Orquestração Orbital & Controle (10 Hz / WS)                |
|  constellation_gen.py (Walker/TLE) · ue_gen.py (3D ENU)                      |
|  leo_telemetry_publisher.py / elevation_sweep_publisher.py (ntn.telemetry.v1)|
|  sib19_updater.py (WS :8001) · ntn_ho_controller.py (A3 / T1 / D1)           |
+----------------------+-------------------------------+-----------------------+
                       | ZMQ PUB ipc://                | WebSocket :8001
                       v                               v
+----------------------------------+   +---------------------------------------+
|  channel_engine_cpp (C++20)      |   |  Satélites Regenerativos (ntn-sat1..N)|
|  • Farrow 4-taps + Doppler       |   |  • OCUDU gNB 26.12.0 (CPU/SIMD)       |
|  • TR 38.811 Markov LOS/NLOS     |<=>|  • SIB19 dinâmico + XnAP + NGAP       |
|  • AR(1) SF + TDL-A/C/D          |ZMQ|  • Banda n256 (5/10/20 MHz)           |
|  • OpenCL 3.0 (Intel Arc / RTX)  |IPC+-------------------+-------------------+
|  • Matriz N_sat × M_UE           |                       | N2/N3/XnAP (VXLAN)
+------------------+---------------+                       v
                   | ZMQ IPC                  +--------------------------------+
                   v                          |  ns-3.43 (RealtimeSimulator)   |
+----------------------------------+          |  • TapBridge + rotas ISL 3D    |
|  UEs Terrestres (ntn-oaiue-1..M) |          |  • LOS livre (> R_E + 100 km)  |
|  • OAI 5G NR UE 2026.w51         |          +----------------+---------------+
|  • oai_zmqdevif + GNSS position0 |                           | N2/N3 (GW)
|  • oaitun_ue1 (10.45.1.2+)       |                           v
+----------------------------------+          +--------------------------------+
                                              |  Open5GS 5GC v2.8.0 (10.53.1.2)|
                                              |  • AMF / SMF / UPF / UDR       |
                                              +--------------------------------+
```

> **Regra de ouro:** todo tráfego I/Q opera em *lockstep* ZeroMQ `ipc://` (**sem `blocks.throttle`**) com cadenciamento `1.0×` controlado no DL pelo `channel_engine_cpp`, garantindo `sample_slip = 0`. A aceleração GPU OpenCL 3.0 reside **exclusivamente** no motor de canal, mantendo o PHY do OCUDU em CPU/SIMD padrão.

---

## 2. Mapa Completo dos Marcos (`M1–M10` + Varredura `10°–90°`)

| Marco | Escopo | Implementação Principal | Resultado Empírico Validado | Script de Reprodução |
| :---: | :--- | :--- | :--- | :--- |
| **M1** | Attach Terrestre 5G SA | `OCUDU gNB` + `OAI UE` + `Open5GS` via ZMQ `ipc://` | Attach `2 s`, `10/10` pings (`0%`, RTT **`11.97 ms`**), `25.7/10.9 Mbps` | `sudo ./scripts/validate_m1.sh` |
| **M2** | NTN LEO Estático (`~600 km`) | `channel_engine_cpp` (`delay = 2.525 ms`), `ta_common: 0`, SIB19 | Attach `2 s`, `10/10` pings (`0%`, RTT **`17.24 ms`**, `+5.27 ms`), `0 slip` | `sudo ./scripts/validate_m2.sh` |
| **M3** | Passagem LEO Dinâmica + ISL | **M3A:** OpenCL 3.0 + `sib19_updater.py`; **M3B:** `ns-sat-1` + `ns-3.43 TapBridge` | M3A `45/45` (`96.24 ms`); M3B `45/45` (**`137.83 ms`**), `10/10` SIB19, `0 slip` | `sudo ./scripts/validate_m3a.sh opencl` · `validate_m3.sh opencl` |
| **M4** | Dual-Satélite + XnAP via ISL | `ns-sat-1` (`10.53.10.1`) + `ns-sat-2` (`10.53.20.1`) + mixer `w1+w2 ≤ 1.0` | `60/60` pings (`0%`, RTT **`143.76 ms`**), XnAP fechado, `13/13` SIB19, `0 slip` | `sudo ./scripts/validate_m4.sh opencl` |
| **M5** | Handover XnAP Real (`PCI 1→2`) | `--ho-gain-profile`, trigger WS + `NTN-TDL-D` rural | `498/500` pings (`0.4%`), **`HIT = 802.1 ms`**, controle `322.8 ms`, `0 re-estab.` | `sudo ./scripts/validate_m5_handover.sh opencl` |
| **M6** | Cadeia 3-Sat (`PCI 1→2→3`) | Docker rootless VXLAN (`ntn-*`), `ns-3.43` 3-hop ISL, `TA_MARGIN_US=1.5` | **`HIT #1 = 791.1 ms`**, **`HIT #2 = 844.0 ms`**, `NGAP PS 11.9→7.9 ms`, `0/0 re-estab.` | `./scripts/validate_m6_constellation.sh --mode docker opencl` |
| **M7** | Constelação `N=5` (Walker & TLE) | `constellation_gen.py` (`--mode walker\|tle`), 2 relays ISL, LOS livre `>305 km`, `--rf-sats` | Walker **`99.45%`** / TLE **`99.09%`**, `0 re-estab.`, `0 slip` | `./scripts/validate_m7_constellation.sh --mode docker --constellation walker\|tle` |
| **M8** | Multi-UE 3D (`N=5 × M=3`) | `ue_gen.py` (ENU `R=5 km`, `+1.5 m`), OpenCL async 2 fases, rampa evento **`5 ms`** | **`6/6` HOs** em Walker e TLE, **`0 RLF`**, `7.68 Msps`, `0 slip` | `./scripts/validate_m8_multi_ue.sh --mode docker` |
| **M9** | CHO-Ready (`baseline/a3/t1/d1`) | Auditoria nativa + `ntn_ho_controller.py` (TS 38.331 `A3`, `T1`, `D1`), `min_sib19=22f` | Walker `M=1`: **`MET=100%`** (4 modos); TLE `M=3` **`t1`: `6/6`, `MET=100%`, `0 RLF`** | `./scripts/validate_m9_cho.sh --mode docker` |
| **M10** | Perfis TR 38.811 + Wideband | Markov `LOS↔NLOS` + AR(1) SF + `TDL-A/C/D` + `5/10/20 MHz` (EIRP density TR 38.821) | `5M`: rural **`99.3%`** / sub **`98.2%`** / urban `37.6%` / dense `36.7%`; **`10M`: `2/2`, `0 RLF`, `3.61/4.56 Mbps` (`0.995×`)**; `20M`: GPU **`188 µs`**, softmodem CPU `0.69–0.92×` | `./scripts/validate_m10_channel_wideband.sh --mode docker ...` |
| **M10-Elev** | Varredura `10°–90°` (`17` pontos) | `elevation_sweep_publisher.py` + `elevation_metrics.py` (`ocudu_mac_real`) | `FSPL +10.16 dB` vs. `DL SINR +9.6 dB` (pico) / `UL +8.8 dB`; `CQI 6.0→10.8`, `DL MCS 1.4→11.0`, `UL MCS 3.6→14.5`, **`0 slip`** | `./scripts/validate_elevation_cqi_mcs.sh --mode docker --channel-profile rural --los-only opencl` |

---

## 3. Tecnologias, Versões e Baseline de Rádio

### Stack de Software (Submódulos Upstream Intocados)

| Componente | Versão / Commit | Papel no Testbed |
| :--- | :--- | :--- |
| **OCUDU gNB** | `26.12.0` (`dd68007f3d64724f309324204a9af678ee688b03`) | gNB regenerativo NTN, SIB19 via WS `:8001`, XnAP, métricas MAC reais |
| **OpenAirInterface UE** | `2026.w51` (`c5d3ed26ded26cf8ac46e47dc6d9afc807c6dc93`) | `nr-uesoftmodem` (`oai_zmqdevif`), GNSS `position0`, compensação CFO |
| **Open5GS 5GC** | `v2.8.0` (`ocudu/docker/open5gs`) | Core 5G SA (`AMF`, `SMF`, `UPF`, `UDR`), gateway `10.53.1.2` |
| **`ns-3`** | `3.43` (`RealtimeSimulatorImpl` + `ChecksumEnabled`) | Roteamento N2/N3/XnAP sobre arestas ISL dinâmicas via `TapBridge` |
| **`channel_engine_cpp`** | C++20 + ZeroMQ + OpenCL 3.0 (CMake/Ninja) | Canal Farrow cúbico 4-taps, Doppler, TR 38.811, `TDL-A/C/D`, matriz `N×M` |

### Baseline RF Validado (Banda `n256`, `15 kHz SCS`)

| Largura | PRBs | Taxa (`srate`) | `dl_arfcn` | `ssb_arfcn` | `GSCN` | `k_ssb` | `--ssb` (OAI) | Parâmetros Obrigatórios |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :--- |
| **`5 MHz`** (padrão) | `25` | `7.68 Msps` | `437000` | `437090` | `5464` | `0` | `60` | `tx_gain: -12`, `ta_common: 0`, `prach_config_index: 27` |
| **`10 MHz`** | `52` | `15.36 Msps` | `437000` | `436610` | `5458` | `2` | `62` | + `coreset0_index: 2`, `si_period: 64` (SIB19) |
| **`20 MHz`** | `106` | `30.72 Msps` | `437000` | `435650` | `5446` | `6` | `66` | + `--cont-fo-comp 3`, `ntn_ul_sync_validity_dur: 5` (ou `40` em M9/M10) |

### Ambientes de Hardware Validados
- **Servidor `galactus` (Docker rootless, prefixo `ntn-*`, sem `sudo`):** Ubuntu 26.04.1 LTS, 2× AMD EPYC 9354 (64c/128t AVX-512), 2× **NVIDIA RTX PRO 6000 Blackwell** (OpenCL 3.0). Benchmark `multi-leo 131072` (`NTN-TDL-D`): **`94.86 Msps`** GPU vs. `7.87 Msps` CPU (**`12.06×`**).
- **Notebook local (Podman rootful / build nativo):** Arch Linux, Intel Core Ultra 7 258V (8 cores AVX2), **Intel Arc 140V** (OpenCL 3.0 NEO, *Unified Memory*). Benchmark `multi-leo 131072` (`NTN-TDL-D`): **`209.24 Msps`** GPU vs. `9.40 Msps` CPU (**`22.26×`**).

---

## 4. Nuances, Limitações Reais e Extensões Futuras

1. **Auditoria de CHO Nativo Rel-17 ([M9_CHO_CAPABILITY_AUDIT.md](docs/M9_CHO_CAPABILITY_AUDIT.md)):**
   - O **OCUDU `26.12.0`** possui pilha CHO completa (`A3/A4/A5`, `D1`, `T1`, `D2`, XnAP `CHOInformation`).
   - O **OAI UE `2026.w51`** **não** implementa `ConditionalReconfiguration`, `EventT1` nem `EventD1` em runtime, e força `.is_neighboring_cell = false` nos produtores L1. Por honestidade científica, o Marco 9 usa o orquestrador externo *CHO-Ready* (`ran/ntn_ho_controller.py`) avaliando as equações TS 38.331 sobre telemetria real e disparando handovers XnAP reais.
2. **Teto de Tempo Real do Softmodem CPU em `20 MHz` (`30.72 Msps`):**
   - A GPU **Blackwell** processa `20 MHz` com enorme folga (`dl_loop_us avg = 188–234 µs` vs. orçamento de `1000 µs`, `sample_slip = 0`).
   - O gargalo está na execução CPU em *lockstep* de `1× OAI UE + 3× OCUDU gNB` via ZMQ (`20.5–28.5 Msps`, **`0.69–0.92×` tempo real**), gerando drift de ~31% entre SFNs e relógio de parede (timeout de timers NAS/RRC/SIB19 no 2º handover).
3. **Janela de Warmup LOS em Perfis TR 38.811:**
   - `los_warmup_s = 20.0 s` garante attach e sonda TCP estáveis antes das transições estocásticas `LOS↔NLOS`; somado à elevação alta (`67°–86°`) da passagem `Walker N=5`, isso mantém o `los_pct` empírico próximo do topo da Tabela 6.6.1-1.
4. **RSRP ausente em `70°`, `85°` e `90°` no CSV de elevação:**
   - No arquivo [elev_sweep_rural_5mhz.csv](logs/elev_sweep_rural_5mhz.csv), esses 3 patamares apresentam `rsrp_dbm_mean` vazio (reportado como `—` na Tabela 3 de `RESULTS_M10.md`), sem prejuízo para `DL/UL SINR`, `CQI`, `DL/UL MCS` e `BLER`.
5. **Extensões de Pesquisa Suportadas pelo Testbed:**
   - Substituir o `ran/ntn_ho_controller.py` por CHO nativo ponta a ponta assim que o OAI UE habilitar `condReconfig`/medição L1 de vizinhos.
   - Avaliar políticas de mobilidade `T1` vs. `D1` vs. `A3` sob perfis `urban`/`dense-urban` e cenários Multi-UE maiores (`M > 3`).
   - Trocar o transporte ZMQ `REQ/REP` por *ring buffers* POSIX Shared Memory para quebrar a barreira de `30.72 Msps` no `20 MHz` (e testar `40 MHz` / SCS `30 kHz`).
   - Injetar traços orbitais externos do **Hypatia** (via `--source trace_csv`) e constelações reais **Starlink/OneWeb** via `--mode tle`.

---

## 5. Índice de Relatórios e Figuras IEEE (`docs/figures/`)

### Relatórios Técnicos
- [docs/RESULTS_M1_M4.md](docs/RESULTS_M1_M4.md) — Marcos M1–M4 e benchmark inicial CPU vs. OpenCL
- [docs/RESULTS_M1_M5.md](docs/RESULTS_M1_M5.md) — Handover XnAP `M5-v3` (`NTN-TDL-D`) e análise de HIT
- [docs/RESULTS_M1_M6.md](docs/RESULTS_M1_M6.md) — Cadeia 3-satélite em Docker VXLAN e benchmark `galactus`
- [docs/RESULTS_M7_M9.md](docs/RESULTS_M7_M9.md) — Constelação `N=5`, Multi-UE 3D `N×M` e CHO-Ready (`A3/T1/D1`)
- [docs/RESULTS_M10.md](docs/RESULTS_M10.md) — Perfis TR 38.811, Wideband `5/10/20 MHz`, Varredura `10°–90°` e fechamento M1–M10
- [docs/M9_CHO_CAPABILITY_AUDIT.md](docs/M9_CHO_CAPABILITY_AUDIT.md) — Auditoria de suporte nativo CHO em OCUDU vs. OAI UE
- [docs/MANUAL_REPRODUCAO.md](docs/MANUAL_REPRODUCAO.md) — Guia passo a passo de instalação, execução e *troubleshooting*

### Catálogo de Figuras (`PNG 300 DPI + PDF vetorial`)

| Fig. | Descrição | Status no Git | Script Gerador |
| :---: | :--- | :---: | :--- |
| `fig1` | [Comparação de RTT M1–M4](docs/figures/fig1_rtt_comparison.png) ([PDF](docs/figures/fig1_rtt_comparison.pdf)) | Versionada | `plot_results.py` |
| `fig2` | [Passagem LEO dinâmica M3B](docs/figures/fig2_leo_pass_m3.png) ([PDF](docs/figures/fig2_leo_pass_m3.pdf)) | Versionada | `plot_results.py` |
| `fig3` | [Cruzamento dual-satélite M4](docs/figures/fig3_dualsat_crossover_m4.png) ([PDF](docs/figures/fig3_dualsat_crossover_m4.pdf)) | Versionada | `plot_results.py` |
| `fig4` | [Benchmark CPU vs. OpenCL 3.0](docs/figures/fig4_cpu_vs_opencl.png) ([PDF](docs/figures/fig4_cpu_vs_opencl.pdf)) | Versionada | `plot_results.py` |
| `fig5` | [Handover XnAP M5-v3 `NTN-TDL-D`](docs/figures/fig5_handover_m5.png) ([PDF](docs/figures/fig5_handover_m5.pdf)) | Versionada | `plot_results.py` |
| `fig6` | [Cadeia 3-satélite M6 (`PCI 1→2→3`)](docs/figures/fig6_constellation_m6.png) ([PDF](docs/figures/fig6_constellation_m6.pdf)) | Versionada | `plot_results.py --only-fig6` |
| `fig7` | [Constelação `N=5` Walker vs. TLE (M7)](docs/figures/fig7_m7_constellation_walker_vs_tle.png) ([PDF](docs/figures/fig7_m7_constellation_walker_vs_tle.pdf)) | Versionada | `plot_results_m7_m9.py --only fig7` |
| `fig8` | [Multi-UE 3D `N=5 × M=3` (M8)](docs/figures/fig8_m8_multi_ue_3d_geometry.png) ([PDF](docs/figures/fig8_m8_multi_ue_3d_geometry.pdf)) | Versionada | `plot_results_m7_m9.py --only fig8` |
| `fig9` | [Comparação gatilhos `baseline/a3/t1/d1` (M9)](docs/figures/fig9_m9_trigger_comparison.png) ([PDF](docs/figures/fig9_m9_trigger_comparison.pdf)) | Versionada | `plot_results_m7_m9.py --only fig9` |
| `fig10` | [Linha do tempo dos triggers 3GPP (M9)](docs/figures/fig10_m9_ho_timeline_triggers.png) ([PDF](docs/figures/fig10_m9_ho_timeline_triggers.pdf)) | Versionada | `plot_results_m7_m9.py --only fig10` |
| `fig11` | [Benchmark `EPYC 9354` vs. `RTX PRO 6000 Blackwell`](docs/figures/fig11_blackwell_opencl_scaling.png) ([PDF](docs/figures/fig11_blackwell_opencl_scaling.pdf)) | Versionada | `plot_results_m7_m9.py --only fig11` |
| `fig12` | [Impacto perfis TR 38.811 em `5 MHz` (M10)](docs/figures/fig12_m10_tr38811_profiles.png) ([PDF](docs/figures/fig12_m10_tr38811_profiles.pdf)) | Versionada | `plot_results_m10.py` |
| `fig13` | [Escalonamento Wideband `5/10/20 MHz` (M10)](docs/figures/fig13_m10_wideband_scaling.png) ([PDF](docs/figures/fig13_m10_wideband_scaling.pdf)) | Versionada | `plot_results_m10.py` |
| `fig14` | [Adaptação CQI & MCS reais `10°–90°`](docs/figures/fig14_elevation_cqi_mcs.png) ([PDF](docs/figures/fig14_elevation_cqi_mcs.pdf)) | Versionada | `plot_elevation_cqi_mcs.py` |
| `fig15` | [Validação teórica SINR vs. MCS / SE (`TR 36.942`)](docs/figures/fig15_sinr_vs_mcs_theoretical.png) ([PDF](docs/figures/fig15_sinr_vs_mcs_theoretical.pdf)) | Versionada | `plot_sinr_vs_mcs_theoretical.py` |

---

## 6. Início Rápido

```bash
git clone --recurse-submodules git@github.com:EduardoMosca/NTN_vibes.git
cd NTN_vibes

# Build nativo + testes unitários do motor de canal C++20/OpenCL
./scripts/bootstrap.sh
python3 -m unittest discover -s tests -v

# No servidor Docker (prefixo ntn-*, sem sudo):
./scripts/setup_docker_net.sh build-images
./scripts/setup_docker_net.sh build-ran
./scripts/validate_elevation_cqi_mcs.sh --mode docker --channel-profile rural --los-only opencl
```

Consulte [docs/MANUAL_REPRODUCAO.md](docs/MANUAL_REPRODUCAO.md) para o roteiro completo de cada marco e solução de problemas.
