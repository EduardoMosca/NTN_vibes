# Auditoria de Capacidade Nativa — Rel-17 Conditional Handover (CHO), Event A3 / T1 / D1

> **Escopo:** inspeção estritamente somente leitura sobre as duas stacks do testbed (`ocudu/` e `openairinterface5g/`), sem nenhuma modificação em ambos os repositórios.
> **Princípio:** honestidade científica total — nenhum elemento ASN.1 ou procedimento ausente em tempo de execução é simulado como suporte nativo.

## 1. Versões Auditadas

| Componente | Versão / Tag no Workspace | Papel no Testbed |
|---|---|---|
| **OCUDU gNB** | `26.12.0` (`ocudu/`) | Payload regenerativo NTN (n256, 5 MHz, 15 kHz SCS, 7.68 Msps) |
| **OpenAirInterface 5G NR UE** | `2026.w51` (`openairinterface5g/`) | UE terrestre (`nr-uesoftmodem` + `oai_zmqdevif`) |

## 2. Matriz Comparativa de Suporte Nativo

| Funcionalidade 3GPP | OCUDU gNB (`26.12.0`) | OAI 5G NR UE (`2026.w51`) | Status End-to-End |
|---|---|---|---|
| **Conditional Handover (`conditionalReconfiguration`, Rel-16/17)** | **Suportado** (coordenador, source, target, cancelamento, inter-CU e comando remoto) | **Ausente em runtime** (0 ocorrências em `openair2/RRC/NR_UE/` e `openair2/LAYER2/NR_MAC_UE/`; presente apenas no schema `.asn1`) | Bloqueado pelo UE |
| **`condExecutionCond` / `condRRCReconfig`** | **Suportado** | **Ausente em runtime** | Bloqueado pelo UE |
| **XnAP `CHOInformation` / `cho_time_based_info_present`** | **Suportado** | N/A (interface de rede) | Disponível gNB↔gNB |
| **Gate de capacidade UE (`is_conditional_handover_supported`)** | **Enforced** (aborta CHO se UE não anunciar capacidade) | **`uecap_ports1.xml` sem `condHO`/NTN** | Aborta CHO nativo |
| **Event A3 (TS 38.331 §5.5.4.4)** | **Suportado** (`EventA1..A6` e `cond_event_a3/a4/a5`) | **Parcial (RRC existe, L1 bloqueado)**: lógica RRC existe, mas produtores PHY forçam `.is_neighboring_cell = false` | UE não reporta vizinho |
| **Event T1 (TS 38.331 §5.5.4.15c, `t1-Threshold`)** | **Suportado** (`cond_event_t1_r17`, `t1_thres_override`) | **Ausente em runtime** | Bloqueado pelo UE |
| **Event D1 (TS 38.331 §5.5.4.15a, `distanceThreshFromReference`)** | **Suportado** (`event_d1_r17`, `cond_event_d1_r17`, SIB19 `distance_thresh_r17`) | **Ausente em runtime** | Bloqueado pelo UE |
| **Event D2 (Rel-18, `cond_event_d2_r18`)** | **Conversor ASN.1 presente** | **Ausente em runtime** | Bloqueado pelo UE |
| **Handover Reativo XnAP (`reconfigurationWithSync`)** | **Suportado** (`trigger_handover` via WebSocket `:8001`) | **Suportado** (validado em M5–M8) | **Operacional (M5–M8)** |

## 3. Evidências Exatas — OCUDU gNB (`26.12.0`)

### 3.1 Rotinas de Mobilidade CHO
Em `ocudu/lib/cu_cp/routines/mobility/`:
- `conditional_handover_coordinator_routine.{h,cpp}` — define `ho_request.is_conditional_handover = true` (linha `164`).
- `conditional_handover_reconfiguration_routine.{h,cpp}` — aplica `t1_thres_override` (linhas `229–238`).
- `conditional_handover_source_routine.{h,cpp}`
- `conditional_handover_target_routine.{h,cpp}`
- `conditional_handover_cancellation_routine.{h,cpp}`
- `inter_cu_conditional_handover_target_execution_routine.{h,cpp}`
- `inter_cu_conditional_handover_source_completion_routine.{h,cpp}`

### 3.2 Verificação de Capacidade do UE (Capability Gate)
- `ocudu/include/ocudu/rrc/rrc_ue_capabilities.h:46–61` — flags de capacidade CHO.
- `ocudu/lib/rrc/ue/rrc_ue_helpers.cpp:114–127` — extração de suporte CHO do UE Capability Information.
- `ocudu/lib/cu_cp/mobility_manager/mobility_manager_impl.cpp:150,203` — aborta explicitamente o fluxo CHO se `!is_conditional_handover_supported()`.

### 3.3 Conversores ASN.1 RRC (`MeasConfig` e `CondTriggerConfig`)
Em `ocudu/lib/rrc/ue/rrc_measurement_types_asn1_converters.cpp`:
- Linhas `936–997`: `EventA1..A6`.
- Linhas `1012–1019`: `EventD1` (`event_d1_r17`).
- Linhas `1101–1111`: `CondTriggerConfig-r16` com `cond_event_a3`, `cond_event_a4`, `cond_event_a5`.
- Linhas `1115–1124`: `cond_event_d1_r17`.
- Linhas `1128–1136`: `cond_event_t1_r17` (`t1_thres_r17` em unidades de `10 ms` desde 1900; `dur_r17` em unidades de `100 ms`).
- Linhas `1140–1147`: `cond_event_d2_r18`.

### 3.4 XnAP CHO, CLI/YAML, Remote Control e SIB19
- XnAP:
  - `ocudu/lib/xnap/procedures/xn_handover_asn1_helpers.h:164–165` (`ch_oinfo_req_present`, `cho_time_based_info_present`).
  - `ocudu/lib/xnap/xnap_impl.cpp:591`.
  - `ocudu/lib/xnap/procedures/xnap_source_handover_preparation_procedure.cpp:78,135`.
- CLI / YAML / Remote Control:
  - `ocudu/apps/units/o_cu_cp/cu_cp/cu_cp_unit_config_cli11_schema.cpp:254,505–511` (`report_type: cond_trigger`, `--trigger_cho_on_ue_setup`, `--cho_timeout_ms`).
  - `ocudu/apps/units/o_cu_cp/cu_cp/commands/cu_cp_remote_commands.cpp:655–720` (comando `trigger_conditional_handover`).
- SIB19 `distance_threshold`:
  - `ocudu/lib/du/du_high/du_manager/converters/asn1_ntn_config_helpers.cpp:246–247` (`distance_thresh_r17`).
  - `ocudu/apps/helpers/ntn/ntn_config_update_remote_command.cpp:598,681–686`.

### 3.5 Formatos de Log Reais (usados pelo extrator `ran/m9_metrics.py`)
- `ocudu/lib/xnap/log_helpers.cpp:39`: `"{} PDU: {}"` (ex.: `Tx PDU: HandoverRequest`, `Rx PDU: HandoverRequestAcknowledge`, `Rx PDU: UEContextRelease`).
- `ocudu/lib/ngap/log_helpers.cpp:44–49`: `"{} PDU{}{}{}: {}"` (ex.: `Tx PDU ue=0 ...: PathSwitchRequest`, `Rx PDU ue=0 ...: PathSwitchRequestAcknowledge`).

## 4. Evidências Exatas — OAI 5G NR UE (`2026.w51`)

### 4.1 Ausência de CHO / Event T1 / Event D1 em Runtime
- Busca em `openair2/RRC/NR_UE/` e `openair2/LAYER2/NR_MAC_UE/` retornou **0 ocorrências** de:
  - `conditionalReconfig`, `condReconfig`, `condExecutionCond`, `condRRCReconfig`, `CondTriggerConfig`
  - `eventT1`, `t1_Threshold`
  - `eventD1`, `distanceThreshFromReference`
- Esses campos existem apenas nas definições ASN.1 estáticas (`openair2/RRC/NR/MESSAGES/ASN.1/nr-rrc-17.3.0.asn1:827`).
- O arquivo de capacidades utilizado no testbed (`configs/oai/uecap_ports1.xml`) possui **0 ocorrências** de `condHO`, `conditional` ou `ntn`.

### 4.2 Event A3 — RRC presente, mas L1 bloqueia vizinhos
- Lógica de avaliação A3 presente em `openair2/RRC/NR_UE/rrc_UE.c:1754,3273–3375,4126–4177`.
- **Bloqueio confirmado no PHY L1:** ambos os produtores de medição forçam `.is_neighboring_cell = false`:
  - `openair1/PHY/NR_UE_ESTIMATION/nr_ue_measurements.c:152`
  - `openair1/PHY/NR_UE_TRANSPORT/csi_rx.c:723`
- Consequência: `l3m->neighboring_cell[]` nunca é populado em runtime, impedindo o UE de reportar RSRP de células vizinhas em `MeasurementReport` (comportamento também confirmado empiricamente no Marco 5, onde os relatórios continham 53 bits apenas da célula servidora).

### 4.3 Hook de Handover Reativo e Buffering de Log
- `openair2/RRC/NR_UE/rrc_UE.c:1151`: `Processing reconfigurationWithSync` (sinal primário da rampa orientada a evento).
- `openair2/RRC/NR_UE/rrc_UE.c:1107`: `rrc->rnti = newUE_Identity` (troca de C-RNTI).
- `openair2/RRC/NR_UE/rrc_UE.c:2817`: `Generating RRCReconfigurationComplete`.
- `common/utils/LOG/log.c:726`: `vfprintf` sem `fflush`, exigindo `stdbuf -oL -eL` no disparo do `nr-uesoftmodem`.

## 5. Decisão Arquitetural para o Marco 9 (CHO-Ready)

Como o **OCUDU `26.12.0`** possui pilha CHO/A3/T1/D1 completa, mas o **OAI UE `2026.w51`** não implementa CHO, Event T1, Event D1 nem medição L1 de células vizinhas, **não é possível** executar `ConditionalReconfiguration` nativo end-to-end sem alterar o código-fonte do OAI UE (o que é proibido pelas regras do repositório).

Portanto, o Marco 9 adota a arquitetura **CHO-Ready Orchestrator (`ran/ntn_ho_controller.py`)**:
1. Mantém 100% da execução real de plano de controle e plano de dados (`trigger_handover` -> `XnAP HandoverRequest/Ack` -> `RRCReconfiguration (reconfigurationWithSync)` -> `PRACH` no alvo -> `NGAP PathSwitchRequest/Ack` -> `UEContextRelease`).
2. Avalia em tempo real as equações oficiais **3GPP TS 38.331** sobre dados físicos reais da constelação (`ntn.telemetry.v1`, `topology.json`, orçamento de enlace rural 3GPP TR 38.821/38.811 e distâncias 3D WGS-84 ao ponto nadir de referência):
   - **`baseline`:** disparo reativo temporizado (referência M7/M8).
   - **`a3` (TS 38.331 §5.5.4.4):** `M_n - Hys > M_s + Off` sustentado por `TTT` (além de contabilizar os `measurementReport` reais recebidos pelo OCUDU).
   - **`t1` (TS 38.331 §5.5.4.15c):** janela de visibilidade baseada em tempo (`t1-Threshold` + `duration`) derivada das efemérides reais Walker/TLE em `topology.json`.
   - **`d1` (TS 38.331 §5.5.4.15a):** condição dupla `Ml1 - Hys > Thresh1` e `Ml2 + Hys < Thresh2` sustentada por `TTT`, usando distâncias 3D reais em ECEF WGS-84 aos pontos de referência nadir dos satélites servidor e alvo.
3. Reutiliza integralmente as salvaguardas validadas no Marco 8:
   - Alinhamento ao `SIB19` futuro do alvo (`epoch_lead_frames=20`, `phase_wait_s=6.0`).
   - Rampa RF orientada a evento (`Processing reconfigurationWithSync` + `stdbuf -oL -eL`).
   - Duração de rampa `HO_RAMP_S=0.005` (`5 ms`) e confirmação estrita de C-RNTI no gNB alvo.
4. Deixa explicitamente documentado o caminho de migração futura para CHO nativo assim que uma versão do OAI UE (ou UE comercial) passar a anunciar suporte a `condHO` e popular `neighboring_cell[]`.
