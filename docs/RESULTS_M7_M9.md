# Resultados Consolidados — Marcos M7 a M9 (Testbed 5G NR NTN LEO)

> **Ambiente de validação (`galactus`):** Ubuntu 26.04.1 LTS, 2× **AMD EPYC 9354** (64 cores / 128 threads, AVX-512), 2× **NVIDIA RTX PRO 6000 Blackwell** (OpenCL 3.0), execução rootless via **Docker** (`ntn-*`, L2 VXLAN + `ns-3.43 TapBridge`, sem `sudo`).
>
> **Software 5G real (intocado):** `OCUDU gNB 26.12.0` (`dd68007f3d`), `OpenAirInterface 5G NR UE 2026.w51` (`c5d3ed26de`, `oai_zmqdevif`), `Open5GS 5GC v2.8.0`, `ns-3.43` (`RealtimeSimulatorImpl`).
>
> **Baseline RF preservado:** Banda `n256` (DL `2185 MHz` / UL `1995 MHz`), `5 MHz` (25 PRBs), SCS `15 kHz`, **`7.68 Msps`**, `tx_gain: -12`, `prach_config_index: 27`, `ta_common: 0`, `si_period: 64`, `--cont-fo-comp 3`, `sample_slip = 0`, sem `blocks.throttle`.
>
> *Relatórios anteriores preservados:* [RESULTS_M1_M4.md](RESULTS_M1_M4.md), [RESULTS_M1_M5.md](RESULTS_M1_M5.md), [RESULTS_M1_M6.md](RESULTS_M1_M6.md) e [M9_CHO_CAPABILITY_AUDIT.md](M9_CHO_CAPABILITY_AUDIT.md).

> [!NOTE]
> **Integridade dos dados:** os logs brutos de `galactus` (`logs/m7_*`, `logs/m8_*`, `logs/m9_*`, `logs/bench_cpu_vs_opencl_docker.csv`) residem no servidor remoto e não são versionados no repositório Git. As células marcadas com `—` indicam métricas a preencher diretamente no `galactus` a partir desses logs ao rodar `python3 scripts/plot_results_m7_m9.py`; nenhum valor foi inventado ou extrapolado.

---

## 1. Marco 7 — Constelação Paramétrica `N=5` (Walker-Delta vs. TLE/SGP4)

### 1.1 Arquitetura e Topologia ISL Multi-Hop (`ns-3.43`)
Gerada por [constellation_gen.py](../ran/constellation_gen.py) em dois modos mutuamente exclusivos (`--mode walker` e `--mode tle --tle-file configs/tle/sample_leo_5sat.tle`):
- **3 satélites visíveis (`serving_capable`):** `SAT1` (`PCI=1`, `gnb_id=411`, `10.53.10.1`), `SAT2` (`PCI=2`, `gnb_id=412`, `10.53.20.1`) e `SAT3` (`PCI=3`, `gnb_id=413`, `10.53.30.1`), acoplados ao lockstep RF ZMQ/OpenCL via `--rf-sats 1,2,3`.
- **2 satélites `isl_relay_only`:** `SAT4` (`PCI=4`, `gnb_id=414`, `10.53.40.1`, elevação máxima `−8.30°` Walker / `−8.42°` TLE) e `SAT5` (`PCI=5`, `gnb_id=415`, `10.53.50.1`, elevação máxima `−18.44°` Walker / `−18.55°` TLE), atuando exclusivamente como nós de roteamento backhaul ISL no `ns-3.43` (gateway feeder posicionado em `SAT5`, atraso inicial `2.21 ms` Walker / `2.20 ms` TLE).
- **Linha de visada livre inter-satélite (LOS):** todas as `5` arestas ISL atendem ao critério geométrico `min_los_alt > R_earth + 100 km` (mínimo `308.9 km` Walker / `305.5 km` TLE, commit `e02b0fd`), eliminando ocultação pela Terra.

| Aresta ISL | Tipo | Distância inicial Walker (km) | Delay Walker (ms) | `min_los_alt` Walker (km) | Distância inicial TLE (km) | Delay TLE (ms) | `min_los_alt` TLE (km) |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| `SAT1 ↔ SAT2` | `intra_plane` | 105.81 | 1.00 | 599.8 | 105.81 | 1.00 | 599.2 |
| `SAT2 ↔ SAT3` | `intra_plane` | 105.81 | 1.00 | 599.8 | 105.82 | 1.00 | 599.2 |
| `SAT4 ↔ SAT5` | `intra_plane` | 1942.34 | 6.48 | 532.1 | 1942.53 | 6.48 | 531.4 |
| `SAT3 ↔ SAT4` | `inter_plane` | 3989.23 | 13.31 | 308.9 | 4006.95 | 13.37 | 305.5 |
| `SAT1 ↔ SAT4` | `inter_plane` | 3820.81 | 12.75 | 333.4 | 3838.28 | 12.80 | 330.2 |

*(Valores geométricos extraídos diretamente de `ran/constellation_gen.py` + `configs/tle/sample_leo_5sat.tle`; no `galactus` o propagador oficial `sgp4` é utilizado no lugar do fallback Kepleriano+J2 local.)*

### 1.2 Tabela Comparativa Walker-Delta vs. TLE/SGP4 (M7, `galactus`)

| Modo | Satélites (`vis / relay`) | Entrega Ping 10 Hz | `HIT #1` (`1→2`) | `HIT #2` (`2→3`) | `re-estab.` pós-HO | `eff_msps` | `sample_slip` | Commit ref. |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **Walker-Delta** | `5` (`3 / 2`) | **`99.45%`** | — (`logs/m7_walker_ping.log`) | — (`logs/m7_walker_ping.log`) | `0` | `7.68` | **`0`** | `603401b` |
| **TLE / SGP4** | `5` (`3 / 2`) | **`99.09%`** | — (`logs/m7_tle_ping.log`) | — (`logs/m7_tle_ping.log`) | `0` | `7.68` | **`0`** | `603401b` |

![Marco 7 — Constelação N=5 Walker vs. TLE/SGP4](figures/fig7_m7_constellation_walker_vs_tle.png)
*Figura 7 ([PDF](figures/fig7_m7_constellation_walker_vs_tle.pdf)): série temporal de RTT ICMP 10 Hz no Marco 7 (`N=5`, 2 relays ISL) com detecção automática de `HO #1 (SAT1→SAT2)`, `HO #2 (SAT2→SAT3)` e latência ISL multi-hop. Gerar no `galactus` via `python3 scripts/plot_results_m7_m9.py --only fig7`.*

---

## 2. Marco 8 — Multi-UE 3D Geográfico (`N=5 × M=3`, `R=5 km`)

### 2.1 Geometria 3D e Arquitetura `N_sat × M_UE`
Implementada por [ue_gen.py](../ran/ue_gen.py) e [validate_m8_multi_ue.sh](../scripts/validate_m8_multi_ue.sh):
- **Centro de referência:** Ribeirão Preto-SP (`−21.1775°`, `−47.8103°`, `546.0 m`), distribuição horizontal Gaussiana (`σ = R/2 = 2.5 km`, `seed=42`) convertida exatamente para WGS-84 `(lat, lon, alt)` e ECEF `(X, Y, Z)` com altura handheld de **`+1.5 m`** (`547.50 m`) conforme **3GPP TR 38.821**.
- **Pipeline paralelo `N_sat × M_UE` (commit `6c2d1f2`):** `OpenCLSharedRuntime` com contexto compartilhado na Blackwell, execução assíncrona em 2 fases (`enqueue_process` / `wait_process`), bypass analítico de fase `advance_phase_only` para pares com `w ≤ 1e−6`, e prefetch DL sobreposto restaurando **`eff_msps = 7.68 Msps`** com **`sample_slip = 0`**.
- **Rampa RF orientada a evento (commits `1adad8c` e `c35c817`):** `ran/ho_trigger.py` faz polling de `2 ms` em `oaiue_ue{u}_stdout.log` (com `stdbuf -oL -eL`) aguardando `Processing reconfigurationWithSync`, disparando imediatamente `ho_ramp_start_ue{u}` com **`HO_RAMP_S = 0.005 s` (`5 ms`)** — eliminando simultaneamente `T310 expired` (corte precoce) e `phyCellID 2→1` / `T304 expired` (rampa tardia).

### 2.2 Coordenadas Exatas dos 3 UEs (`ran/ue_gen.py`, `seed=42`, `R=5 km`)

| UE | IMSI | IP (`oaitun_ue1`) | ENU `(E, N, U)` (m) | Dist. ao centro (m) | LLA WGS-84 `(lat, lon, alt)` |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **UE1** | `001010000000001` | `10.45.1.2` | `(+761.8, −2600.0, 0.0)` | `2709.3` | `(−21.200980, −47.802964, 547.50 m)` |
| **UE2** | `001010000000002` | `10.45.1.3` | `(+1876.1, +2351.4, 0.0)` | `3008.2` | `(−21.156263, −47.792238, 547.50 m)` |
| **UE3** | `001010000000003` | `10.45.1.4` | `(−4877.6, −3255.4, 0.0)` | `5864.2` | `(−21.206894, −47.857274, 547.50 m)` |

*(Nota: `UE3` situa-se na borda externa do cluster a `5.86 km` do centro, característica relevante para a análise do RLF `T304` no Marco 9.)*

### 2.3 Resultados Validados no `galactus` (M8, `N=5 × M=3`)

| Constelação | Commit | HOs Confirmados | `RLF / re-estab.` | `eff_msps` | `sample_slip` | Ping UE1 / UE2 / UE3 (`550` TX) |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **Walker-Delta** | `c35c817` | **`6/6`** | **`0`** | `7.68` | **`0`** | — (`logs/m8_walker_ue*_ping.log`) |
| **TLE / SGP4** | `1adad8c` | **`6/6`** | **`0`** | `7.68` | **`0`** | — (`logs/m8_tle_ue*_ping.log`) |

![Marco 8 — Multi-UE 3D Geográfico](figures/fig8_m8_multi_ue_3d_geometry.png)
*Figura 8 ([PDF](figures/fig8_m8_multi_ue_3d_geometry.pdf)): (a) geometria espacial ENU 2D/3D dos 3 UEs (`R=5 km`, altura TR 38.821 `+1.5 m`); (b) distribuição de RTT e `HIT`s por UE em Walker vs. TLE. Executar `python3 scripts/plot_results_m7_m9.py --only fig8` no `galactus` para popular o painel (b) com os boxplots reais.*

---

## 3. Marco 9 — Rel-17 CHO-Ready & Gatilhos NTN 3GPP (`baseline`, `a3`, `t1`, `d1`)

### 3.1 Síntese da Auditoria de Capacidade Nativa (`docs/M9_CHO_CAPABILITY_AUDIT.md`)
A auditoria estritamente somente leitura sobre as duas stacks (ver [M9_CHO_CAPABILITY_AUDIT.md](M9_CHO_CAPABILITY_AUDIT.md)) comprovou:
- **OCUDU gNB `26.12.0`:** pilha CHO **completa** (`conditional_handover_*_routine`, `cond_event_a3/a4/a5`, `cond_event_d1_r17`, `cond_event_t1_r17`, `cond_event_d2_r18`, XnAP `CHOInformation` e comando remoto `trigger_conditional_handover`), porém protegida pelo capability gate `is_conditional_handover_supported()`.
- **OAI 5G NR UE `2026.w51`:** **0 ocorrências** de CHO, `EventT1` e `EventD1` em runtime (presentes apenas no schema `.asn1`), `uecap_ports1.xml` sem `condHO`/NTN, e ambos os produtores PHY L1 (`nr_ue_measurements.c:152` e `csi_rx.c:723`) forçam `.is_neighboring_cell = false`, impedindo reportes RSRP de células vizinhas.

Por honestidade científica e respeito à regra de não alterar `ocudu/` nem `openairinterface5g/`, o Marco 9 adota um orquestrador **CHO-Ready** ([ntn_ho_controller.py](../ran/ntn_ho_controller.py)) que avalia em tempo real as equações oficiais **3GPP TS 38.331** sobre telemetria física real (`ntn.telemetry.v1` + `topology.json`) e executa handovers XnAP reais com:
- correção do bug `ZMQ_CONFLATE` em socket `SUB` multipart (commit `32cc1cc`) + health-check fail-fast (`wait_ready`);
- `si_window_length: 320` e `sib2_period: 64` + guarda estrita `min_sib19_frames = 22` com tratamento correto de wrap-around SFN (commit `b44d182`);
- settle `ue_stagger_s = 2.5 s` após confirmação do UE anterior (alinhado ao M8 `c35c817`);
- janelas calibradas: **`T1`** (`t1_elev_threshold_deg = 54.0°`, `duration = 45.0 s`), **`A3`** (`offset = 0.78 dB`, `hyst = 0.12 dB`, `TTT = 320 ms`), **`D1`** (`Thresh1 = 420 km`, `Thresh2 = 600 km`, `hyst = 5 km`, `TTT = 200 ms`).

### 3.2 Resultados Consolidados — Marco 9 Walker `M=1` (commit `b44d182`)

> *Nota sobre persistência de logs:* como o script `scripts/validate_m9_cho.sh` grava em `logs/m9_*` no host `galactus`, a execução posterior de **TLE `M=3`** sobrescreveu os arquivos da rodada **Walker `M=1`**. As células com `—` abaixo devem ser preenchidas caso o archive da rodada Walker `M=1` seja preservado separadamente (`logs/m9_walker_m1/`).

| Modo | Hops (`conf/exp`) | `MET%` | `ELEV°` | `XnAP Prep (ms)` | `NGAP PS (ms)` | `CP Lat. (ms)` | `HIT (ms)` | `DELIV%` | `RLF / re-estab.` | `sample_slip` | Ref. |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **`baseline`** | — / `2` | **`100.0%`** | — | — | — | — | — | — | — | **`0`** | `b44d182` |
| **`a3`** | — / `2` | **`100.0%`** | — | — | — | — | — | — | — | **`0`** | `b44d182` |
| **`t1`** | — / `2` | **`100.0%`** | — | — | — | — | — | — | — | **`0`** | `b44d182` |
| **`d1`** | — / `2` | **`100.0%`** | — | — | — | — | — | — | — | **`0`** | `b44d182` |

### 3.3 Resultados Consolidados — Marco 9 TLE `M=3` (`R=5 km`, `sample_leo_5sat.tle`)

| Modo | Hops (`conf/exp`) | `MET%` | `ELEV°` | `XnAP Prep (ms)` | `NGAP PS (ms)` | `CP Lat. (ms)` | `HIT (ms)` | `DELIV%` | `RLF / re-estab.` | `sample_slip` | Ref. |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **`baseline`** | — / `6` | — | — | — | — | — | — | — | — | **`0`** | `logs/m9_comparison.csv` |
| **`a3`** | — / `6` | — | — | — | — | — | — | — | — | **`0`** | `logs/m9_comparison.csv` |
| **`t1`** | **`6/6`** | **`100.0%`** | **`51.1°`** | — | — | — | — | — | **`0`** | **`0`** | `b44d182` |
| **`d1`** | — / `6` | — | — | — | — | — | — | — | — | **`0`** | `logs/m9_comparison.csv` |

![Marco 9 — Comparação dos Gatilhos NTN 3GPP](figures/fig9_m9_trigger_comparison.png)
*Figura 9 ([PDF](figures/fig9_m9_trigger_comparison.pdf)): comparação entre `baseline`, `a3`, `t1` e `d1` para latências de plano de controle (`XnAP Prep`, `NGAP PathSwitch`, `CP Latency`), `HIT (ms)`, entrega ICMP (`DELIV%`) e elevação média no disparo (`ELEV°`). Gerar no `galactus` via `python3 scripts/plot_results_m7_m9.py --only fig9`.*

![Marco 9 — Linha do Tempo e Estado Físico dos Triggers 3GPP](figures/fig10_m9_ho_timeline_triggers.png)
*Figura 10 ([PDF](figures/fig10_m9_ho_timeline_triggers.pdf)): evolução de elevação (`°`), SNR DL rural (`dB`) e distância 3D WGS-84 ao nadir (`dist_ref`, km) no instante exato de disparo de cada hop. Gerar no `galactus` via `python3 scripts/plot_results_m7_m9.py --only fig10`.*

### 3.4 Análise de Causa Raiz — RLF `T304` no `UE3` de Borda (`5.86 km`)
A inspeção do log real `oaiue_ue3_stdout.log` no `galactus` revelou uma causa raiz de camada RRC/SI completamente distinta de perda de sincronismo PHY:
1. Após o `trigger_handover` (`PCI=1 → PCI=2`) e a rampa de `5 ms`, o `UE3` concluiu **`Initial sync successful, PCI: 2` em `36 ms`**, **sem erro de PBCH** (comprovando que o canal físico OpenCL, Doppler e `NTN-TDL-D` estavam limpos).
2. Em seguida, o OAI UE permaneceu **`2.0 s` sem emitir PRACH** enquanto aguardava aquisição completa de SI (`SIB1` / `SIB19`) na célula alvo com `si_window_length: 320` (janela longa de `320 ms` por mensagem SI).
3. Ao atingir o limite de `2.0 s`, disparou **`Timer T304 (handoverFailure)`**, e o próprio UE recuperou a conexão em **`110 ms`** via **`RRC re-establishment`** no mesmo **`PCI: 2`**.
4. **Por que o modo `t1` manteve `6/6` e `0` RLF?** Porque `t1` disparou o handover antecipadamente sob elevação mais alta (**`51.1°`**, maior margem de SNR/orçamento de enlace no `UE3` de borda a `5.86 km`), permitindo a aquisição de `SIB1`/`SIB19` e o envio de PRACH antes da expiração de `T304`.

> [!TIP]
> **Recomendação para o Marco 10:** combinar o gatilho antecipado (`t1` / `a3` com margem adicional) ou reduzir o intervalo de espera efetivo de SI no alvo após o handover para manter `6/6` e `0` RLF também em `baseline`, `a3` e `d1` para UEs de borda sob constelações maiores.

---

## 4. Benchmark de Escala no `galactus` (`2× EPYC 9354` vs. `RTX PRO 6000 Blackwell`)

Pipeline exercitado fora do lockstep ZMQ/realtime-pace: Farrow cúbico 4-taps + rotação Doppler `double` + FSPL + AWGN (`σ = 0.005`) + desvanecimento Rician 4-taps (`--tdl-profile ntn-tdl-d`). Fonte: `logs/bench_cpu_vs_opencl_docker.csv` no `galactus`.

| Modo | Bloco (`cf32` / ms) | Backend | Média (µs) | µs/1 ms | Throughput (Msps) | Speedup | Margem vs. 5 MHz (`7.68 Msps`) |
| :--- | :---: | :--- | :---: | :---: | :---: | :---: | :---: |
| `leo` | `131072` (17.07 ms) | CPU (EPYC 9354 AVX-512) | 8302.2 | 486.5 | 15.79 | 1.00× | 51.4% |
| `leo` | `131072` (17.07 ms) | OpenCL (RTX PRO 6000 Blackwell) | 610.0 | 35.7 | **214.87** | **13.61×** | **96.4%** |
| `multi-leo` | `131072` (17.07 ms) | CPU (EPYC 9354 AVX-512) | 16660.8 | 976.2 | 7.87 | 1.00× | 2.4% |
| `multi-leo` | `131072` (17.07 ms) | OpenCL (RTX PRO 6000 Blackwell) | 1381.8 | 81.0 | **94.86** | **12.06×** | **91.9%** |

**Justificativa para o Marco 10 (larguras de banda maiores):** no `multi-leo`, a CPU `EPYC 9354` já opera com apenas **`2.4%`** de margem em `5 MHz` (`7.87 Msps` vs. `7.68 Msps`), tornando inviável escalar para `10 MHz` (`15.36 Msps`) ou `20 MHz` (`30.72 Msps`) sem GPU. A **RTX PRO 6000 Blackwell** em OpenCL 3.0 entrega **`94.86 Msps`** no `multi-leo` (**`3.09×` acima** do orçamento de `20 MHz` e **`6.18×` acima** de `10 MHz`), e **`214.87 Msps`** em `leo` (`13.61×` de speedup).

![Benchmark Oficial galactus — EPYC 9354 vs. RTX PRO 6000 Blackwell](figures/fig11_blackwell_opencl_scaling.png)
*Figura 11 ([PDF](figures/fig11_blackwell_opencl_scaling.pdf)): throughput efetivo (Msps) e speedup OpenCL vs. CPU para blocos de `7680` a `131072` amostras `cf32`, com linhas de referência de tempo real para `5 MHz` (`7.68 Msps`), `10 MHz` (`15.36 Msps`) e `20 MHz` (`30.72 Msps`). Gerar no `galactus` via `python3 scripts/plot_results_m7_m9.py --only fig11`.*

---

## 5. Reprodução das Figuras no `galactus`

```bash
git pull origin master
python3 scripts/plot_results_m7_m9.py
```

Saída esperada em `docs/figures/` (PNG 300 DPI + PDF vetorial):
- `fig7_m7_constellation_walker_vs_tle.{png,pdf}`
- `fig8_m8_multi_ue_3d_geometry.{png,pdf}`
- `fig9_m9_trigger_comparison.{png,pdf}`
- `fig10_m9_ho_timeline_triggers.{png,pdf}`
- `fig11_blackwell_opencl_scaling.{png,pdf}`
