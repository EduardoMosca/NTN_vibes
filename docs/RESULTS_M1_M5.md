# Resultados Consolidados — Marcos M1 a M5 (Testbed 5G NR NTN LEO)

> **Ambiente de execução:** Host Arch Linux (Intel Core Ultra 7 258V, 8 cores, AVX2/FMA, 30 GiB RAM, **Intel Arc Graphics 130V/140V** com OpenCL 3.0 NEO `26.44.40734.8`, *Unified Memory*), containers Podman rootful Ubuntu 24.04 (`OCUDU gNB 26.12.0` commit `dd68007f3d` intocado, `OpenAirInterface 5G NR UE 2026.w51` commit `c5d3ed26de` intocado com `oai_zmqdevif`, `Open5GS 5GC v2.8.0`, `ns-3.43` com `RealtimeSimulatorImpl` e `TapBridge`).
>
> **Baseline RF:** Banda `n256` (DL `2185 MHz` / UL `1995 MHz`), `5 MHz`, SCS `15 kHz`, **`7.68 Msps`**, `tx_gain: -12`, `prach_config_index: 27`, `ta_common: 0`, sem `blocks.throttle` (cadenciamento `REQ`/`REP` + `--realtime-pace` 1,0× no DL).

> *Nota:* [RESULTS_M1_M4.md](RESULTS_M1_M4.md) foi preservado intacto como snapshot da fase pré-handover. Este documento consolida M1–M5 incluindo a validação final do Marco 5 sob canal realista 3GPP `NTN-TDL-D` Rician + orçamento de enlace `rural`.

---

## 1. Tabela Resumo Consolidada — Marcos M1–M5

| Marco | Cenário | Canal / Backhaul | Attach | Ping (Perda) | RTT mín / méd / máx (ms) | Taxa / Throughput | `sample_slip` | Observações |
| :--- | :--- | :--- | :---: | :---: | :---: | :---: | :---: | :--- |
| **M1** | Terrestre SA | ZMQ direto (sem ISL) | 2 s | 10/10 (**0%**) | — / **11.97** / — | **25.7 DL / 10.9 UL** Mbps (iPerf3) | N/A | 0 retransmissões |
| **M2** | LEO Estático (`~600 km`, `50.3°`) | `channel_engine_cpp` fixo (`2.525 ms`) | 2 s | 10/10 (**0%**) | — / **17.24** / — | **26.6 DL / 10.9 UL** Mbps (iPerf3) | **0** | +5.27 ms vs. M1 (`2 × 2.525 ms`) |
| **M3A** | LEO Dinâmico (sem ISL) | OpenCL 3.0 Intel Arc, `eff_msps=7.67` | 4 s | 45/45 (**0%**) | 56.69 / **96.24** / 140.79 | 7.67 Msps (RF 1,0×) | **0** | Zênite `63.5°→89.1°→86.0°`, 10/10 SIB19 OK |
| **M3B** | LEO Dinâmico + `ns-sat-1` | OpenCL 3.0 + `ns-3.43` 3-hop ISL (`10±4 ms`) | 4 s | 45/45 (**0%**) | 84.44 / **137.83** / 192.61 | 7.68 Msps (RF 1,0×) | **0** | +41.59 ms vs. M3A (N2/N3 real via `TapBridge`), 10/10 SIB19 |
| **M4** | Dual-Sat (`ns-sat-1` + `ns-sat-2`) | OpenCL 3.0 + `ns-3.43` ISL + XnAP (`10.53.10.1 ↔ 10.53.20.1`) | 4 s | 60/60 (**0%**) | 58.61 / **143.76** / 336.25 | 7.68 Msps (RF 1,0×) | **0** | Cruzamento `~53.7°`, `w=(0.62,0.38)→(0.48,0.52)`, 13/13 SIB19 |
| **M5-v3 (final)** | **Handover XnAP Real (`PCI=1 → PCI=2`)** | OpenCL 3.0 + `ns-3.43` ISL + **3GPP TR 38.821/38.811 `rural` + `NTN-TDL-D` Rician** | ≤4 s | **498/500 (0.4%, 10 Hz)** | **38.66 / 130.66 / 593.62** (`mdev 57.69`) | 7.68 Msps (RF 1,0×, 453M amostras) | **0** | **`HIT = 802.1 ms`** (`seq 90–91`), controle **`322.8 ms`** (`XnAP Prep = 14.4 ms`), **0 `re-establishment`**, `CQI 7–8`, `DL_MCS 3–5`, 12/12 SIB19 |

*Logs reais:* [m3a_ping.log](../logs/m3a_ping.log), [m3a_telemetry.csv](../logs/m3a_telemetry.csv), [m3_ping.log](../logs/m3_ping.log), [m3_telemetry.csv](../logs/m3_telemetry.csv), [m4_ping.log](../logs/m4_ping.log), [m4_telemetry.csv](../logs/m4_telemetry.csv), [m5_ping.log](../logs/m5_ping.log), [m5_handover_telemetry.csv](../logs/m5_handover_telemetry.csv), [bench_cpu_vs_opencl.csv](../logs/bench_cpu_vs_opencl.csv).

---

## 2. Benchmark Sintético Isolado: CPU (`-O3 -march=native`) vs. OpenCL 3.0 (Intel Arc)

Executado fora do lockstep ZMQ/realtime-pace com o pipeline completo do kernel [ntn_channel.cl](../channel_engine_cpp/kernels/ntn_channel.cl) (GCC 16.2.1 `-O3 -march=native`, AVX2/FMA vs. Intel Arc OpenCL 3.0 *Unified Memory*).

### 2.1 Referência sem fading (`tdl=none`, Farrow 4-taps + Doppler `double` + FSPL + AWGN `σ = 0.005`)

Fonte: [bench_cpu_vs_opencl.csv](../logs/bench_cpu_vs_opencl.csv) via [bench_channel_engine.sh](../scripts/bench_channel_engine.sh).

| Modo | Bloco (`cf32` / ms) | Backend | Média (µs) | p99 (µs) | µs/1 ms | Throughput (Msps) | Speedup | Margem (µs / %) |
| :--- | :---: | :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| `leo` | 7680 (1.00 ms) | CPU | 433.2 | 1559.2 | 433.2 | 17.73 | 1.00× | 566.8 / 56.7% |
| `leo` | 7680 (1.00 ms) | **OpenCL** | **55.2** | **158.3** | **55.2** | **139.24** | **7.85×** | **944.8 / 94.5%** |
| `leo` | 30720 (4.00 ms) | CPU | 1571.0 | 2387.6 | 392.8 | 19.55 | 1.00× | 607.2 / 60.7% |
| `leo` | 30720 (4.00 ms) | **OpenCL** | **117.6** | **268.4** | **29.4** | **261.18** | **13.36×** | **970.6 / 97.1%** |
| `leo` | 61440 (8.00 ms) | CPU | 3459.6 | 4894.7 | 432.5 | 17.76 | 1.00× | 567.5 / 56.8% |
| `leo` | 61440 (8.00 ms) | **OpenCL** | **203.5** | **536.3** | **25.4** | **301.91** | **17.00×** | **974.6 / 97.5%** |
| `leo` | 131072 (17.07 ms) | CPU | 6953.4 | 7951.5 | 407.4 | 18.85 | 1.00× | 592.6 / 59.3% |
| `leo` | 131072 (17.07 ms) | **OpenCL** | **418.9** | **668.6** | **24.5** | **312.88** | **16.60×** | **975.5 / 97.5%** |
| `multi-leo` | 7680 (1.00 ms) | CPU | 847.9 | 1404.8 | 847.9 | 9.06 | 1.00× | 152.1 / 15.2% |
| `multi-leo` | 7680 (1.00 ms) | **OpenCL** | **112.1** | **360.8** | **112.1** | **68.52** | **7.57×** | **887.9 / 88.8%** |
| `multi-leo` | 30720 (4.00 ms) | CPU | 3264.0 | 4110.1 | 816.0 | 9.41 | 1.00× | 184.0 / 18.4% |
| `multi-leo` | 30720 (4.00 ms) | **OpenCL** | **240.5** | **822.9** | **60.1** | **127.74** | **13.57×** | **939.9 / 94.0%** |
| `multi-leo` | 61440 (8.00 ms) | CPU | 6655.6 | 10420.0 | 831.9 | 9.23 | 1.00× | 168.1 / 16.8% |
| `multi-leo` | 61440 (8.00 ms) | **OpenCL** | **474.2** | **774.9** | **59.3** | **129.56** | **14.04×** | **940.7 / 94.1%** |
| `multi-leo` | 131072 (17.07 ms) | CPU | 14158.8 | 17195.8 | 829.6 | 9.26 | 1.00× | 170.4 / 17.0% |
| `multi-leo` | 131072 (17.07 ms) | **OpenCL** | **964.4** | **1565.4** | **56.5** | **135.91** | **14.68×** | **943.5 / 94.3%** |

### 2.2 Canal realista com fading Rician (`tdl=ntn-tdl-d` 4 taps + Farrow + Doppler + FSPL + AWGN `σ = 0.005`)

Executado via `./build/channel_engine_cpp/bench_channel_engine --tdl-profile ntn-tdl-d`:

| Modo | Bloco (`cf32` / ms) | Backend | Média (µs) | p99 (µs) | µs/1 ms | Throughput (Msps) | Speedup | Margem (µs / %) |
| :--- | :---: | :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| `leo` | 7680 (1.00 ms) | CPU | 428.7 | 490.1 | 428.7 | 17.91 | 1.00× | 571.3 / 57.1% |
| `leo` | 7680 (1.00 ms) | **OpenCL** | **56.7** | **41.5** | **56.7** | **135.43** | **7.56×** | **943.3 / 94.3%** |
| `leo` | 30720 (4.00 ms) | CPU | 1610.3 | 2053.2 | 402.6 | 19.08 | 1.00× | 597.4 / 59.7% |
| `leo` | 30720 (4.00 ms) | **OpenCL** | **105.0** | **268.9** | **26.2** | **292.65** | **15.34×** | **973.8 / 97.4%** |
| `leo` | 61440 (8.00 ms) | CPU | 3168.2 | 3533.8 | 396.0 | 19.39 | 1.00× | 604.0 / 60.4% |
| `leo` | 61440 (8.00 ms) | **OpenCL** | **179.0** | **368.2** | **22.4** | **343.22** | **17.70×** | **977.6 / 97.8%** |
| `leo` | 131072 (17.07 ms) | CPU | 6833.0 | 7535.3 | 400.4 | 19.18 | 1.00× | 599.6 / 60.0% |
| `leo` | 131072 (17.07 ms) | **OpenCL** | **299.4** | **1377.4** | **17.5** | **437.82** | **22.82×** | **982.5 / 98.2%** |
| `multi-leo` | 7680 (1.00 ms) | CPU | 841.4 | 978.2 | 841.4 | 9.13 | 1.00× | 158.6 / 15.9% |
| `multi-leo` | 7680 (1.00 ms) | **OpenCL** | **69.4** | **245.2** | **69.4** | **110.69** | **12.13×** | **930.6 / 93.1%** |
| `multi-leo` | 30720 (4.00 ms) | CPU | 3232.6 | 3663.1 | 808.2 | 9.50 | 1.00× | 191.8 / 19.2% |
| `multi-leo` | 30720 (4.00 ms) | **OpenCL** | **201.6** | **602.0** | **50.4** | **152.37** | **16.03×** | **949.6 / 95.0%** |
| `multi-leo` | 61440 (8.00 ms) | CPU | 6427.0 | 6856.0 | 803.4 | 9.56 | 1.00× | 196.6 / 19.7% |
| `multi-leo` | 61440 (8.00 ms) | **OpenCL** | **345.4** | **1774.9** | **43.2** | **177.88** | **18.61×** | **956.8 / 95.7%** |
| `multi-leo` | 131072 (17.07 ms) | CPU | 13941.4 | 14850.6 | 816.9 | 9.40 | 1.00× | 183.1 / 18.3% |
| `multi-leo` | 131072 (17.07 ms) | **OpenCL** | **626.4** | **1904.3** | **36.7** | **209.24** | **22.26×** | **963.3 / 96.3%** |

Em `multi-leo` com `NTN-TDL-D`, o OpenCL 3.0 mantém **margem > 93%** frente ao prazo de 1 ms em todos os tamanhos de bloco (atingindo **22.82× / 437.82 Msps** em `leo` e **22.26× / 209.24 Msps** em `multi-leo`), enquanto a CPU AVX2 opera com apenas **15.9%–19.7%** de margem.

---

## 3. Marco 5 — Handover Inter-Satélite XnAP Real (`PCI=1 → PCI=2`) sobre ISL

### 3.1 Evolução Validada do Marco 5 (M5-v1 → M5-v3)

| Iteração | Configuração | Ping (10 Hz) | HIT (Plano de Usuário) | Controle (`HO Req → UECtxtRel`) | `XnAP Prep` | `RRC re-estab.` | `SNR_DL` (dB) | `CQI` / `DL_MCS` / `PUSCH_SINR` | `sample_slip` |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **M5-v1** | Baseline pré-fix `epoch_hfn`, canal limpo (`--sat-sep-s 6`, rampa `0.8 s`) | 378/400 (5.5%) | `2590.9 ms` (`seq 90–109`) | `739.5 ms` (`818.8 ms` desde WS) | `21.3 ms` | **1** (`otherFailure`, `339.1 ms`) | sem AWGN | `15` / — / — | **0** |
| **M5-v2** | Pós-fix `epoch_hfn` + `--cont-fo-comp 3` + rampa `0.25 s`, canal limpo | 399/400 (0.25%) | **`747.2 ms`** | `382.6 ms` | — | **0** | sem AWGN | `15` / — / — | **0** |
| **M5-v3 (final)** | **3GPP TR 38.821/38.811 `rural`, `SNR_zenith=14.5 dB`, `NTN-TDL-D` Rician 4 taps, extrapolação zero-lag (`--ta-margin-us 3.0`, `T_START_S=35`, `SAT_SEP_S=14`)** | **498/500 (0.4%)** | **`802.1 ms`** (`seq 90–91`) | **`322.8 ms`** (`360.9 ms` desde WS) | **`14.4 ms`** | **0** | **`12.85 → 10.07`** | **`7–8` / `3–5` / `-12.8..13.6 dB`** | **0** |

Redução total do HIT de **−69.0%** (`2590.9 ms → 802.1 ms`) mesmo após introduzir orçamento de enlace rural e desvanecimento Rician 4-taps `NTN-TDL-D`, preservando `0 RRC re-establishment` e `sample_slip = 0`.

### 3.2 Duas Descobertas de Engenharia que Viabilizaram o Resultado

1. **Eliminação da sobrescrita de `epoch_hfn` no OAI UE (`M5-v1 → M5-v2`):**
   - No M5-v1, o `gNB2` embutia no `HandoverRequestAcknowledge` uma efeméride com `epoch_sfn` no passado relativo ao SFN corrente do alvo. No OAI UE (`configure_ntn_ta()` em `config_ue.c`), isso incrementava `epoch_hfn` (+10,24 s), que posteriormente sobrescrevia a PHY ao decodificar o `SIB1` pós-HO (`fapi_nr_ue_l1.c`), derrubando o UL e gerando `RLC max RETX` na SRB1 (`RRC re-establishment`).
   - **Correção (sem tocar em `ocudu/` ou `openairinterface5g/`):** aumentar `si_period` do SIB19 de `16` para `64` em `configs/ocudu/gnb_ntn_leo_m5_sat{1,2}.yml` e sincronizar o disparo em [ho_trigger.py](../ran/ho_trigger.py) para enviar `trigger_handover` somente quando o `gNB2` publica `epoch_sfn` futuro (`cur_sfn=463, epoch_sfn=513`, `+50 frames` no M5-v3). Combinado com `--cont-fo-comp 3`, `HO_RAMP_LEAD_MS=60` e rampa cosseno de `0.25 s`, o `RRC re-establishment` caiu para **0**.

2. **Extrapolação zero-lag na órbita descendente para evitar `PRACH ta < 0` (`M5-v3`):**
   - Sob órbita descendente (`T_START_S=35..65`), a rampa linear interna de `100 ms` entre amostras de telemetria (`[t_k, t_k+100 ms]`) gerava um atraso sistemático na curva de delay de `channel_engine_cpp`, fazendo o PRACH do UE chegar adiantado (`ta < 0`) no `gNB1` — sendo silenciosamente descartado pela guarda `delay < max_delay_samples * 0.8` em `prach_detector_generic_impl.cpp` (e consequentemente derrubando o UE para `IDLE` e `Error decoding PBCH!`).
   - **Correção:** implementação de `compute_zero_lag_target()` em [dynamic_leo_dsp.hpp](../channel_engine_cpp/include/dynamic_leo_dsp.hpp) (snap imediato na 1ª amostra e extrapolação de 1 passo à frente + flag opcional `--ta-margin-us 3.0`) e ajuste de `occ_factor` de UL de `0.20` para `0.35` em [main.cpp](../channel_engine_cpp/src/main.cpp). No M5-v3, o PRACH em `PCI=2` foi detectado na primeira tentativa com `ta=5.47 us`, `metric=9.5`, `power_dB=-40.56 dB`.

### 3.3 Cronologia Completa do Handover Final (`M5-v3`, Timestamps Reais)

Origem `t = 0.0 ms`: envio do comando WebSocket `trigger_handover` em **`2026-12-28T12:43:09.372151 UTC`** (`1798461789.3721514`, [ho_events.json](/tmp/ntn5g/ho_events.json)).

| Timestamp (UTC) | `Δt` (ms) | Camada / Protocolo | Origem → Destino | Evento (fonte real) |
| :--- | :---: | :--- | :--- | :--- |
| `12:43:09.332748` | `-39.4` | ICMP (UP) | `oaitun_ue1` ↔ `10.53.1.2` | Último ping antes do HIT (`icmp_seq=89`, `rtt=103 ms`) |
| `12:43:09.372151` | `0.0` | WS (`:8001`) | `ho_trigger.py` → `gNB1` | `trigger_handover` (`rnti=0x460f`, `PCI 1→2`, `cur_sfn=463`, `epoch_sfn=513`) |
| `12:43:09.410252` | `+38.1` | **XnAP** (`38422`) | `gNB1` → `gNB2` | `Tx PDU: HandoverRequest` |
| `12:43:09.412769` | `+40.6` | **XnAP** (ISL) | `gNB1` → `gNB2` | `Rx PDU: HandoverRequest` (`target cell_id=0x670000`) |
| `12:43:09.420558` | `+48.4` | CU-CP | `gNB2` | `ue=0 c-rnti=0x4616: UE created` |
| `12:43:09.421237` | `+49.1` | **XnAP** (`38422`) | `gNB2` → `gNB1` | `Tx PDU: HandoverRequestAcknowledge` |
| `12:43:09.423693` | `+51.5` | **XnAP** (ISL) | `gNB2` → `gNB1` | `Rx PDU: HandoverRequestAcknowledge` |
| `12:43:09.423812` | `+51.7` | **RRC** (SRB1 DL) | `gNB1` → `OAI UE` | `DCCH DL rrcReconfiguration` (`reconfigurationWithSync`) |
| `12:43:09.424649` | `+52.5` | **XnAP** (`38422`) | `gNB1` → `gNB2` | `Tx PDU: SNStatusTransfer` (**`XnAP Prep = 14.4 ms`**) |
| `12:43:09.427037` | `+54.9` | **XnAP** (ISL) | `gNB1` → `gNB2` | `Rx PDU: SNStatusTransfer` (`16.8 ms` desde `gNB1 Tx HO Req`) |
| `12:43:09.471056` | `+98.9` | Canal OpenCL | `ho_trigger.py` → `channel_engine` | Criação de `ho_ramp_start` → rampa cosseno `0.25 s` (`+98.9 → +348.9 ms`) |
| `12:43:09.651201` | `+279.0` | **PHY / PRACH** | `OAI UE` → `gNB2` | Preâmbulo `idx=15` em `PCI=2` (`ta=5.47 us`, `metric=9.5`, `power_dB=-40.56`) |
| `12:43:09.720170` | `+348.0` | **RRC** (SRB1 UL) | `OAI UE` → `gNB2` | `DCCH UL rrcReconfigurationComplete` (`c-rnti=0x4616`) |
| `12:43:09.720240` | `+348.1` | **NGAP** (ISL) | `gNB2` → `Open5GS AMF` | `Tx PDU: PathSwitchRequest` |
| `12:43:09.730774` | `+358.6` | **NGAP** (ISL) | `Open5GS AMF` → `gNB2` | `Rx PDU amf_ue=3: PathSwitchRequestAcknowledge` (`10.5 ms` RTT) |
| `12:43:09.730792` | `+358.6` | **XnAP** (`38422`) | `gNB2` → `gNB1` | `Tx PDU: UEContextRelease` |
| `12:43:09.733042` | `+360.9` | **XnAP** (ISL) | `gNB2` → `gNB1` | `Rx PDU: UEContextRelease` (**controle = `322.8 ms`**) |
| `12:43:09.795311` | `+423.2` | F1AP | `DU` → `CU-CP` (`gNB1`) | `UEContextReleaseComplete` |
| `12:43:10.134883` | `+762.7` | ICMP (UP) | `oaitun_ue1` ↔ `10.53.1.2` | Retomada do ping 10 Hz (`icmp_seq=92`, `rtt=594 ms`, **`HIT = 802.1 ms`**) |

*Adaptação de enlace observada em `gnb2_stdout.log` (célula `PCI=2`, `rnti=0x4616`, pós-HO):*
- `cqi=8, dl_mcs=11 → 5 → 4 → 3` (BLER DL reduzindo de `76% → 25% → 21% → 8%`);
- `pusch_sinr=13.3 → 13.1 → 12.4 → 11.1 dB`, `ul_mcs=12 → 10 → 8 → 7` (BLER UL reduzindo de `10% → 0%`).
- No CSV consolidado (`logs/m5_handover_telemetry.csv`, 498 linhas, 15 colunas; 373 linhas com métricas MAC/PHY ativas): `CQI ∈ {7, 8}` (`187` / `186`), `DL_MCS ∈ {3, 4, 5}` (`90` / `150` / `133`), `PUSCH_SINR ∈ [-12.8, 13.6] dB`, `UL_MCS ∈ [0, 12]`, `SNR_DL = 12.59 → 12.04 dB` (SAT1 pré-HO) → **`12.85 → 10.07 dB`** (SAT2 pós-HO).
- `oaiue_stdout.log` confirma `0` ocorrências de `max RETX` / `re-establishment`, `Initial sync successful, PCI: 2` (`+160.2 ms` internos), `4-Step RA procedure succeeded` (`+266.2 ms` internos) e **12/12** atualizações SIB19 aceitas em ambos os satélites.

---

## 4. Figuras Geradas (`docs/figures/`, PNG 300 DPI + PDF vetorial)

1. **Comparação de RTT (M1–M4):** [fig1_rtt_comparison.png](figures/fig1_rtt_comparison.png) | [PDF](figures/fig1_rtt_comparison.pdf)
2. **Passagem LEO Dinâmica (M3B):** [fig2_leo_pass_m3.png](figures/fig2_leo_pass_m3.png) | [PDF](figures/fig2_leo_pass_m3.pdf)
3. **Cruzamento Dual-Satélite (M4):** [fig3_dualsat_crossover_m4.png](figures/fig3_dualsat_crossover_m4.png) | [PDF](figures/fig3_dualsat_crossover_m4.pdf)
4. **Benchmark CPU vs. OpenCL 3.0:** [fig4_cpu_vs_opencl.png](figures/fig4_cpu_vs_opencl.png) | [PDF](figures/fig4_cpu_vs_opencl.pdf)
5. **Handover XnAP NTN-TDL-D Rural (M5-v3):** [fig5_handover_m5.png](figures/fig5_handover_m5.png) | [PDF](figures/fig5_handover_m5.pdf)

Script gerador: [plot_results.py](../scripts/plot_results.py) (`--only-fig5` para regenerar apenas a Figura 5).
