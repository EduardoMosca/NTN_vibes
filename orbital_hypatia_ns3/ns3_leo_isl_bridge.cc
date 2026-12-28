/*
 * Cenário ns-3.43 (estilo Hypatia +Grid LEO ISL) com TapBridge UseBridge (single ou multi-satélite):
 *   SatEdge1 (tap-sat-1) --CSMA(10.53.10.0/24)--> SatNode[0] (10.53.10.254)
 *     --ISL0(10.60.1.0/30)--> SatNode[1] (10.53.20.254) <--CSMA(10.53.20.0/24)-- SatEdge2 (tap-sat-2, opcional)
 *     --ISL1(10.60.2.0/30)--> SatNode[2] (10.53.30.254) <--CSMA(10.53.30.0/24)-- SatEdge3 (tap-sat-3, opcional)
 *     --Feeder(10.60.3.0/30)--> GwNode (10.53.1.254)
 *     --CSMA(10.53.1.0/24)--> GwEdge (tap-gw-1)
 *
 * Sub-redes distintas (10.53.10.0/24, 10.53.20.0/24 e 10.53.30.0/24) evitam conflito de ARP no XnAP
 * e garantem que N2/N3 e XnAP atravessam diretamente os links ISL do ns-3.43.
 */

#include "ns3/core-module.h"
#include "ns3/csma-module.h"
#include "ns3/internet-module.h"
#include "ns3/network-module.h"
#include "ns3/point-to-point-module.h"
#include "ns3/tap-bridge-module.h"

#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

using namespace ns3;

NS_LOG_COMPONENT_DEFINE("Ntn5gLeoIslBridge");

struct IslState {
    std::vector<Ptr<PointToPointChannel>> channels;
    std::vector<double> trace_one_way_ms;
    std::size_t tick = 0;
    double base_isl_one_way_ms = 10.0;
    double amp_isl_ms = 4.0;
    double period_s = 60.0;
    double update_ms = 100.0;
    std::string state_file = "/tmp/ntn5g/isl_state.json";
};

static void WriteStateJson(const std::string& path, double total_one_way_ms, std::size_t tick) {
    if (path.empty()) return;
    std::string tmp = path + ".tmp";
    std::ofstream ofs(tmp, std::ios::trunc);
    if (!ofs) return;
    ofs << std::fixed << std::setprecision(3)
        << "{\"tick\":" << tick
        << ",\"isl_delay_ms\":" << total_one_way_ms
        << ",\"isl_rtt_ms\":" << (2.0 * total_one_way_ms)
        << "}\n";
    ofs.close();
    std::rename(tmp.c_str(), path.c_str());
}

static void UpdateIslDelays(IslState* st) {
    double total_ms = st->base_isl_one_way_ms;
    if (!st->trace_one_way_ms.empty()) {
        std::size_t idx = std::min(st->tick, st->trace_one_way_ms.size() - 1);
        total_ms = st->trace_one_way_ms[idx];
    } else if (st->amp_isl_ms > 0.0) {
        double t_s = Simulator::Now().GetSeconds();
        total_ms = st->base_isl_one_way_ms +
                   st->amp_isl_ms * std::sin(2.0 * M_PI * t_s / st->period_s);
        if (total_ms < 0.5) total_ms = 0.5;
    }

    const double per_hop_ms = total_ms / static_cast<double>(st->channels.size());
    for (auto& ch : st->channels) {
        ch->SetAttribute("Delay", TimeValue(MilliSeconds(per_hop_ms)));
    }
    WriteStateJson(st->state_file, total_ms, st->tick);

    if (st->tick % 10 == 0) {
        std::cout << "[NS3-ISL] t=" << std::fixed << std::setprecision(1)
                  << Simulator::Now().GetSeconds() << "s"
                  << " one_way_isl_ms=" << std::setprecision(3) << total_ms
                  << " (per_hop=" << per_hop_ms << "ms x " << st->channels.size() << " hops)"
                  << std::endl;
    }

    ++st->tick;
    Simulator::Schedule(MilliSeconds(st->update_ms), &UpdateIslDelays, st);
}

static void LoadTraceCsv(const std::string& path, std::vector<double>& out) {
    std::ifstream ifs(path);
    if (!ifs) return;
    std::string line;
    bool first = true;
    while (std::getline(ifs, line)) {
        if (line.empty()) continue;
        if (first && line.find("isl") != std::string::npos) {
            first = false;
            continue;
        }
        first = false;
        std::stringstream ss(line);
        std::string tok;
        double last_val = -1.0;
        while (std::getline(ss, tok, ',')) {
            try { last_val = std::stod(tok); } catch (...) {}
        }
        if (last_val > 0.0) out.push_back(last_val);
    }
}

int main(int argc, char* argv[]) {
    std::string tap_sat = "tap-sat-1";
    std::string tap_sat2 = "";
    std::string tap_sat3 = "";
    std::string tap_gw = "tap-gw-1";
    std::string trace_csv = "";
    std::string state_file = "/tmp/ntn5g/isl_state.json";
    double base_isl_ms = 10.0;
    double amp_isl_ms = 4.0;
    double period_s = 60.0;
    double duration_s = 180.0;
    std::string data_rate = "100Mbps";

    CommandLine cmd(__FILE__);
    cmd.AddValue("tap-sat", "Linux tap device connected to br-sat-1", tap_sat);
    cmd.AddValue("tap-sat2", "Optional Linux tap device connected to br-sat-2 (Marco 4)", tap_sat2);
    cmd.AddValue("tap-sat3", "Optional Linux tap device connected to br-sat-3 (Marco 6)", tap_sat3);
    cmd.AddValue("tap-gw", "Linux tap device connected to Open5GS bridge", tap_gw);
    cmd.AddValue("base-isl-ms", "Baseline one-way ISL+feeder delay (ms)", base_isl_ms);
    cmd.AddValue("amp-isl-ms", "Dynamic sinusoidal swing amplitude (ms, 0 = static)", amp_isl_ms);
    cmd.AddValue("period-s", "Dynamic ISL delay period (s)", period_s);
    cmd.AddValue("duration-s", "Simulation wall-clock duration (s)", duration_s);
    cmd.AddValue("data-rate", "ISL link data rate", data_rate);
    cmd.AddValue("trace-csv", "Optional Hypatia CSV trace (last col = one-way isl_delay_ms)", trace_csv);
    cmd.AddValue("state-file", "JSON file updated every 100 ms with isl_delay_ms", state_file);
    cmd.Parse(argc, argv);

    GlobalValue::Bind("SimulatorImplementationType", StringValue("ns3::RealtimeSimulatorImpl"));
    GlobalValue::Bind("ChecksumEnabled", BooleanValue(true));

    NodeContainer sat_edge1, sat_edge2, sat_edge3, gw_edge, sat_nodes, gw_node;
    sat_edge1.Create(1);
    gw_edge.Create(1);
    sat_nodes.Create(3);
    gw_node.Create(1);

    InternetStackHelper internet;
    internet.Install(sat_nodes);
    internet.Install(gw_node);

    // Lado satélite 1 (L2 CSMA + TapBridge UseBridge em tap-sat-1)
    CsmaHelper csma_sat1;
    csma_sat1.SetChannelAttribute("DataRate", StringValue("1Gbps"));
    csma_sat1.SetChannelAttribute("Delay", TimeValue(MicroSeconds(10)));
    NetDeviceContainer dev_sat1_csma = csma_sat1.Install(NodeContainer(sat_edge1.Get(0), sat_nodes.Get(0)));

    // Lado satélite 2 opcional (Marco 4: L2 CSMA + TapBridge UseBridge em tap-sat-2)
    NetDeviceContainer dev_sat2_csma;
    if (!tap_sat2.empty()) {
        sat_edge2.Create(1);
        CsmaHelper csma_sat2;
        csma_sat2.SetChannelAttribute("DataRate", StringValue("1Gbps"));
        csma_sat2.SetChannelAttribute("Delay", TimeValue(MicroSeconds(10)));
        dev_sat2_csma = csma_sat2.Install(NodeContainer(sat_edge2.Get(0), sat_nodes.Get(1)));
    }

    // Lado satélite 3 opcional (Marco 6: L2 CSMA + TapBridge UseBridge em tap-sat-3)
    NetDeviceContainer dev_sat3_csma;
    if (!tap_sat3.empty()) {
        sat_edge3.Create(1);
        CsmaHelper csma_sat3;
        csma_sat3.SetChannelAttribute("DataRate", StringValue("1Gbps"));
        csma_sat3.SetChannelAttribute("Delay", TimeValue(MicroSeconds(10)));
        dev_sat3_csma = csma_sat3.Install(NodeContainer(sat_edge3.Get(0), sat_nodes.Get(2)));
    }

    // Lado gateway (L2 CSMA + TapBridge UseBridge em tap-gw-1)
    CsmaHelper csma_gw;
    csma_gw.SetChannelAttribute("DataRate", StringValue("1Gbps"));
    csma_gw.SetChannelAttribute("Delay", TimeValue(MicroSeconds(10)));
    NetDeviceContainer dev_gw_csma = csma_gw.Install(NodeContainer(gw_node.Get(0), gw_edge.Get(0)));

    // Cadeia ISL + Feeder (3 hops dinâmicos, passo 100 ms)
    PointToPointHelper p2p;
    p2p.SetDeviceAttribute("DataRate", StringValue(data_rate));
    const double init_hop_ms = base_isl_ms / 3.0;
    p2p.SetChannelAttribute("Delay", TimeValue(MilliSeconds(init_hop_ms)));

    NetDeviceContainer isl0 = p2p.Install(sat_nodes.Get(0), sat_nodes.Get(1));
    NetDeviceContainer isl1 = p2p.Install(sat_nodes.Get(1), sat_nodes.Get(2));
    NetDeviceContainer feeder = p2p.Install(sat_nodes.Get(2), gw_node.Get(0));

    // Endereçamento IPv4 (sub-redes distintas para sat1 e sat2)
    Ipv4AddressHelper ipv4;
    ipv4.SetBase("10.53.10.0", "255.255.255.0");
    ipv4.Assign(NetDeviceContainer(dev_sat1_csma.Get(1)));
    Ptr<Ipv4> ipv4_sat0 = sat_nodes.Get(0)->GetObject<Ipv4>();
    uint32_t idx_sat0 = ipv4_sat0->GetInterfaceForDevice(dev_sat1_csma.Get(1));
    ipv4_sat0->RemoveAddress(idx_sat0, 0);
    ipv4_sat0->AddAddress(idx_sat0, Ipv4InterfaceAddress(Ipv4Address("10.53.10.254"), Ipv4Mask("255.255.255.0")));

    if (!tap_sat2.empty()) {
        ipv4.SetBase("10.53.20.0", "255.255.255.0");
        ipv4.Assign(NetDeviceContainer(dev_sat2_csma.Get(1)));
        Ptr<Ipv4> ipv4_sat1 = sat_nodes.Get(1)->GetObject<Ipv4>();
        uint32_t idx_sat1 = ipv4_sat1->GetInterfaceForDevice(dev_sat2_csma.Get(1));
        ipv4_sat1->RemoveAddress(idx_sat1, 0);
        ipv4_sat1->AddAddress(idx_sat1, Ipv4InterfaceAddress(Ipv4Address("10.53.20.254"), Ipv4Mask("255.255.255.0")));
    }

    if (!tap_sat3.empty()) {
        ipv4.SetBase("10.53.30.0", "255.255.255.0");
        ipv4.Assign(NetDeviceContainer(dev_sat3_csma.Get(1)));
        Ptr<Ipv4> ipv4_sat2 = sat_nodes.Get(2)->GetObject<Ipv4>();
        uint32_t idx_sat2 = ipv4_sat2->GetInterfaceForDevice(dev_sat3_csma.Get(1));
        ipv4_sat2->RemoveAddress(idx_sat2, 0);
        ipv4_sat2->AddAddress(idx_sat2, Ipv4InterfaceAddress(Ipv4Address("10.53.30.254"), Ipv4Mask("255.255.255.0")));
    }

    ipv4.SetBase("10.53.1.0", "255.255.255.0");
    ipv4.Assign(NetDeviceContainer(dev_gw_csma.Get(0)));
    Ptr<Ipv4> ipv4_gw = gw_node.Get(0)->GetObject<Ipv4>();
    uint32_t idx_gw = ipv4_gw->GetInterfaceForDevice(dev_gw_csma.Get(0));
    ipv4_gw->RemoveAddress(idx_gw, 0);
    ipv4_gw->AddAddress(idx_gw, Ipv4InterfaceAddress(Ipv4Address("10.53.1.254"), Ipv4Mask("255.255.255.0")));

    ipv4.SetBase("10.60.1.0", "255.255.255.252");
    ipv4.Assign(isl0);
    ipv4.SetBase("10.60.2.0", "255.255.255.252");
    ipv4.Assign(isl1);
    ipv4.SetBase("10.60.3.0", "255.255.255.252");
    ipv4.Assign(feeder);

    // Roteamento estático pelos links ISL (lookup dinâmico do índice da interface para segurança com/sem sat2)
    Ipv4StaticRoutingHelper static_rt;
    uint32_t sat0_to_sat1_if = sat_nodes.Get(0)->GetObject<Ipv4>()->GetInterfaceForDevice(isl0.Get(0));
    uint32_t sat1_to_sat0_if = sat_nodes.Get(1)->GetObject<Ipv4>()->GetInterfaceForDevice(isl0.Get(1));
    uint32_t sat1_to_sat2_if = sat_nodes.Get(1)->GetObject<Ipv4>()->GetInterfaceForDevice(isl1.Get(0));
    uint32_t sat2_to_sat1_if = sat_nodes.Get(2)->GetObject<Ipv4>()->GetInterfaceForDevice(isl1.Get(1));
    uint32_t sat2_to_gw_if   = sat_nodes.Get(2)->GetObject<Ipv4>()->GetInterfaceForDevice(feeder.Get(0));
    uint32_t gw_to_sat2_if   = gw_node.Get(0)->GetObject<Ipv4>()->GetInterfaceForDevice(feeder.Get(1));

    // SatNode[0]: alcanca Open5GS (10.53.1.0/24), Sat2 (10.53.20.0/24) e Sat3 (10.53.30.0/24) via ISL0
    static_rt.GetStaticRouting(sat_nodes.Get(0)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.1.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.1.2"), sat0_to_sat1_if);
    static_rt.GetStaticRouting(sat_nodes.Get(0)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.20.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.1.2"), sat0_to_sat1_if);
    static_rt.GetStaticRouting(sat_nodes.Get(0)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.30.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.1.2"), sat0_to_sat1_if);

    // SatNode[1]: alcança Open5GS e Sat3 via ISL1 e Sat1 via ISL0 (10.53.20.0/24 é diretamente conectado quando sat2 ativo)
    static_rt.GetStaticRouting(sat_nodes.Get(1)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.1.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.2.2"), sat1_to_sat2_if);
    static_rt.GetStaticRouting(sat_nodes.Get(1)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.30.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.2.2"), sat1_to_sat2_if);
    static_rt.GetStaticRouting(sat_nodes.Get(1)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.10.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.1.1"), sat1_to_sat0_if);

    // SatNode[2]: alcança Open5GS via feeder e Sat1/Sat2 via ISL1
    static_rt.GetStaticRouting(sat_nodes.Get(2)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.1.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.3.2"), sat2_to_gw_if);
    static_rt.GetStaticRouting(sat_nodes.Get(2)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.10.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.2.1"), sat2_to_sat1_if);
    static_rt.GetStaticRouting(sat_nodes.Get(2)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.20.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.2.1"), sat2_to_sat1_if);

    // GwNode: alcança Sat1, Sat2 e Sat3 via feeder
    static_rt.GetStaticRouting(gw_node.Get(0)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.10.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.3.1"), gw_to_sat2_if);
    static_rt.GetStaticRouting(gw_node.Get(0)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.20.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.3.1"), gw_to_sat2_if);
    static_rt.GetStaticRouting(gw_node.Get(0)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.30.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.3.1"), gw_to_sat2_if);

    // Instala TapBridges (modo UseBridge)
    TapBridgeHelper tap_bridge;
    tap_bridge.SetAttribute("Mode", StringValue("UseBridge"));
    tap_bridge.SetAttribute("DeviceName", StringValue(tap_sat));
    tap_bridge.Install(sat_edge1.Get(0), dev_sat1_csma.Get(0));

    if (!tap_sat2.empty()) {
        tap_bridge.SetAttribute("DeviceName", StringValue(tap_sat2));
        tap_bridge.Install(sat_edge2.Get(0), dev_sat2_csma.Get(0));
    }

    if (!tap_sat3.empty()) {
        tap_bridge.SetAttribute("DeviceName", StringValue(tap_sat3));
        tap_bridge.Install(sat_edge3.Get(0), dev_sat3_csma.Get(0));
    }

    tap_bridge.SetAttribute("DeviceName", StringValue(tap_gw));
    tap_bridge.Install(gw_edge.Get(0), dev_gw_csma.Get(1));

    IslState isl_state;
    isl_state.channels = {
        DynamicCast<PointToPointChannel>(isl0.Get(0)->GetChannel()),
        DynamicCast<PointToPointChannel>(isl1.Get(0)->GetChannel()),
        DynamicCast<PointToPointChannel>(feeder.Get(0)->GetChannel()),
    };
    isl_state.base_isl_one_way_ms = base_isl_ms;
    isl_state.amp_isl_ms = amp_isl_ms;
    isl_state.period_s = period_s;
    isl_state.state_file = state_file;
    if (!trace_csv.empty()) {
        LoadTraceCsv(trace_csv, isl_state.trace_one_way_ms);
    }

    WriteStateJson(state_file, base_isl_ms, 0);
    Simulator::Schedule(MilliSeconds(100), &UpdateIslDelays, &isl_state);

    std::cout << "=== [NS3-ISL] Ready: " << tap_sat << " (10.53.10.254)"
              << (tap_sat2.empty() ? "" : " + " + tap_sat2 + " (10.53.20.254)")
              << (tap_sat3.empty() ? "" : " + " + tap_sat3 + " (10.53.30.254)")
              << " <--3-hop ISL--> " << tap_gw << " (10.53.1.254)"
              << ", base_isl_ms=" << base_isl_ms << ", amp_isl_ms=" << amp_isl_ms << " ==="
              << std::endl;

    Simulator::Stop(Seconds(duration_s));
    Simulator::Run();
    Simulator::Destroy();
    return 0;
}
