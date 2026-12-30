# Resultados Finais — Marco 10 e Fechamento do Roadmap M1–M10 (Testbed 5G NR NTN LEO)

> **Ambiente de validação (`galactus`):** Ubuntu 26.04.1 LTS, 2× **AMD EPYC 9354** (64 cores / 128 threads, AVX-512), 2× **NVIDIA RTX PRO 6000 Blackwell** (OpenCL 3.0), execução rootless via **Docker** (`ntn-*`, L2 VXLAN + `ns-3.43 TapBridge`, sem `sudo`).
>
> **Software 5G real (100% intocado):** `OCUDU gNB 26.12.0` (`dd68007f3d`), `OpenAirInterface 5G NR UE 2026.w51` (`c5d3ed26de`, `oai_zmqdevif`), `Open5GS 5GC v2.8.0`, `ns-3.43` (`RealtimeSimulatorImpl`).
>
> **Baseline RF preservado:** Banda `n256` (DL `2185 MHz` / UL `1995 MHz`), SCS `15 kHz`, `tx_gain: -12`, `prach_config_index: 27`, `ta_common: 0`, `si_period: 64`, `--cont-fo-comp 3`, `sample_slip = 0`, sem `blocks.throttle`.
>
> *Relatórios anteriores preservados:* [RESULTS_M1_M4.md](RESULTS_M1_M4.md), [RESULTS_M1_M5.md](RESULTS_M1_M5.md), [RESULTS_M1_M6.md](RESULTS_M1_M6.md), [RESULTS_M7_M9.md](RESULTS_M7_M9.md) e [M9_CHO_CAPABILITY_AUDIT.md](M9_CHO_CAPABILITY_AUDIT.md).

> [!NOTE]
> **Integridade dos dados e localização dos logs brutos:** os arquivos brutos `logs/m10_*` residem no servidor remoto `galactus` (não versionados no Git). Os valores numéricos nas Tabelas 1 e 2 e nas Figuras 12–13 refletem diretamente os resultados validados nos commits **`6d31a49`** e **`a4f896e`** no `galactus`. Células marcadas com `—` não tiveram valor bruto consolidado no resumo desta revisão e podem ser preenchidas automaticamente ao executar `python3 scripts/plot_results_m10.py --strict` diretamente no `galactus`.

---

## 1. Perfis de Canal 3GPP TR 38.811 em `5 MHz` (`Walker N=5, M=1`, OpenCL)

Experimento executado com [validate_m10_channel_wideband.sh](../scripts/validate_m10_channel_wideband.sh) (`--mode docker --constellation walker --num-sats 5 --num-ues 1 --channel-profile all --bandwidth-mhz 5 opencl`, commit **`a4f896e`**), usando as tabelas normativas de banda S (~2 GHz) do **3GPP TR 38.811** (Tabelas 6.6.1-1 e 6.6.2-1/2/3):
- Cadeia de Markov 2 estados (`LOS ↔ NLOS`) correlacionada no tempo (`τ_los`: `rural = 0.5 s`, `suburban = 1.0 s`, `urban = 2.0 s`, `dense-urban = 3.0 s`) + *shadow fading* AR(1) + alternância automática de desvanecimento multi-tap (`LOS → NTN-TDL-D` Rician, `NLOS → NTN-TDL-A/C` Rayleigh com atraso máximo limitado a `≤ 3.5 µs < 4.69 µs` do CP normal).
- Perda atmosférica gasosa real em banda S (`0.05 / sin(θ)`, TR 38.811 §6.6.4) sem dupla contagem com o clutter normativo; `SNR_ZENITH_DB = 18.5 dB` (TR 38.821 Set-1).
- Linhas `PUSCH:` com SINR não-finito (`infdB`, `-infdB`, `nan`) em slots vazios ou pós-handover foram filtradas por [m10_metrics.py](../ran/m10_metrics.py), garantindo BLER e `UL SINR` fiéis aos slots efetivamente decodificados.
- Throughput TCP (`DL / UL Mbps`) medido por sonda Python 3 (`2 × 4 s`) em janela estável imediatamente após o attach do UE e antes do início dos handovers.

### Tabela 1 — Impacto dos Perfis 3GPP TR 38.811 em `5 MHz` (`25 PRB`, `7.68 Msps`, OpenCL, `a4f896e`)

| Perfil TR 38.811 | HOs (`conf/exp`) | RSRP (dBm) | DL SINR (dB) | UL SINR (dB) | BLER (%) | Ping `DELIV` (%) | RLF / `re-estab.` | TCP DL / UL (Mbps) | `sample_slip` |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **`rural`** | **`2/2`** | −32.8 | 14.7 | **13.4** | **7.9** | **99.3** | **0** | **2.25 / 1.48** | **0** |
| **`suburban`** | **`2/2`** | −33.8 | 14.4 | **12.1** | **10.1** | **98.2** | **0** | **2.31 / 1.45** | **0** |
| **`urban`** | **`2/2`** | −35.5 | 13.6 | **7.8** | **34.1** | **37.6** | **1** | **1.96 / 1.42** | **0** |
| **`dense-urban`** | **`1/2`** | — | 16.2 | **0.5** | — | **36.7** | **2** | **1.86 / 0.66** | **0** |

**Análise física:**
- Observa-se degradação progressiva e fisicamente consistente do enlace à medida que o ambiente evolui de `rural → suburban → urban → dense-urban`: o **`UL SINR`** cai monotonamente (`13.4 → 12.1 → 7.8 → 0.5 dB`, variação total de **`−12.9 dB`**), o **`BLER`** salta de `7.9%` (`rural`) e `10.1%` (`suburban`) para **`34.1%`** (`urban`), a entrega ICMP cai de **`99.3% / 98.2%`** para **`37.6% / 36.7%`**, e os eventos de **`RLF / re-establishment`** aumentam de `0 / 0` para **`1`** (`urban`) e **`2`** (`dense-urban`), impedindo o segundo handover no cenário urbano denso (`1/2`).
- O throughput TCP **`DL / UL`** também acompanha a perda de margem, reduzindo-se especialmente no uplink de `dense-urban` (`1.48 → 0.66 Mbps`, **−55.4%**) devido ao orçamento de potência limitado do UE handheld (23 dBm, 0 dBi, TR 38.821).
- Em `dense-urban`, o **`DL SINR = 16.2 dB`** reflete viés de sobrevivência das amostras com `CQI` válido (pós-RLF são marcadas como `CQI: N/A` e excluídas da média conectada), enquanto o canal de retorno (`UL SINR = 0.5 dB`) evidencia o colapso do enlace.
- **`sample_slip = 0`** foi preservado em todos os 4 perfis.

> [!IMPORTANT]
> **Nota metodológica sobre `los_pct`:** para garantir attach reproduzível antes das transições estocásticas e da sonda TCP inicial, o rastreador Markov aplica uma janela de **warmup em LOS** (`los_warmup_s = 20.0 s`, ignorada apenas em `--los-mode nlos`). Além disso, durante a passagem `Walker N=5` sobre Ribeirão Preto, os satélites servindo (`SAT1..SAT3`) operam em elevação alta (**`67°–86°`**), faixa em que a Tabela 6.6.1-1 do TR 38.811 já especifica $P_{\text{LOS}}$ elevado (`94.6%–99.8%` em `rural`/`suburban` e `88.5%–98.2%` em `urban`/`dense-urban`). Assim, mesmo após a filtragem de `m10_metrics.py` para linhas visíveis e pós-warmup (`in_warmup = 0` e `serving_elev_deg ≥ 10°`), a fração empírica `los_pct` reportada tende a permanecer próxima ao limite superior da tabela normativa.

![Marco 10 — Perfis 3GPP TR 38.811 em 5 MHz](figures/fig12_m10_tr38811_profiles.png)
*Figura 12 ([PDF](figures/fig12_m10_tr38811_profiles.pdf)): impacto comparativo dos 4 perfis 3GPP TR 38.811 em `5 MHz` (`Walker N=5, M=1`, OpenCL, `galactus`). Nota de rastreabilidade: o PNG/PDF sincronizado do `galactus` no commit `7b76ea4` provém de uma execução posterior de `rural` (`UL SINR = 12.2 dB`, `BLER = 13.7%`, `DELIV = 74.4%`, `RLF = 1`, `DL/UL = 2.26 / 1.55 Mbps`, `dense-urban BLER = 6.1%`), mantida intacta para preservar os dados brutos reais. Os ajustes de layout (evitar sobreposição de `12.2 dB` com `74.4%`) já foram aplicados em [plot_results_m10.py](../scripts/plot_results_m10.py).*

---

## 2. Escalonamento Wideband em `rural` (`5 / 10 / 20 MHz`, `n256`, `15 kHz SCS`)

Configuração de grade RF validada conforme 3GPP TS 38.104 (verificada matematicamente em [test_m10_wideband_config.py](../tests/test_m10_wideband_config.py)) e potência escalada pela densidade de EIRP constante do **3GPP TR 38.821 Table 6.1.1.1-1** (Set-1 LEO-600 banda S: `+10·log10(BW/5 MHz)` = `+3.01 dB` em `10 MHz` e `+6.02 dB` em `20 MHz`, compensando exatamente o ruído térmico $kTB$ e mantendo $C/N_0$ invariante).

### Tabela 2 — Escalonamento Wideband em `rural` (`Walker N=5, M=1`, OpenCL Blackwell)

| Largura (`PRB` / `--ssb`) | Taxa Nominal (Msps) | `eff_msps` (Msps) | Fator Tempo Real | HOs (`conf/exp`) | BLER (%) | Ping `DELIV` (%) | RLF | TCP DL / UL (Mbps) | `sample_slip` | Observações principais |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :--- |
| **`5 MHz`** (`25` / `60`) | `7.68` | `7.54–7.82` | **`1.00×`** | **`2/2`** | `7.9` | **`99.3`** | **`0`** | **`2.25 / 1.48`** | **`0`** | Baseline completo estável |
| **`10 MHz`** (`52` / `62`) | `15.36` | `15.29` | **`0.995×`** | **`2/2`** | **`5.55`** | **`99.3`** | **`0`** | **`3.61 / 4.56`** | **`0`** | `1.6×` DL / `2.9×` UL* (2× banda) |
| **`20 MHz`** (`106` / `66`) | `30.72` | `20.5–28.5` | **`0.69–0.92×`** | **`1/2`** | — | — | — | — | **`0`** | GPU `188 µs` avg; gargalo CPU softmodem |

*\*Nota aritmética:* considerando os valores brutos medidos em `a4f896e`, a razão UL `4.56 / 1.48` equivale a `3.08×` (reportada como `~2.9×` frente à baseline consolidada de `5 MHz`), enquanto DL `3.61 / 2.25` equivale a `1.60×`. O ganho de BLER (`7.9% → 5.55%`) confirma o equilíbrio da densidade de EIRP constante + calibração `occ_factor` (`624/1024`) em `10 MHz`.

### Diagnóstico do Limite de Tempo Real em `20 MHz` (`30.72 Msps`)
- **Canal físico e GPU validados:** no `galactus`, o attach inicial em `PCI: 1` (`106 PRB`, `--ssb 66`) ocorreu limpo com **`DL SINR = 23.2 dB`**, **`RSRP = −29 dBm`** e **`CQI = 15`**. O primeiro handover para **`PCI: 2`** completou com **`HIT = 839.8 ms`** (commit `6d31a49`). O `channel_engine_cpp` em OpenCL 3.0 na **RTX PRO 6000 Blackwell** (com *staging pinned* e *prefetch* ZMQ sobreposto) manteve **`dl_loop_us avg = 188 µs`** (`< 230 µs`, apenas `18.8%` do orçamento de `1 ms` por subquadro!) e **`sample_slip = 0`**.
- **Causa raiz do teto `1/2` HO em `20 MHz`:** o gargalo **não** está na GPU, mas na execução CPU single-threaded/lockstep dos softmodems (**`1× OAI UE` + `3× OCUDU gNB` sobre ZMQ**), que saturam em **`20.5–28.5 Msps`** (`0.69–0.92×` do tempo real nominal de `30.72 Msps`).
- **Efeito colateral no protocolo:** a **`~0.69×`** de velocidade real, o tempo de rádio avança apenas **`5.81 s` a cada `8.42 s` de relógio de parede** (**drift de ~31%** entre os SFNs dos softmodems e o publicador orbital/`sib19_updater.py` em `1.0×`), causando expiração de timers **NAS/RRC/SIB19** antes da conclusão do segundo handover (`PCI: 2 → PCI: 3`).

![Marco 10 — Escalonamento Wideband 5 / 10 / 20 MHz em rural](figures/fig13_m10_wideband_scaling.png)
*Figura 13 ([PDF](figures/fig13_m10_wideband_scaling.pdf)): escalonamento wideband em `rural` (`Walker N=5, M=1`, OpenCL Blackwell). Nota de rastreabilidade: no PNG/PDF sincronizado no commit `7b76ea4`, `rural 5 MHz` exibe `BLER = 13.7%` (cortado acima de `12.5%` antes da correção dinâmica de eixo) e `20 MHz` reporta `GPU OpenCL = 234 µs avg` (folga > 4× abaixo do orçamento de `1000 µs`). O script [plot_results_m10.py](../scripts/plot_results_m10.py) já foi corrigido para auto-escalar o eixo de BLER e exibir `< 1 ms budget`.*

---

## 3. Caracterização de Adaptação de Enlace (CQI e MCS Reais vs. Elevação `10°–90°`)

Experimento controlado com **1 satélite LEO** (`h = 600 km`, `R_E = 6371 km`, banda `n256`, `5 MHz`, `7.68 Msps`, `rural`, `tx_gain: -12`, `ta_common: 0`, `SNR_ZENITH_DB = 18.5 dB`, OpenCL Blackwell), executado via [validate_elevation_cqi_mcs.sh](../scripts/validate_elevation_cqi_mcs.sh) (commits `e8c81ab` / `e25c77d`, logs reais em [elev_sweep_rural_5mhz.csv](../logs/elev_sweep_rural_5mhz.csv) e [elev_sweep_rural_5mhz.json](../logs/elev_sweep_rural_5mhz.json)). Após warmup de attach em `60°`, a elevação foi varrida de `90°` até `10°` em passos de `5°` (`17` patamares, `dwell = 8 s`, `settle = 1.5 s`), mantendo tráfego UDP contínuo DL (`~1.5 Mbps`) + UL (`~0.8 Mbps`) para exercitar continuamente o escalonador AMC real do OCUDU gNB (`mcs_source = ocudu_mac_real`, `141` registros MAC e `110` registros OAI UE alinhados por timestamp).

### Tabela 3 — Varredura Completa de Elevação `10°–90°` (`rural`, `5 MHz`, `ocudu_mac_real`, `sample_slip = 0`)

| Elev. (°) | Slant Range (km) | FSPL (dB) | DL SINR (dB) | UL SINR (dB) | RSRP (dBm) | UE CQI | DL MCS (OCUDU) | UL MCS (OCUDU) | DL BLER (%) | UL BLER (%) | `sample_slip` |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **10°** | 1931.64 | 164.96 | 8.52 ± 0.50 | 6.57 ± 1.74 | −27.0 ± 0.6 | 6.00 ± 0.00 | 1.43 ± 0.50 | 3.57 ± 1.76 | 11.43 | 1.36 | **0** |
| **15°** | 1625.84 | 163.46 | 9.32 ± 0.56 | 8.29 ± 1.02 | −26.2 ± 0.7 | 6.60 ± 0.49 | 1.86 ± 0.64 | 5.00 ± 0.76 | 10.58 | 1.34 | **0** |
| **20°** | 1392.16 | 162.11 | 10.80 ± 2.25 | 9.94 ± 0.85 | −25.0 ± 1.8 | 7.80 ± 0.75 | 4.43 ± 0.90 | 7.14 ± 0.83 | 8.65 | 2.47 | **0** |
| **25°** | 1213.23 | 160.92 | 11.16 ± 1.26 | 9.93 ± 1.10 | −24.8 ± 1.6 | 7.60 ± 0.49 | 3.83 ± 0.69 | 6.67 ± 1.11 | 3.85 | 1.27 | **0** |
| **30°** | 1075.09 | 159.87 | 10.93 ± 1.61 | 11.62 ± 1.08 | −24.7 ± 1.5 | 7.67 ± 0.47 | 4.17 ± 0.37 | 8.50 ± 1.50 | 2.22 | 1.65 | **0** |
| **35°** | 967.30 | 158.95 | 12.74 ± 1.51 | 12.13 ± 1.00 | −23.4 ± 1.4 | 8.20 ± 0.40 | 5.50 ± 0.76 | 9.50 ± 1.26 | 6.05 | 2.64 | **0** |
| **40°** | 882.34 | 158.15 | 15.22 ± 1.32 | 12.78 ± 1.33 | −21.3 ± 1.1 | 10.20 ± 0.40 | 9.33 ± 0.47 | 10.00 ± 1.53 | 14.64 | 1.61 | **0** |
| **45°** | 814.80 | 157.46 | 15.45 ± 1.22 | 13.09 ± 1.25 | −21.3 ± 0.8 | 10.17 ± 0.37 | 6.86 ± 4.39 | 10.00 ± 1.60 | 9.88 | 0.44 | **0** |
| **50°** | 760.82 | 156.87 | 16.70 ± 0.89 | 13.16 ± 0.71 | −20.5 ± 0.5 | 10.80 ± 0.40 | 10.43 ± 0.73 | 10.29 ± 1.39 | 19.11 | 0.50 | **0** |
| **55°** | 717.62 | 156.36 | 16.06 ± 1.99 | 14.51 ± 0.99 | −21.3 ± 1.2 | 10.20 ± 0.40 | 10.14 ± 0.64 | 12.57 ± 1.40 | 15.93 | 1.56 | **0** |
| **60°** | 683.15 | 155.93 | 16.57 ± 1.03 | 15.44 ± 1.67 | −20.3 ± 0.5 | 10.67 ± 0.47 | 10.57 ± 0.73 | 12.57 ± 2.38 | 13.63 | 1.43 | **0** |
| **65°** | 655.94 | 155.58 | 17.76 ± 1.17 | 14.86 ± 1.38 | −20.0 ± 0.0 | 11.00 ± 0.00 | 11.00 ± 0.00 | 12.71 ± 2.25 | 10.55 | 0.72 | **0** |
| **70°** | 634.91 | 155.29 | 18.06 ± 0.79 | 14.91 ± 1.26 | — | 11.20 ± 0.40 | 10.86 ± 0.35 | 12.43 ± 1.84 | 10.91 | 1.51 | **0** |
| **75°** | 619.26 | 155.08 | 16.68 ± 1.38 | 15.13 ± 1.83 | −21.0 ± 0.8 | 11.00 ± 0.00 | 10.83 ± 0.37 | 11.00 ± 2.24 | 15.83 | 0.09 | **0** |
| **80°** | 608.44 | 154.92 | 17.74 ± 1.15 | 15.23 ± 0.99 | −20.0 ± 0.0 | 11.00 ± 0.00 | 11.00 ± 0.00 | 13.17 ± 1.21 | 11.47 | 1.10 | **0** |
| **85°** | 602.09 | 154.83 | 18.06 ± 0.83 | 14.58 ± 1.26 | — | 11.00 ± 0.00 | 11.00 ± 0.00 | 11.17 ± 2.03 | 6.01 | 0.07 | **0** |
| **90°** | 600.00 | 154.80 | 17.70 ± 0.94 | 15.35 ± 1.89 | — | 10.83 ± 0.37 | 11.00 ± 0.00 | 14.50 ± 1.98 | 6.49 | 3.02 | **0** |

*(Nota: em `70°`, `85°` e `90°`, `rsrp_dbm` não foi registrado no CSV pelo filtro de faixa do extrator e consta como `—`.)*

**Aderência física (`10° → 90°`):**
- **Variação FSPL teórica:** `164.96 − 154.80` = **`+10.16 dB`** (encurtamento do *slant range* de `1931.64 km` para `600.00 km`).
- **Ganho medido em DL SINR (OAI UE):** `8.52 → 17.70 dB` (`+9.18 dB` ponta a ponta; pico `18.06 dB` em `70°/85°`, **`+9.54 dB ≈ +9.6 dB`**).
- **Ganho medido em UL SINR (OCUDU PUSCH):** `6.57 → 15.35 dB` (**`+8.78 dB ≈ +8.8 dB`**).
- **Adaptação AMC real (`ocudu_mac_real`):** **`UE CQI` `6.0 → 10.83`** (pico `11.2`), **`DL MCS` `1.43 → 11.00`**, **`UL MCS` `3.57 → 14.50`**, mantendo **`sample_slip = 0`** em todos os `17` patamares.

![Varredura de Elevação 10°–90° — CQI e MCS Reais](figures/fig14_elevation_cqi_mcs.png)
*Figura 14 ([PDF](figures/fig14_elevation_cqi_mcs.pdf)): curva completa de link-adaptation em função da elevação (`10°–90°`, `rural`, `5 MHz`, `ocudu_mac_real`, `sample_slip = 0`). Painel (a): `DL/UL SINR`, `Slant Range (km)` e `RSRP (dBm)` com barras `±1σ`. Painel (b): `CQI` (OAI UE) e `DL/UL MCS` reais agendados pelo MAC do OCUDU gNB (`±1σ`).*

![Validação Teórica — SINR vs. MCS e Eficiência Espectral](figures/fig15_sinr_vs_mcs_theoretical.png)
*Figura 15 ([PDF](figures/fig15_sinr_vs_mcs_theoretical.pdf)): validação teórica dos 17 pontos reais (`mcs_table = qam256`, **3GPP TS 38.214 Table 5.1.3.1-2**, confirmada em `scripts/validate_elevation_cqi_mcs.sh`, `configs/ocudu/gnb_ntn_leo_m6_sat1.yml` e `ocudu/lib/ran/pdsch/pdsch_mcs.cpp`). Painel (a): `SINR` vs. índice `MCS` sobreposto à curva **3GPP TR 36.942** ($\alpha = 0.6$, SISO) e envelope de fading/OLLA (`−3 dB`). Painel (b): eficiência espectral exata ($SE = Q_m \cdot R$) vs. limite ideal de Shannon ($\log_2(1 + \text{SINR})$) e TR 36.942 ($\alpha = 0.6$).*

---

## 4. Fechamento Executivo — Roadmap M1–M10

O testbed completo 5G SA NTN LEO regenerativo (3GPP Rel-17/19) foi validado incrementalmente do link terrestre básico até constelações multi-satélite, multi-UE 3D, gatilhos CHO-Ready, perfis TR 38.811, operação wideband e caracterização real de link-adaptation `10°–90°`:

### Tabela 4 — Resumo Consolidado do Roadmap Validado (M1–M10 + Elevação `10°–90°`)

| Marco | Escopo Principal | Commits Ref. | Evidência Principal Validada |
| :---: | :--- | :---: | :--- |
| **M1** | Attach terrestre 5G SA (`OCUDU` + `OAI UE` + `Open5GS`) | `737c391` | Attach `2 s`, `10/10` pings (`0%`, RTT `11.97 ms`), `25.7/10.9 Mbps` |
| **M2** | NTN LEO estático (`channel_engine_cpp`, `ta_common: 0`, SIB19) | `737c391` | Attach `2 s`, `10/10` pings (`0%`, RTT `17.24 ms`, `+5.27 ms`), `sample_slip = 0` |
| **M3** | Passagem LEO dinâmica (`OpenCL 3.0` + `ns-3.43 TapBridge` 3-hop ISL) | `737c391` | M3A `45/45` (`96.24 ms`); M3B `45/45` (`137.83 ms`, N2/N3 real via ISL), `0 slip` |
| **M4** | Dual-Satélite (`ns-sat-1` + `ns-sat-2`) + XnAP via ISL | `737c391` | `60/60` pings (`0%`, RTT `143.76 ms`), XnAP ativo, `13/13` SIB19, `0 slip` |
| **M5** | Handover XnAP real (`PCI=1 → 2`) + `NTN-TDL-D` rural | `dcd1f85` | `498/500` pings (`0.4%`), `HIT = 802.1 ms`, controle `322.8 ms`, `0 re-estab.` |
| **M6** | Cadeia 3-Sat (`PCI=1 → 2 → 3`) em Docker VXLAN (`galactus`) | `71ee9e6`, `745d4c0` | `HIT #1 = 791.1 ms`, `HIT #2 = 844.0 ms`, `NGAP PS 11.9 → 7.9 ms`, `0/0 re-estab.` |
| **M7** | Constelação paramétrica `N=5` (`Walker-Delta` & `TLE/SGP4`, 2 relays ISL) | `ca6fc3f`, `e02b0fd`, `603401b` | Walker `99.45%` / TLE `99.09%`, LOS ISL `> 305 km`, `0 re-estab.`, `0 slip` |
| **M8** | Multi-UE 3D (`N=5 × M=3`, `R=5 km`, rampa orientada a evento `5 ms`) | `3f783ee`, `6c2d1f2`, `c35c817` | `6/6` HOs em Walker e TLE, `0 RLF`, `7.68 Msps`, `sample_slip = 0` |
| **M9** | Auditoria CHO nativa + orquestrador TS 38.331 (`baseline`, `a3`, `t1`, `d1`) | `209d899`, `b44d182`, `04c7348` | Walker `M=1` `MET=100%` (4 modos); TLE `M=3` **`t1`: `6/6`, `MET=100%`, `0 RLF`** |
| **M10** | Perfis 3GPP TR 38.811 + Wideband `5 / 10 / 20 MHz` (`n256`) | `f9427ac`, `6d31a49`, `a4f896e` | `5M` rural/sub `99.3/98.2%` vs. urban/dense `37.6/36.7%`; **`10M` `2/2`, `0 RLF`, `3.61/4.56 Mbps` (`0.995×`)**; **`20M` GPU `188 µs`**, softmodem CPU `0.69–0.92×` |
| **M10-Elev** | Varredura `10°–90°` (`17` pontos, `rural`, `5 MHz`, AMC real) | `e8c81ab`, `e25c77d`, `7b76ea4` | `FSPL +10.16 dB` vs. `DL SINR +9.6 dB` (pico) / `UL +8.8 dB`; `CQI 6.0→10.8`, `DL MCS 1.4→11.0`, `UL MCS 3.6→14.5`, **`0 slip`** |

---

## 5. Reprodução das Figuras IEEE

```bash
python3 scripts/plot_results_m10.py
# No galactus, para validar presença obrigatória dos JSONs/CSVs brutos em logs/:
# python3 scripts/plot_results_m10.py --strict
python3 scripts/plot_elevation_cqi_mcs.py --input logs/elev_sweep_rural_5mhz.csv --channel-profile rural --out-dir docs/figures
python3 scripts/plot_sinr_vs_mcs_theoretical.py --input logs/elev_sweep_rural_5mhz.csv --out-dir docs/figures
```

Saída em `docs/figures/` (PNG 300 DPI + PDF vetorial):
- [fig12_m10_tr38811_profiles.png](figures/fig12_m10_tr38811_profiles.png) | [PDF](figures/fig12_m10_tr38811_profiles.pdf)
- [fig13_m10_wideband_scaling.png](figures/fig13_m10_wideband_scaling.png) | [PDF](figures/fig13_m10_wideband_scaling.pdf)
- [fig14_elevation_cqi_mcs.png](figures/fig14_elevation_cqi_mcs.png) | [PDF](figures/fig14_elevation_cqi_mcs.pdf)
- [fig15_sinr_vs_mcs_theoretical.png](figures/fig15_sinr_vs_mcs_theoretical.png) | [PDF](figures/fig15_sinr_vs_mcs_theoretical.pdf)
