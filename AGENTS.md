# Projeto: Testbed 5G NR NTN com gNB a bordo de Satélite LEO

## Objetivo da Pesquisa
Construir um testbed 5G SA NTN (3GPP Release 17) executando software real:
- **Satélite (Payload Regenerativo):** OCUDU gNB (banda n256, 5 MHz, SCS 15 kHz, srate 7.68 Msps, `prach_config_index: 27`, `ta_common: 0`, SIB19 ativo com atualização via WebSocket porta 8001).
- **Usuário Terrestre:** OpenAirInterface 5G NR UE (`oai_zmqdevif`, versão >= 2026.w25, coordenadas GNSS configuradas via `position0`).
- **Core 5G:** Open5GS em container Podman rootful (usando `ocudu/docker/open5gs`).
- **Execução Híbrida:** OCUDU gNB + OAI UE executam no container Ubuntu 24.04 (Podman rootful, `--network host`, `NET_ADMIN`/`SYS_ADMIN`, `/dev/net/tun`, `/dev/dri`), enquanto `channel_engine_cpp/` compila e roda **nativamente no host Arch Linux** (OpenCL 3.0 NEO 26.44 com Unified Memory da Intel Arc), trocando amostras via `/tmp/ntn5g/*.ipc`.
- **Topologia Orbital e Backhaul ISL:** Hypatia / ns-3 conectado ao namespace do gNB via `TapBridge` para roteamento N2/N3 real pela constelação.
- **Canal NTN 3GPP:** Motor de canal próprio em C++ via ZMQ `ipc://` (ou POSIX Shared Memory), substituindo o GNU Radio genérico para evitar overhead de TCP e `blocks.throttle`.

## Regras Obrigatórias (Não Violar)
1. **NÃO reescreva o PHY interno do OCUDU em OpenCL/GPU.** Mantenha o OCUDU compilado para CPU/SIMD padrão; use aceleração GPU (OpenCL) *exclusivamente* no nosso motor de canal C++ (`channel_engine_cpp/`).
2. **Saturação de FFT no OAI UE:** Sempre configure `tx_gain: -12` no OCUDU quando operando em ZMQ com o OAI UE.
3. **Sem `blocks.throttle`:** Nunca use throttle baseado em relógio de host no fluxo I/Q; o sincronismo deve ser governado pelo backpressure dos sockets ZMQ/SHM.
4. **Validação Incremental:** Nunca avance para o próximo marco sem executar o teste objetivo do marco atual (ex.: `ping` na interface `oaitun_ue1` com 0% de perda) e registrar o resultado.
5. **Planejamento antes de compilar:** Antes de rodar builds longos (`cmake`/`make` de OCUDU, OAI ou ns-3), apresente o plano e os flags exatos para aprovação.
