# Arquitetura Técnica — Testbed 5G NR NTN com gNB a Bordo de Satélite LEO

Este documento define o contrato arquitetural do repositório para desenvolvimento assistido pelo **Google Antigravity**. Todos os módulos, scripts de automação, configurações de rede e agentes devem obedecer estritamente aos endereços, portas, schemas e restrições descritos abaixo.

## 1. Visão Geral e Premissas de Pesquisa

O testbed emula uma rede **5G Standalone Non-Terrestrial Network (3GPP Release 17)** em arquitetura de **payload regenerativo** (gNB executando logicamente a bordo do satélite LEO), integrando software de rádio real com simulação orbital e de rede inter-satélite (ISL):

| Camada | Componente | Papel na Arquitetura |
| :--- | :--- | :--- |
| **Rede Core (Solo)** | **Open5GS** (Docker via `ocudu/docker`) | AMF, SMF, UPF e base de assinantes (`10.53.1.2`). |
| **Constelação & Backhaul ISL** | **Hypatia / ns-3** (`TapBridge`) | Simula a órbita LEO, topologia ISL dinâmica (passo de 100 ms) e transporta o tráfego real N2/N3 entre o satélite e o gateway terrestre. |
| **Base Station (No Satélite)** | **OCUDU gNB** (Linux Namespace) | Pilha 5G NR CU/DU completa em modo NTN (banda `n256`, SIB19 dinâmico via WebSocket, `ta_common: 0`). |
| **Canal RF 3GPP NTN** | **Motor de Canal C++ (`channel_engine_cpp`)** | Substitui o GNU Radio genérico; aplica atraso variável fracionário, desvio Doppler, *path loss* e fading TDL-NTN (3GPP TR 38.811) sobre amostras I/Q via ZMQ `ipc://` (com offload opcional em OpenCL na GPU). |
| **Usuário Terrestre** | **OpenAirInterface 5G NR UE** (`nr-uesoftmodem`) | UE 5G real com driver `oai_zmqdevif` (versão `>= 2026.w25`) e pré-compensação GNSS (`position0`). |

### Restrições Técnicas Obrigatórias

- **Preservação do PHY do OCUDU em CPU/SIMD:** Não portar blocos internos do OCUDU (LDPC, FFT/IFFT, modulador) para OpenCL. O prazo de slot de 0,5 ms/1 ms torna transferências PCIe parciais contraproducentes. A aceleração em GPU (OpenCL) fica restrita ao módulo `channel_engine_cpp/`.
- **Proteção da FFT de Ponto Fixo do OAI UE:** O transmissor do OCUDU deve operar com `tx_gain: -12` (backoff de 12 dB) sempre que acoplado ao OAI UE via ZMQ.
- **Sincronismo Baseband sem `blocks.throttle`:** O fluxo de amostras I/Q deve ser cadenciado exclusivamente pelo *backpressure* dos sockets ZMQ (`REQ`/`REP`) ou pelo *ring buffer* em memória compartilhada, garantindo *sample-slip* igual a zero.
- **Parâmetros de Rádio Fixos (Baseline):** Banda `n256` (DL `2185.0 MHz`, `dl_arfcn: 437000`; UL `1995.0 MHz`), largura de banda `5 MHz`, `common_scs: 15 kHz`, taxa de amostragem `srate: 7.68 Msps` (`7680` amostras/subquadro; mínimo suportado pelo OAI `nr_prach.c:220` para 25 PRBs), `prach_config_index: 27` (Preamble Format 0, 1 slot — evita colisão com `PUSCH Msg3` em `phy_procedures_nr_ue.c:386`) e `ta_common: 0`.
- **Execução Híbrida (Podman rootful + Host Arch):** OCUDU gNB e OAI UE executam no container Ubuntu 24.04 (`Podman rootful`, `--network host`, `NET_ADMIN`/`SYS_ADMIN`, `/dev/net/tun`, `/dev/dri`), enquanto `channel_engine_cpp/` compila e executa **nativamente no host Arch Linux** (OpenCL 3.0 NEO 26.44 com Unified Memory da Intel Arc), comunicando via `/tmp/ntn5g/*.ipc`.

## 2. Estrutura de Diretórios do Repositório

| Caminho | Responsabilidade |
| :--- | :--- |
| `AGENTS.md` | Regras permanentes (*always_on*) lidas pelo Google Antigravity em todos os turnos. |
| `ARCHITECTURE.md` | Este documento de contrato técnico entre módulos. |
| `configs/ocudu/` | Arquivos YAML do OCUDU gNB (`gnb_terrestrial_zmq.yml`, `gnb_ntn_leo_sat1.yml`, `gnb_ntn_leo_sat2.yml`). |
| `configs/oai/` | Configurações do OAI UE (`oaiue_terrestrial_zmq.conf`, `oaiue_ntn_n256.conf`, `uecap_ports1.xml`). |
| `ran/` | Scripts de compilação, execução em namespaces Linux e cliente WebSocket de atualização de SIB19 (`sib19_updater.py`). |
| `channel_engine_cpp/` | Motor de canal NTN em C++20 (ZMQ `ipc://` / POSIX SHM, interpolador de atraso fracionário, rotator Doppler, kernel OpenCL opcional e testes unitários). |
| `orbital_hypatia_ns3/` | Cenário Hypatia/`ns-3`, configuração `TapBridge`, adaptador de traços ECEF e publicador ZMQ de telemetria orbital. |
| `scripts/` | Diagnóstico de ambiente (`check_env.sh`), criação de namespaces/bridges (`setup_netns.sh`) e validação automatizada de marcos (`validate_m1.sh` a `validate_m4.sh`). |

## 3. Topologia de Rede e Integração `TapBridge` (Plano N2/N3 e ISL)

Para que o gNB do OCUDU opere efetivamente "dentro" do satélite simulado, o processo do gNB executa dentro de um **Linux Network Namespace** isolado (`ns-sat-1`), cuja interface virtual é conectada a um nó satélite do `ns-3`/Hypatia via `TapBridge` (modo `UseLocal`). Do lado terrestre, o nó gateway do `ns-3`/Hypatia conecta-se ao container Docker do Open5GS por outro `TapBridge` (`ns-gw-1`). Dessa forma, toda sinalização **NGAP/SCTP (N2)** e todo tráfego de usuário **GTP-U (N3)** percorrem os links inter-satélite (ISLs) reais simulados no Hypatia.

```mermaid
flowchart LR
    subgraph SatNS ["Namespace ns-sat-1 (Satélite LEO 1)"]
        GNB["OCUDU gNB (10.53.10.1)"]
        VethSat["veth-sat1"]
    end

    subgraph NS3 ["Simulador Hypatia / ns-3 (Modo RealTime)"]
        TapSat["TapBridge (tap-sat-1)"]
        NodeSat["Nó Satélite LEO 1"]
        ISL["Links Inter-Satélite (ISL dinâmicos)"]
        NodeGW["Nó Gateway Terrestre"]
        TapGW["TapBridge (tap-gw-1)"]
    end

    subgraph CoreHost ["Docker Network (Open5GS Core)"]
        BrGW["br-gw-1 (10.53.1.1)"]
        Core["Open5GS AMF/UPF (10.53.1.2)"]
    end

    GNB --- VethSat
    VethSat <-->|"br-sat-1"| TapSat
    TapSat --- NodeSat
    NodeSat <-->|"Roteamento ISL (100 ms)"| ISL
    ISL <--> NodeGW
    NodeGW --- TapGW
    TapGW <--> BrGW
    BrGW --- Core
```

### Tabela de Endereçamento e Interfaces

| Entidade | Namespace / Container | Interface / Bridge | Endereço IPv4 | Porta / Protocolo | Função |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **OCUDU gNB (Sat 1)** | `ns-sat-1` | `veth-sat1` ↔ `br-sat-1` ↔ `tap-sat-1` | `10.53.10.1/24` | SCTP `38412` (N2), UDP `2152` (N3) | Tráfego gNB ↔ Core passando pelos ISLs do ns-3. |
| **OCUDU Remote Control (Sat 1)** | `ns-sat-1` (ou veth de gerência) | `veth-mgmt1` (fora do ns-3) | `10.99.0.11/24` | WebSocket `ws://10.99.0.11:8001` | Atualização de efemérides SIB19 sem consumir banda do ISL. |
| **OCUDU gNB (Sat 2 - Marco 4)** | `ns-sat-2` | `veth-sat2` ↔ `br-sat-2` ↔ `tap-sat-2` | `10.53.20.1/24` | SCTP `38412` (N2), UDP `2152` (N3), XnAP | Segundo satélite ativo (sub-rede distinta sem conflito ARP) para *satellite switch* / handover. |
| **OCUDU Remote Control (Sat 2)** | `ns-sat-2` | `veth-mgmt2` (fora do ns-3) | `10.99.0.12/24` | WebSocket `ws://10.99.0.12:8001` | Atualização de SIB19 do satélite 2. |
| **Open5GS AMF / UPF** | Container `open5gs_5gc` | `br-gw-1` ↔ `tap-gw-1` | `10.53.1.2/24` | SCTP `38412`, UDP `2152` | Core 5G em solo; sub-rede de UEs `10.45.0.0/16`. |
| **OAI 5G NR UE** | Host (namespace padrão) | `oaitun_ue1` | `10.45.1.2/24` | IP / ICMP / iPerf3 | Interface TUN do usuário terrestre. |

### Regras de Roteamento e Relógio do `ns-3`

- **Relógio Real-Time:** O `ns-3` deve ser instanciado com `GlobalValue::Bind("SimulatorImplementationType", StringValue("ns3::RealtimeSimulatorImpl"))` e `GlobalValue::Bind("ChecksumEnabled", BooleanValue(true))` para compatibilidade com pacotes reais do kernel Linux via `TapBridge`.
- **Separação do Plano de Gerência:** A interface `veth-mgmt*` (`10.99.0.0/24`) liga o host diretamente ao namespace do satélite apenas para telemetria/WebSocket (`8001`) e sockets Unix (`/tmp/ntn5g/`), garantindo que o atraso ISL do `ns-3` afete exclusivamente as interfaces 3GPP `N2` e `N3`.
- **NAT de Saída (Opcional):** Para acesso externo a partir do UE, habilitar `net.ipv4.ip_forward=1` e `MASQUERADE` em `10.45.0.0/16` dentro do container `open5gs_5gc`.

## 4. Contrato de Interface I/Q (ZMQ `ipc://` e POSIX Shared Memory)

Para eliminar o overhead da pilha TCP (`tcp://127.0.0.1`) entre o OCUDU, o motor de canal e o OAI UE, todos os endpoints de amostras I/Q utilizam **Unix Domain Sockets via ZeroMQ (`ipc://`)** montados em um diretório compartilhado (`/tmp/ntn5g/`, preferencialmente em `tmpfs`). Os namespaces `ns-sat-1` e `ns-sat-2` compartilham o sistema de arquivos `/tmp/ntn5g/` com o host (apenas o *network namespace* é isolado).

### Mapa de Endpoints ZMQ `ipc://`

| Enlace | Emissor (Bind) | Receptor (Connect) | Endpoint `ipc://` | Direção / Papel |
| :--- | :--- | :--- | :--- | :--- |
| **DL Sat 1 → Canal** | OCUDU gNB 1 (`tx_port`) | `channel_engine_cpp` | `ipc:///tmp/ntn5g/sat1_dl_in.ipc` | Downlink bruto do satélite 1 (`2185 MHz`). |
| **DL Canal → UE** | `channel_engine_cpp` | OAI UE (`rx_channels`) | `ipc:///tmp/ntn5g/ue1_dl_in.ipc` | Downlink com delay variável, Doppler e ruído aplicados. |
| **UL UE → Canal** | OAI UE (`tx_channels`) | `channel_engine_cpp` | `ipc:///tmp/ntn5g/ue1_ul_in.ipc` | Uplink bruto do UE terrestre (`1995 MHz`). |
| **UL Canal → Sat 1** | `channel_engine_cpp` | OCUDU gNB 1 (`rx_port`) | `ipc:///tmp/ntn5g/sat1_ul_out.ipc` | Uplink com delay variável, Doppler e ruído aplicados. |
| **DL Sat 2 → Canal** *(Marco 4)* | OCUDU gNB 2 (`tx_port`) | `channel_engine_cpp` | `ipc:///tmp/ntn5g/sat2_dl_in.ipc` | Downlink bruto do satélite 2 (combinado no somador do canal). |
| **UL Canal → Sat 2** *(Marco 4)* | `channel_engine_cpp` | OCUDU gNB 2 (`rx_port`) | `ipc:///tmp/ntn5g/sat2_ul_out.ipc` | Uplink roteado/replicado para o satélite 2. |

### Formato Baseband e Invariantes do Motor de Canal

- **Tipo de amostra:** `std::complex<float>` (`cf32`, 8 bytes por amostra: 4 bytes I + 4 bytes Q, little-endian).
- **Taxa de amostragem:** `7.68e6` amostras/s (7.680 amostras por subquadro de 1 ms).
- **Invariante de atraso contínuo:** Em modo LEO, a variação do atraso $\Delta \tau(t)$ deve ser aplicada por **interpolação fracionária** (filtro de Farrow ou reamostrador polifásico) acompanhada de rotação de fase Doppler $\Delta f(t) = -\frac{v_{rad}(t)}{c} f_c$. É proibido descartar ou duplicar amostras abruptamente no FIFO, pois isso quebra a ortogonalidade dos símbolos OFDM.
- **Caminho de Otimização POSIX SHM (Opcional):** Caso o profiling no Marco 3 indique overhead de cópia no ZMQ `ipc://` com 2+ satélites, o módulo `channel_engine_cpp` deve expor uma abstração `ITransport` permitindo trocar ZMQ por *lock-free SPSC ring buffers* em `/dev/shm/ntn5g_{dl,ul}_sat{1,2}` sem alterar o núcleo DSP.
- **Aceleração OpenCL (Escopo Exclusivo):** O kernel OpenCL em `channel_engine_cpp/kernels/ntn_channel.cl` recebe lotes de amostras (ex.: 1 a 4 subquadros) em buffers pré-alocados (sem `clCreateBuffer` dentro do loop real-time) e executa em paralelo: convolução TDL-NTN (3GPP TR 38.811), deslocamento de frequência Doppler, escalonamento de *path loss* e injeção de AWGN.

## 5. Schema JSON do Barramento de Telemetria Orbital

O orquestrador em `orbital_hypatia_ns3/` publica o estado cinemático da constelação a cada **100 ms** (alinhado à janela de atualização do Hypatia) em um socket ZMQ `PUB`:

- **Endpoint de Controle:** `ipc:///tmp/ntn5g/orbital_telemetry.ipc`
- **Tópico ZMQ:** `ntn.telemetry.v1`
- **Assinantes (`SUB`):** `channel_engine_cpp` (atualiza delay, Doppler e ganho a cada 100 ms com interpolação linear interna por subquadro de 1 ms) e `ran/sib19_updater.py` (envia atualizações periódicas de efemérides ECEF ao WebSocket `remote_control` do OCUDU).

### Exemplo de Payload JSON (`ntn.telemetry.v1`)

```json
{
  "schema_version": "1.0",
  "seq": 1420,
  "timestamp_utc": "2026-12-24T12:05:10.400Z",
  "epoch_ms": 1798113910400,
  "simulation_mode": "LEO",
  "ue_position_lla": {
    "latitude_deg": -21.1775,
    "longitude_deg": -47.8103,
    "altitude_m": 546.0
  },
  "serving_satellite": {
    "sat_id": "LEO-SAT-01",
    "norad_id": 99001,
    "gnb_ws_endpoint": "ws://10.99.0.11:8001",
    "ephemeris_ecef": {
      "pos_x_m": 4512340.25,
      "pos_y_m": -4891205.80,
      "pos_z_m": -2310450.10,
      "vel_x_mps": -5120.42,
      "vel_y_mps": -3890.15,
      "vel_z_mps": 4110.88
    },
    "link_metrics": {
      "slant_range_m": 642310.5,
      "elevation_deg": 62.4,
      "radial_velocity_mps": -3412.6,
      "one_way_delay_us": 2142.52,
      "doppler_shift_dl_hz": 24872.4,
      "doppler_shift_ul_hz": -22710.1,
      "fspl_dl_db": 155.39,
      "atmospheric_loss_db": 0.45,
      "channel_profile": "NTN-TDL-C"
    }
  },
  "neighbor_satellites": [
    {
      "sat_id": "LEO-SAT-02",
      "gnb_ws_endpoint": "ws://10.99.0.12:8001",
      "elevation_deg": 24.8,
      "one_way_delay_us": 4180.10,
      "doppler_shift_dl_hz": 41250.0,
      "fspl_dl_db": 161.20
    }
  ]
}
```

### Regras de Consumo da Telemetria

| Consumidor | Campos Consumidos | Frequência de Aplicação | Ação Executada |
| :--- | :--- | :--- | :--- |
| **`channel_engine_cpp`** | `one_way_delay_us`, `doppler_shift_dl_hz`, `doppler_shift_ul_hz`, `fspl_dl_db`, `atmospheric_loss_db`, `channel_profile` | A cada `100 ms` (interpolado internamente a cada `1 ms`) | Atualiza rampa de atraso fracionário, frequência do rotator Doppler e atenuação relativa no DL e UL. |
| **`ran/sib19_updater.py`** | `epoch_ms`, `ephemeris_ecef`, `gnb_ws_endpoint` | A cada `5 s` (ou quando `ntn_ul_sync_validity_dur` expirar) | Envia comando JSON via WebSocket (`remote_control`) atualizando o SIB19 do OCUDU sem derrubar a célula. |
| **Logger de Pesquisa** | Payload completo + métricas de console do OCUDU/OAI | A cada `100 ms` | Salva CSV/Parquet para geração de gráficos (RTT, throughput, BLER, erro de Doppler residual). |

## 6. Marcos de Validação e Critérios de Aceitação

O desenvolvimento no Google Antigravity deve seguir estritamente esta sequência. Nenhum marco deve ser iniciado sem que o critério de aceitação do marco anterior seja comprovado em terminal:

| Marco | Escopo | Critério Objetivo de Aceitação (KPI) |
| :--- | :--- | :--- |
| **Marco 1 — Base Terrestre** | Open5GS (Docker) + OCUDU gNB + OAI UE conectados diretamente via ZMQ `ipc://` (banda `n78` ou `n256` sem atraso). | OAI UE obtém IP `10.45.1.2` em `oaitun_ue1`; `ping -I 10.45.1.2 10.53.1.2 -c 10` com **0% de perda**; `iperf3` UL/DL estável por 10 s. |
| **Marco 2 — NTN LEO Estático** | OCUDU em modo NTN Rel-17 (`n256`, `7.68 Msps`, `prach_config_index: 27`, `ta_common: 0`, `cell_specific_koffset: 16`, SIB19 ativo) + `channel_engine_cpp` nativo no host com atraso fixo LEO (`2.525200 ms` one-way, `19.394` amostras `cf32`, Doppler = `0`) + OAI UE com `position0`. | Attach bem-sucedido (`10.45.1.2`); `ping` retorna 0% de perda e aumento de RTT coerente com `2 × delay_one_way` (~17 ms sobre baseline ~12 ms); `iperf3` estável; `sample_slip = 0`. |
| **Marco 3 — LEO Dinâmico + `TapBridge`** | `orbital_hypatia_ns3/` publicando telemetria LEO + `TapBridge` transportando N2/N3 + `sib19_updater.py` via WebSocket + rampa de Doppler/delay no `channel_engine_cpp` (com opção OpenCL). | UE mantém conexão RRC durante passagem LEO contínua (elevação > 20°), com RTT variando conforme *slant range* + rota ISL e SIB19 atualizado sem queda de link. |
| **Marco 4 — Multi-Satélite** | Subida de `ns-sat-2` (`OCUDU gNB 2`) com portas `ipc://` próprias e mixagem/comutação no `channel_engine_cpp`. | Dois gNBs registrados simultaneamente no Open5GS via `TapBridge`; validação de troca de satélite / medição de vizinho conforme elevação. |
