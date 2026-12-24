# Resultados Consolidados — Marcos M1 a M4 (Testbed 5G NR NTN LEO)

> **Ambiente de execução:** Host Arch Linux (Intel Core Ultra 7 258V, 8 cores, AVX2/FMA, 30 GiB RAM, **Intel Arc Graphics 130V/140V** com OpenCL 3.0 NEO `26.44.40734.8`, *Unified Memory*), containers Podman rootful Ubuntu 24.04 (`OCUDU gNB 26.12.0` commit `dd68007f3d` intocado, `OpenAirInterface 5G NR UE 2026.w51` com `oai_zmqdevif`, `Open5GS 5GC`, `ns-3.43` com `RealtimeSimulatorImpl` e `TapBridge`).
>
> **Baseline RF:** Banda `n256` (DL `2185 MHz` / UL `1995 MHz`), `5 MHz`, SCS `15 kHz`, **`7.68 Msps`**, `tx_gain: -12`, `prach_config_index: 27`, `ta_common: 0`, sem `blocks.throttle` (cadenciamento `REQ`/`REP` + `--realtime-pace` 1,0× no DL).

---

## 1. Tabela Consolidada dos Marcos M1–M4

| Marco | Cenário | Canal / Backhaul | Attach | Ping (Perda) | RTT mín / méd / máx (ms) | SIB19 ao vivo | `sample_slip` | Observações |
| :--- | :--- | :--- | :---: | :---: | :---: | :---: | :---: | :--- |
| **M1** | Terrestre SA | ZMQ direto (sem ISL) | 2 s | 10/10 (**0%**) | — / **11.97** / — | N/A | N/A | iPerf3: **25.7 Mbps DL / 10.9 Mbps UL**, 0 retrans |
| **M2** | LEO Estático (`~600 km`, `50.3°`) | `channel_engine_cpp` fixo (`2.525 ms`) | 2 s | 10/10 (**0%**) | — / **17.24** / — | Estático | **0** | +5.27 ms vs. M1 (`2 × 2.525 ms`); iPerf3 **26.6 / 10.9 Mbps** |
| **M3A** | LEO Dinâmico (sem ISL) | OpenCL 3.0 Intel Arc, `eff_msps=7.67` | 4 s | 45/45 (**0%**) | 56.69 / **96.24** / 140.79 | 10/10 OK | **0** | Zênite `63.5° → 89.1° → 86.0°`, Doppler `+21.9 → -3.2 kHz` |
| **M3B** | LEO Dinâmico + `ns-sat-1` | OpenCL 3.0 + `ns-3.43` 3-hop ISL (`10±4 ms`) | 4 s | 45/45 (**0%**) | 84.44 / **137.83** / 192.61 | 10/10 OK (`ws://10.99.0.11:8001`) | **0** | +41.59 ms vs. M3A (N2/N3 real via `TapBridge`) |
| **M4** | Dual-Sat (`ns-sat-1` + `ns-sat-2`) | OpenCL 3.0 + `ns-3.43` ISL + XnAP (`10.53.10.1 ↔ 10.53.20.1`) | 4 s | 60/60 (**0%**) | 58.61 / **143.76** / 336.25 | 13/13 em ambos gNBs | **0** | Cruzamento `~53.7°`, `w=(0.62,0.38) → (0.48,0.52)`, `PCI=1` ativo |

*Logs brutos:* [m3a_ping.log](../logs/m3a_ping.log), [m3a_telemetry.csv](../logs/m3a_telemetry.csv), [m3_ping.log](../logs/m3_ping.log), [m3_telemetry.csv](../logs/m3_telemetry.csv), [m4_ping.log](../logs/m4_ping.log), [m4_telemetry.csv](../logs/m4_telemetry.csv).

---

## 2. Benchmark Sintético Isolado: CPU (`-O3 -march=native`) vs. OpenCL 3.0 (Intel Arc)

Executado via [bench_channel_engine.sh](../scripts/bench_channel_engine.sh) fora do lockstep ZMQ/realtime-pace, com o **pipeline completo** do kernel [ntn_channel.cl](../channel_engine_cpp/kernels/ntn_channel.cl) ativo: **atraso fracionário cúbico de Farrow (4 taps) + rotação Doppler contínua (`double`) + ganho relativo FSPL + AWGN (`σ = 0.005`, `xorshift32` + Box-Muller)**.

> **Nota metodológica:** Nos testes M2–M4 o ruído AWGN permaneceu desligado por padrão; o benchmark abaixo ativa AWGN (`σ = 0.005`) em ambos os backends para exercitar o kernel completo. A CPU foi compilada com GCC 16.2.1 `-O3 -march=native` (alvo AVX2/FMA). A coluna `µs/1 ms` normaliza a latência por subquadro de `7680` amostras (`1 ms` @ `7.68 Msps`) e compara contra o prazo de `1000 µs`.

| Modo | Bloco (`cf32` / ms) | Backend | Média (µs) | p99 (µs) | Média (µs/1 ms) | Throughput (Msps) | Speedup | Margem (µs/1 ms) | Margem (%) |
| :--- | :---: | :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| `leo` | 7680 (1.00 ms) | CPU | 433.2 | 1559.2 | 433.2 | 17.73 | 1.00× | 566.8 | 56.7% |
| `leo` | 7680 (1.00 ms) | **OpenCL** | **55.2** | **158.3** | **55.2** | **139.24** | **7.85×** | **944.8** | **94.5%** |
| `leo` | 30720 (4.00 ms) | CPU | 1571.0 | 2387.6 | 392.8 | 19.55 | 1.00× | 607.2 | 60.7% |
| `leo` | 30720 (4.00 ms) | **OpenCL** | **117.6** | **268.4** | **29.4** | **261.18** | **13.36×** | **970.6** | **97.1%** |
| `leo` | 61440 (8.00 ms) | CPU | 3459.6 | 4894.7 | 432.5 | 17.76 | 1.00× | 567.5 | 56.8% |
| `leo` | 61440 (8.00 ms) | **OpenCL** | **203.5** | **536.3** | **25.4** | **301.91** | **17.00×** | **974.6** | **97.5%** |
| `leo` | 131072 (17.07 ms) | CPU | 6953.4 | 7951.5 | 407.4 | 18.85 | 1.00× | 592.6 | 59.3% |
| `leo` | 131072 (17.07 ms) | **OpenCL** | **418.9** | **668.6** | **24.5** | **312.88** | **16.60×** | **975.5** | **97.5%** |
| `multi-leo` | 7680 (1.00 ms) | CPU | 847.9 | 1404.8 | 847.9 | 9.06 | 1.00× | 152.1 | 15.2% |
| `multi-leo` | 7680 (1.00 ms) | **OpenCL** | **112.1** | **360.8** | **112.1** | **68.52** | **7.57×** | **887.9** | **88.8%** |
| `multi-leo` | 30720 (4.00 ms) | CPU | 3264.0 | 4110.1 | 816.0 | 9.41 | 1.00× | 184.0 | 18.4% |
| `multi-leo` | 30720 (4.00 ms) | **OpenCL** | **240.5** | **822.9** | **60.1** | **127.74** | **13.57×** | **939.9** | **94.0%** |
| `multi-leo` | 61440 (8.00 ms) | CPU | 6655.6 | 10420.0 | 831.9 | 9.23 | 1.00× | 168.1 | 16.8% |
| `multi-leo` | 61440 (8.00 ms) | **OpenCL** | **474.2** | **774.9** | **59.3** | **129.56** | **14.04×** | **940.7** | **94.1%** |
| `multi-leo` | 131072 (17.07 ms) | CPU | 14158.8 | 17195.8 | 829.6 | 9.26 | 1.00× | 170.4 | 17.0% |
| `multi-leo` | 131072 (17.07 ms) | **OpenCL** | **964.4** | **1565.4** | **56.5** | **135.91** | **14.68×** | **943.5** | **94.3%** |

**Principal achado:** mesmo com apenas 1–2 satélites em `5 MHz` (`7.68 Msps`), o p99 da CPU (`1559 µs` em `leo` e `1405 µs` em `multi-leo`, `7680` amostras) **ultrapassa o prazo de 1 subquadro (`1000 µs`)**. Já o backend OpenCL 3.0 com *Unified Memory* na Intel Arc entrega até **`17.00×` de speedup** (`312.88 Msps` single-sat, `135.91 Msps` dual-sat) mantendo **88.8%–97.5% de margem** frente ao orçamento de 1 ms — escalando naturalmente para constelações mais densas e canais multipath (ex.: `NTN-TDL-C`).

---

## 3. Figuras Geradas (`docs/figures/`, PNG 300 DPI + PDF vetorial)

1. **Comparação de RTT (M1–M4):** [fig1_rtt_comparison.png](figures/fig1_rtt_comparison.png) | [fig1_rtt_comparison.pdf](figures/fig1_rtt_comparison.pdf)
2. **Passagem LEO Dinâmica (M3B):** [fig2_leo_pass_m3.png](figures/fig2_leo_pass_m3.png) | [fig2_leo_pass_m3.pdf](figures/fig2_leo_pass_m3.pdf)
3. **Cruzamento Dual-Satélite (M4):** [fig3_dualsat_crossover_m4.png](figures/fig3_dualsat_crossover_m4.png) | [fig3_dualsat_crossover_m4.pdf](figures/fig3_dualsat_crossover_m4.pdf)
4. **Benchmark CPU vs. OpenCL 3.0:** [fig4_cpu_vs_opencl.png](figures/fig4_cpu_vs_opencl.png) | [fig4_cpu_vs_opencl.pdf](figures/fig4_cpu_vs_opencl.pdf)

Script gerador: [plot_results.py](../scripts/plot_results.py).

---

## 4. Próximo Passo — Handover XnAP Real (`Event A3`, `PCI=1 → PCI=2`)
O enlace XnAP inter-satélite (`10.53.10.1 ↔ 10.53.20.1:38422` via ISL do `ns-3.43`) e a atualização simultânea de SIB19 já estão validados no M4. O próximo marco pode habilitar `measConfig` (`Event A3` / `A4` ou `reportCGI` em RSRP/elevação) no OCUDU gNB e verificar se o `OAI nr-uesoftmodem 2026.w51` executa `HandoverRequest` / `RRCReconfiguration (reconfigurationWithSync)` completo sobre XnAP ou re-seleção assistida por SIB19.
