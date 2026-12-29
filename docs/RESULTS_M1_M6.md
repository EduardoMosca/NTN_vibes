# Resultados Consolidados — Marcos M1 a M6 (Testbed 5G NR NTN LEO)

> **Ambientes de execução:**
> - **Notebook (M1–M5):** Arch Linux (Intel Core Ultra 7 258V, 8 cores, AVX2/FMA, 30 GiB RAM, **Intel Arc 140V** com OpenCL 3.0 NEO `26.44.40734.8`, *Unified Memory*), containers Podman rootful Ubuntu 24.04.
> - **Servidor `galactus` (M6 Docker):** Ubuntu 26.04 (2× AMD EPYC 9354 64c/128t AVX-512, 2× **NVIDIA RTX PRO 6000 Blackwell** com OpenCL 3.0), execução rootless via Docker (`ntn-*`, L2 VXLAN + `ns-3.43 TapBridge`, sem `sudo`).
> - **Software 5G real (intocado):** `OCUDU gNB 26.12.0` (`dd68007f3d`), `OpenAirInterface 5G NR UE 2026.w51` (`c5d3ed26de`, `oai_zmqdevif`), `Open5GS 5GC v2.8.0`, `ns-3.43` (`RealtimeSimulatorImpl`).
>
> **Baseline RF:** Banda `n256` (DL `2185 MHz` / UL `1995 MHz`), `5 MHz` (25 PRBs), SCS `15 kHz`, **`7.68 Msps`**, `tx_gain: -12`, `prach_config_index: 27`, `ta_common: 0`, `si_period: 64`, `--cont-fo-comp 3`, sem `blocks.throttle`.

> *Snapshots preservados:* [RESULTS_M1_M4.md](RESULTS_M1_M4.md) e [RESULTS_M1_M5.md](RESULTS_M1_M5.md) foram mantidos intactos.

---

## 1. Tabela Resumo Consolidada — Marcos M1–M6

| Marco | Cenário | Ambiente / Backhaul | Attach | Ping (Perda) | RTT mín / méd / máx (ms) | Taxa / Throughput | `sample_slip` | Destaques |
| :--- | :--- | :--- | :---: | :---: | :---: | :---: | :---: | :--- |
| **M1** | Terrestre SA | Notebook / ZMQ direto | 2 s | 10/10 (**0%**) | — / **11.97** / — | **25.7 DL / 10.9 UL** Mbps | N/A | 0 retransmissões |
| **M2** | LEO Estático (`~600 km`) | Notebook / `channel_engine` fixo (`2.525 ms`) | 2 s | 10/10 (**0%**) | — / **17.24** / — | **26.6 DL / 10.9 UL** Mbps | **0** | +5.27 ms vs. M1 (`2 × 2.525 ms`) |
| **M3A** | LEO Dinâmico (sem ISL) | Notebook / OpenCL Intel Arc | 4 s | 45/45 (**0%**) | 56.69 / **96.24** / 140.79 | 7.67 Msps (1,0×) | **0** | Zênite `63.5°→89.1°→86.0°`, 10/10 SIB19 |
| **M3B** | LEO Dinâmico + `ns-sat-1` | Notebook / OpenCL + `ns-3.43` 3-hop ISL | 4 s | 45/45 (**0%**) | 84.44 / **137.83** / 192.61 | 7.68 Msps (1,0×) | **0** | +41.59 ms vs. M3A (N2/N3 real via `TapBridge`) |
| **M4** | Dual-Sat (`ns-sat-1` + `ns-sat-2`) | Notebook / OpenCL + `ns-3.43` ISL + XnAP | 4 s | 60/60 (**0%**) | 58.61 / **143.76** / 336.25 | 7.68 Msps (1,0×) | **0** | Cruzamento `~53.7°`, `w=(0.62,0.38)→(0.48,0.52)` |
| **M5-v3** | Handover XnAP (`PCI=1 → PCI=2`) | Notebook / OpenCL + `NTN-TDL-D` rural | ≤4 s | **498/500 (0.4%)** | 38.66 / **130.66** / 593.62 | 7.68 Msps (1,0×) | **0** | `HIT = 802.1 ms`, controle `322.8 ms`, `0 re-estab.` |
| **M6** | **Constelação 3-Sat (`PCI=1 → 2 → 3`)** | **`galactus` Docker VXLAN / OpenCL RTX PRO 6000 + `ns-3.43` 3-hop ISL + `NTN-TDL-D` rural** | ≤4 s | **619 linhas no CSV*** | — | **7.68 Msps (1,0×)** | **0** | **`HIT #1 = 791.1 ms`**, **`HIT #2 = 844.0 ms`**, **`0/0 re-estab.` pós-HO** |

*\*Nota sobre artefatos de `galactus`:* `logs/m6_constellation_telemetry.csv` (619 linhas) e `logs/bench_cpu_vs_opencl_docker.csv` são gerados no host `galactus`; copie-os ou execute `scripts/plot_results.py --only-fig6` diretamente lá para atualizar a Figura 6 com o run completo de 619 linhas.

---

## 2. Marco 6 — Handovers XnAP Sequenciais em Cadeia (`PCI=1 → PCI=2 → PCI=3`)

### 2.1 Comparativo HO #1 vs. HO #2 (valores validados em `galactus`)

| Métrica | HO #1 (`PCI=1 → PCI=2`) | HO #2 (`PCI=2 → PCI=3`) | Diferença (`HO #2 − HO #1`) |
| :--- | :---: | :---: | :---: |
| **Saltos ISL até Open5GS (`10.53.1.2`)** | `SAT2 → ISL1 → SAT3 → Feeder → GW` (**2 hops**) | `SAT3 → Feeder → GW` (**1 hop**) | **−1 hop ISL** |
| **HIT (Plano de Usuário, ping 10 Hz)** | **`791.1 ms`** | **`844.0 ms`** | `+52.9 ms` |
| **Plano de Controle (`HO Req → UECtxtRel`)** | **`315.2 ms`** | **`268.0 ms`** | **`−47.2 ms`** |
| **RTT `NGAP PathSwitch` (gNB alvo ↔ Open5GS AMF)** | **`11.9 ms`** | **`7.9 ms`** | **`−4.0 ms` (−33.6%)** |
| **`RRC re-establishment` pós-HO** | **0** | **0** | `0` |
| **`sample_slip` (`channel_engine_cpp`)** | **0** | **0** | `0` |
| **IP da sessão (`oaitun_ue1`)** | `10.45.1.2` | `10.45.1.2` | Sessão preservada |

**Interpretação física do `NGAP PathSwitch`:** na topologia em cadeia de [ns3_leo_isl_bridge.cc](../orbital_hypatia_ns3/ns3_leo_isl_bridge.cc), `SatNode[0]` (`10.53.10.254`) atravessa **3 hops** (`ISL0 + ISL1 + Feeder`), `SatNode[1]` (`10.53.20.254`) atravessa **2 hops** (`ISL1 + Feeder`) e `SatNode[2]` (`10.53.30.254`) atravessa apenas **1 hop** (`Feeder`) até `GwNode` (`10.53.1.254`). Por isso, quando o handover aproxima o UE do gateway (HO #2 em `PCI=3`), o RTT de sinalização `NGAP PathSwitch` com o AMF cai de **11.9 ms para 7.9 ms (−4.0 ms / −33.6%)**, e o plano de controle completo reduz **47.2 ms** (`315.2 → 268.0 ms`).

### 2.2 Correções Chave que Estabilizaram o Marco 6 (`71ee9e6`)
- **`ntn_ul_sync_validity_dur: 5` + `sib19_updater.py --period-s 3.0`:** evitou dupla contagem de TA entre `UE->timing_advance` (malha fechada `TA_CMD`) e salto súbito de `UE->timing_advance_ntn` no 1º `SIB19` conectado (que derrubava `PUSCH_SINR` para `-30.5 dB` quando a janela era `5.12 s`).
- **`TA_MARGIN_US=1.5` (`+3.0 us` RTT):** manteve margem positiva contra `PRACH ta < 0` na órbita descendente de `SAT3` permanecendo estritamente abaixo do CP normal do PUSCH (`4.69 us` @ 15 kHz).
- **Snap imediato (`ramp_samples=0`) enquanto `w_i == 0.0`:** garantiu que `SAT3` acordasse sincronizado em delay/Doppler no instante do HO #1.
- **Limiar de reset de `pace_origin` elevado de `500 ms` para `2000 ms`:** preservou acoplamento 1:1 entre SFN e relógio de parede.

---

## 3. Comparativo de Benchmark de Hardware (`channel_engine_cpp`, `NTN-TDL-D`)

Pipeline exercitado: Farrow cúbico 4-taps + rotação Doppler `double` + FSPL + AWGN (`σ = 0.005`) + fading Rician 4-taps (`--tdl-profile ntn-tdl-d`), fora do lockstep ZMQ/realtime-pace.

### 3.1 Notebook (Intel Core Ultra 7 258V AVX2 vs. Intel Arc 140V OpenCL 3.0 *Unified Memory*)

*Dados reais medidos (fonte: [RESULTS_M1_M5.md](RESULTS_M1_M5.md) §2.2).*

| Modo | Bloco (`cf32` / ms) | Backend | Média (µs) | p99 (µs) | µs/1 ms | Throughput (Msps) | Speedup | Margem (%) |
| :--- | :---: | :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| `leo` | 7680 (1.00 ms) | CPU (AVX2) | 428.7 | 490.1 | 428.7 | 17.91 | 1.00× | 57.1% |
| `leo` | 7680 (1.00 ms) | OpenCL (Intel Arc) | 56.7 | 41.5 | 56.7 | 135.43 | **7.56×** | **94.3%** |
| `leo` | 131072 (17.07 ms) | CPU (AVX2) | 6833.0 | 7535.3 | 400.4 | 19.18 | 1.00× | 60.0% |
| `leo` | 131072 (17.07 ms) | OpenCL (Intel Arc) | 299.4 | 1377.4 | 17.5 | 437.82 | **22.82×** | **98.2%** |
| `multi-leo` | 7680 (1.00 ms) | CPU (AVX2) | 841.4 | 978.2 | 841.4 | 9.13 | 1.00× | 15.9% |
| `multi-leo` | 7680 (1.00 ms) | OpenCL (Intel Arc) | 69.4 | 245.2 | 69.4 | 110.69 | **12.13×** | **93.1%** |
| `multi-leo` | 131072 (17.07 ms) | CPU (AVX2) | 13941.4 | 14850.6 | 816.9 | 9.40 | 1.00× | 18.3% |
| `multi-leo` | 131072 (17.07 ms) | OpenCL (Intel Arc) | 626.4 | 1904.3 | 36.7 | 209.24 | **22.26×** | **96.3%** |

*(Referência adicional sem fading `tdl=none`: [bench_cpu_vs_opencl.csv](../logs/bench_cpu_vs_opencl.csv).)*

### 3.2 Servidor `galactus` (AMD EPYC 9354 AVX-512 vs. NVIDIA RTX PRO 6000 Blackwell OpenCL 3.0)

> *Pendente de execução no host `galactus`* (esta consolidação foi criada no notebook local, sem acesso direto à GPU NVIDIA). Execute no `galactus`:
> ```bash
> ./scripts/bench_channel_engine.sh --mode docker --tdl-profile ntn-tdl-d
> ```
> e preencha os valores reais a partir de `logs/bench_cpu_vs_opencl_docker.csv`:

| Modo | Bloco (`cf32` / ms) | Backend | Média (µs) | p99 (µs) | µs/1 ms | Throughput (Msps) | Speedup | Margem (%) |
| :--- | :---: | :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| `leo` | 7680 (1.00 ms) | CPU (EPYC 9354) | *pendente* | *pendente* | *pendente* | *pendente* | 1.00× | *pendente* |
| `leo` | 7680 (1.00 ms) | OpenCL (RTX PRO 6000) | *pendente* | *pendente* | *pendente* | *pendente* | *pendente* | *pendente* |
| `leo` | 131072 (17.07 ms) | CPU (EPYC 9354) | *pendente* | *pendente* | *pendente* | *pendente* | 1.00× | *pendente* |
| `leo` | 131072 (17.07 ms) | OpenCL (RTX PRO 6000) | *pendente* | *pendente* | *pendente* | *pendente* | *pendente* | *pendente* |
| `multi-leo` | 7680 (1.00 ms) | CPU (EPYC 9354) | *pendente* | *pendente* | *pendente* | *pendente* | 1.00× | *pendente* |
| `multi-leo` | 7680 (1.00 ms) | OpenCL (RTX PRO 6000) | *pendente* | *pendente* | *pendente* | *pendente* | *pendente* | *pendente* |
| `multi-leo` | 131072 (17.07 ms) | CPU (EPYC 9354) | *pendente* | *pendente* | *pendente* | *pendente* | 1.00× | *pendente* |
| `multi-leo` | 131072 (17.07 ms) | OpenCL (RTX PRO 6000) | *pendente* | *pendente* | *pendente* | *pendente* | *pendente* | *pendente* |

---

## 4. Figuras IEEE (`docs/figures/`, PNG 300 DPI + PDF vetorial)

1. [fig1_rtt_comparison.png](figures/fig1_rtt_comparison.png) | [PDF](figures/fig1_rtt_comparison.pdf) — Comparação de RTT (M1–M4)
2. [fig2_leo_pass_m3.png](figures/fig2_leo_pass_m3.png) | [PDF](figures/fig2_leo_pass_m3.pdf) — Passagem LEO Dinâmica (M3B)
3. [fig3_dualsat_crossover_m4.png](figures/fig3_dualsat_crossover_m4.png) | [PDF](figures/fig3_dualsat_crossover_m4.pdf) — Cruzamento Dual-Satélite (M4)
4. [fig4_cpu_vs_opencl.png](figures/fig4_cpu_vs_opencl.png) | [PDF](figures/fig4_cpu_vs_opencl.pdf) — Benchmark CPU vs. OpenCL 3.0
5. [fig5_handover_m5.png](figures/fig5_handover_m5.png) | [PDF](figures/fig5_handover_m5.pdf) — Handover XnAP `NTN-TDL-D` Rural (M5-v3)
6. `docs/figures/fig6_constellation_m6.{png,pdf}` — Constelação 3-Satélite `PCI=1 → 2 → 3` (gerar em `galactus` com `python3 scripts/plot_results.py --only-fig6` a partir do CSV de 619 linhas)
