/*
 * Cenário ns-3.43 (estilo Hypatia +Grid LEO ISL) com TapBridge UseBridge:
 *   - Modo legado (M3–M6): --tap-sat, --tap-sat2, --tap-sat3, --tap-gw (cadeia 3-hop)
 *   - Modo Marco 7 (N-sat): --topology=<topology.json> [--isl-delays-file=<isl_delays.json>]
 *       Cria dinamicamente N SatNodes/SatEdges + GwNode/GwEdge, instala CSMA + TapBridge
 *       em tap-sat-1..N (10.53.<subnet_octet>.254/24) e tap-gw-1 (10.53.1.254/24),
 *       constrói grafo ISL intra-plano/inter-plano com rotas shortest-path BFS e atualiza
 *       os delays ponto-a-ponto a cada 100 ms a partir das distâncias 3D reais.
 */

#include "ns3/core-module.h"
#include "ns3/csma-module.h"
#include "ns3/internet-module.h"
#include "ns3/network-module.h"
#include "ns3/point-to-point-module.h"
#include "ns3/tap-bridge-module.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <queue>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace ns3;

NS_LOG_COMPONENT_DEFINE("Ntn5gLeoIslBridge");

namespace {

bool JsonExtractNumber(const std::string& json, const std::string& key, double& out) {
    const std::string needle = "\"" + key + "\"";
    std::size_t pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\n' || json[pos] == '\r')) ++pos;
    char* end_ptr = nullptr;
    const double v = std::strtod(json.c_str() + pos, &end_ptr);
    if (end_ptr == json.c_str() + pos) return false;
    out = v;
    return true;
}

bool JsonExtractString(const std::string& json, const std::string& key, std::string& out) {
    const std::string needle = "\"" + key + "\"";
    std::size_t pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    pos = json.find('"', pos + 1);
    if (pos == std::string::npos) return false;
    std::size_t end = json.find('"', pos + 1);
    if (end == std::string::npos) return false;
    out = json.substr(pos + 1, end - pos - 1);
    return true;
}

std::size_t FindMatchingBrace(const std::string& json, std::size_t open_pos) {
    if (open_pos >= json.size() || json[open_pos] != '{') return std::string::npos;
    int depth = 0;
    bool in_str = false;
    bool esc = false;
    for (std::size_t i = open_pos; i < json.size(); ++i) {
        char c = json[i];
        if (in_str) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') in_str = false;
            continue;
        }
        if (c == '"') in_str = true;
        else if (c == '{') ++depth;
        else if (c == '}') {
            --depth;
            if (depth == 0) return i;
        }
    }
    return std::string::npos;
}

std::vector<std::string> ExtractArrayObjects(const std::string& json, const std::string& array_key) {
    std::vector<std::string> out;
    const std::string needle = "\"" + array_key + "\"";
    std::size_t pos = json.find(needle);
    if (pos == std::string::npos) return out;
    pos = json.find('[', pos + needle.size());
    if (pos == std::string::npos) return out;
    ++pos;
    while (pos < json.size()) {
        while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\n' || json[pos] == '\r' || json[pos] == ',')) ++pos;
        if (pos >= json.size() || json[pos] == ']') break;
        if (json[pos] != '{') break;
        std::size_t close_pos = FindMatchingBrace(json, pos);
        if (close_pos == std::string::npos) break;
        out.push_back(json.substr(pos, close_pos - pos + 1));
        pos = close_pos + 1;
    }
    return out;
}

std::string ReadWholeFile(const std::string& path) {
    std::ifstream ifs(path);
    if (!ifs) return "";
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

struct TopoSat {
    int index = 1;
    int subnet_octet = 10;
    std::string tap_dev;
};

struct TopoLink {
    int u = 1;
    int v = 2;
    double init_delay_ms = 5.0;
};

struct TopologySpec {
    std::vector<TopoSat> sats;
    std::vector<TopoLink> links;
    int feeder_sat_index = 1;
    double feeder_delay_ms = 5.0;
};

bool LoadTopologyJson(const std::string& path, TopologySpec& spec) {
    const std::string json = ReadWholeFile(path);
    if (json.empty()) return false;
    for (const auto& obj : ExtractArrayObjects(json, "satellites")) {
        TopoSat s;
        double v = 0.0;
        if (JsonExtractNumber(obj, "index", v)) s.index = static_cast<int>(v);
        if (JsonExtractNumber(obj, "subnet_octet", v)) s.subnet_octet = static_cast<int>(v);
        else s.subnet_octet = 10 * s.index;
        if (!JsonExtractString(obj, "tap_dev", s.tap_dev)) {
            s.tap_dev = "tap-sat-" + std::to_string(s.index);
        }
        spec.sats.push_back(s);
    }
    for (const auto& obj : ExtractArrayObjects(json, "isl_links")) {
        TopoLink lk;
        double v = 0.0;
        if (!JsonExtractNumber(obj, "u", v)) continue;
        lk.u = static_cast<int>(v);
        if (!JsonExtractNumber(obj, "v", v)) continue;
        lk.v = static_cast<int>(v);
        if (JsonExtractNumber(obj, "init_delay_ms", v)) lk.init_delay_ms = std::max(0.5, v);
        spec.links.push_back(lk);
    }
    const std::string f_needle = "\"feeder_link\"";
    std::size_t f_pos = json.find(f_needle);
    if (f_pos != std::string::npos) {
        std::size_t brace = json.find('{', f_pos + f_needle.size());
        std::size_t close_b = FindMatchingBrace(json, brace);
        if (brace != std::string::npos && close_b != std::string::npos) {
            std::string fobj = json.substr(brace, close_b - brace + 1);
            double v = 0.0;
            if (JsonExtractNumber(fobj, "sat_index", v)) spec.feeder_sat_index = static_cast<int>(v);
            if (JsonExtractNumber(fobj, "init_delay_ms", v)) spec.feeder_delay_ms = std::max(1.0, v);
        }
    } else if (!spec.sats.empty()) {
        spec.feeder_sat_index = spec.sats.back().index;
    }
    return !spec.sats.empty();
}

} // namespace

struct IslState {
    std::vector<Ptr<PointToPointChannel>> channels;
    std::map<std::pair<int, int>, Ptr<PointToPointChannel>> link_map;
    Ptr<PointToPointChannel> feeder_channel;
    std::vector<double> trace_one_way_ms;
    std::size_t tick = 0;
    double base_isl_one_way_ms = 10.0;
    double amp_isl_ms = 4.0;
    double period_s = 60.0;
    double update_ms = 100.0;
    std::string state_file = "/tmp/ntn5g/isl_state.json";
    std::string delays_file = "";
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
    if (!st->delays_file.empty()) {
        const std::string json = ReadWholeFile(st->delays_file);
        if (!json.empty()) {
            double feeder_ms = -1.0;
            if (JsonExtractNumber(json, "feeder_ms", feeder_ms) && feeder_ms > 0.0 && st->feeder_channel) {
                st->feeder_channel->SetAttribute("Delay", TimeValue(MilliSeconds(std::max(0.5, feeder_ms))));
            }
            double sum_isl = 0.0;
            int cnt_isl = 0;
            for (const auto& obj : ExtractArrayObjects(json, "links")) {
                double u_d = 0.0, v_d = 0.0, d_ms = 0.0;
                if (JsonExtractNumber(obj, "u", u_d) &&
                    JsonExtractNumber(obj, "v", v_d) &&
                    JsonExtractNumber(obj, "delay_ms", d_ms) &&
                    d_ms > 0.0) {
                    int a = static_cast<int>(u_d), b = static_cast<int>(v_d);
                    if (a > b) std::swap(a, b);
                    auto it = st->link_map.find({a, b});
                    if (it != st->link_map.end()) {
                        it->second->SetAttribute("Delay", TimeValue(MilliSeconds(std::max(0.5, d_ms))));
                    }
                    sum_isl += d_ms;
                    ++cnt_isl;
                }
            }
            if (feeder_ms > 0.0) {
                total_ms = feeder_ms + (cnt_isl > 0 ? sum_isl / static_cast<double>(cnt_isl) : 0.0);
            }
        }
        WriteStateJson(st->state_file, total_ms, st->tick);
        if (st->tick % 20 == 0) {
            std::cout << "[NS3-ISL-TOPO] t=" << std::fixed << std::setprecision(1)
                      << Simulator::Now().GetSeconds() << "s avg_path_ms=" << std::setprecision(3) << total_ms
                      << " links=" << st->link_map.size() << std::endl;
        }
    } else {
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

static int RunTopologyMode(const std::string& topo_path,
                           const std::string& tap_gw,
                           const std::string& delays_file,
                           const std::string& state_file,
                           const std::string& data_rate,
                           double duration_s) {
    TopologySpec spec;
    if (!LoadTopologyJson(topo_path, spec)) {
        std::cerr << "ERROR [NS3-ISL-TOPO]: failed to load " << topo_path << std::endl;
        return 2;
    }

    const int n_sats = static_cast<int>(spec.sats.size());
    const int gw_vid = n_sats; // Nó lógico 0..n_sats-1 = sats, n_sats = GwNode
    std::map<int, int> sat_idx_to_vid;
    for (int i = 0; i < n_sats; ++i) {
        sat_idx_to_vid[spec.sats[i].index] = i;
    }
    if (sat_idx_to_vid.find(spec.feeder_sat_index) == sat_idx_to_vid.end()) {
        spec.feeder_sat_index = spec.sats.back().index;
    }

    NodeContainer sat_edges, sat_nodes, gw_edge, gw_node;
    sat_edges.Create(n_sats);
    sat_nodes.Create(n_sats);
    gw_edge.Create(1);
    gw_node.Create(1);

    InternetStackHelper internet;
    internet.Install(sat_nodes);
    internet.Install(gw_node);

    Ipv4AddressHelper ipv4;
    TapBridgeHelper tap_bridge;
    tap_bridge.SetAttribute("Mode", StringValue("UseBridge"));

    // Instala CSMA + TapBridge para cada satélite (10.53.<subnet_octet>.254/24)
    for (int i = 0; i < n_sats; ++i) {
        CsmaHelper csma;
        csma.SetChannelAttribute("DataRate", StringValue("1Gbps"));
        csma.SetChannelAttribute("Delay", TimeValue(MicroSeconds(10)));
        NetDeviceContainer devs = csma.Install(NodeContainer(sat_edges.Get(i), sat_nodes.Get(i)));

        std::ostringstream base, gw_ip;
        base << "10.53." << spec.sats[i].subnet_octet << ".0";
        gw_ip << "10.53." << spec.sats[i].subnet_octet << ".254";
        ipv4.SetBase(base.str().c_str(), "255.255.255.0");
        ipv4.Assign(NetDeviceContainer(devs.Get(1)));
        Ptr<Ipv4> ip_obj = sat_nodes.Get(i)->GetObject<Ipv4>();
        uint32_t if_idx = ip_obj->GetInterfaceForDevice(devs.Get(1));
        ip_obj->RemoveAddress(if_idx, 0);
        ip_obj->AddAddress(if_idx, Ipv4InterfaceAddress(Ipv4Address(gw_ip.str().c_str()), Ipv4Mask("255.255.255.0")));

        tap_bridge.SetAttribute("DeviceName", StringValue(spec.sats[i].tap_dev));
        tap_bridge.Install(sat_edges.Get(i), devs.Get(0));
    }

    // Lado gateway / Open5GS (10.53.1.254/24)
    CsmaHelper csma_gw;
    csma_gw.SetChannelAttribute("DataRate", StringValue("1Gbps"));
    csma_gw.SetChannelAttribute("Delay", TimeValue(MicroSeconds(10)));
    NetDeviceContainer dev_gw_csma = csma_gw.Install(NodeContainer(gw_node.Get(0), gw_edge.Get(0)));
    ipv4.SetBase("10.53.1.0", "255.255.255.0");
    ipv4.Assign(NetDeviceContainer(dev_gw_csma.Get(0)));
    Ptr<Ipv4> ipv4_gw = gw_node.Get(0)->GetObject<Ipv4>();
    uint32_t idx_gw = ipv4_gw->GetInterfaceForDevice(dev_gw_csma.Get(0));
    ipv4_gw->RemoveAddress(idx_gw, 0);
    ipv4_gw->AddAddress(idx_gw, Ipv4InterfaceAddress(Ipv4Address("10.53.1.254"), Ipv4Mask("255.255.255.0")));
    tap_bridge.SetAttribute("DeviceName", StringValue(tap_gw));
    tap_bridge.Install(gw_edge.Get(0), dev_gw_csma.Get(1));

    struct AdjEdge {
        int to_vid;
        uint32_t out_if;
        Ipv4Address next_hop;
    };
    std::vector<std::vector<AdjEdge>> adj(n_sats + 1);
    IslState isl_state;
    isl_state.delays_file = delays_file;
    isl_state.state_file = state_file;

    // Links ISL intra/inter-plano (10.60.<e>.0/30)
    int edge_num = 1;
    for (const auto& lk : spec.links) {
        auto it_u = sat_idx_to_vid.find(lk.u);
        auto it_v = sat_idx_to_vid.find(lk.v);
        if (it_u == sat_idx_to_vid.end() || it_v == sat_idx_to_vid.end()) continue;
        int vu = it_u->second;
        int vv = it_v->second;

        PointToPointHelper p2p;
        p2p.SetDeviceAttribute("DataRate", StringValue(data_rate));
        p2p.SetChannelAttribute("Delay", TimeValue(MilliSeconds(lk.init_delay_ms)));
        NetDeviceContainer d = p2p.Install(sat_nodes.Get(vu), sat_nodes.Get(vv));

        std::ostringstream sub;
        sub << "10.60." << edge_num++ << ".0";
        ipv4.SetBase(sub.str().c_str(), "255.255.255.252");
        Ipv4InterfaceContainer ifs = ipv4.Assign(d);

        uint32_t if_u = sat_nodes.Get(vu)->GetObject<Ipv4>()->GetInterfaceForDevice(d.Get(0));
        uint32_t if_v = sat_nodes.Get(vv)->GetObject<Ipv4>()->GetInterfaceForDevice(d.Get(1));
        adj[vu].push_back({vv, if_u, ifs.GetAddress(1)});
        adj[vv].push_back({vu, if_v, ifs.GetAddress(0)});

        int a = std::min(lk.u, lk.v), b = std::max(lk.u, lk.v);
        auto ch = DynamicCast<PointToPointChannel>(d.Get(0)->GetChannel());
        isl_state.channels.push_back(ch);
        isl_state.link_map[{a, b}] = ch;
    }

    // Link feeder (10.61.0.0/30): feeder_sat <-> GwNode
    {
        int vf = sat_idx_to_vid[spec.feeder_sat_index];
        PointToPointHelper p2p;
        p2p.SetDeviceAttribute("DataRate", StringValue(data_rate));
        p2p.SetChannelAttribute("Delay", TimeValue(MilliSeconds(spec.feeder_delay_ms)));
        NetDeviceContainer d = p2p.Install(sat_nodes.Get(vf), gw_node.Get(0));
        ipv4.SetBase("10.61.0.0", "255.255.255.252");
        Ipv4InterfaceContainer ifs = ipv4.Assign(d);

        uint32_t if_f = sat_nodes.Get(vf)->GetObject<Ipv4>()->GetInterfaceForDevice(d.Get(0));
        uint32_t if_g = gw_node.Get(0)->GetObject<Ipv4>()->GetInterfaceForDevice(d.Get(1));
        adj[vf].push_back({gw_vid, if_f, ifs.GetAddress(1)});
        adj[gw_vid].push_back({vf, if_g, ifs.GetAddress(0)});

        auto ch = DynamicCast<PointToPointChannel>(d.Get(0)->GetChannel());
        isl_state.feeder_channel = ch;
        isl_state.channels.push_back(ch);
    }

    // Roteamento estático shortest-path via BFS para todos os pares (N sats + GwNode)
    Ipv4StaticRoutingHelper static_rt;
    for (int src = 0; src <= n_sats; ++src) {
        std::vector<int> first_edge_idx(n_sats + 1, -1);
        std::vector<bool> visited(n_sats + 1, false);
        std::queue<int> q;
        visited[src] = true;
        for (std::size_t ei = 0; ei < adj[src].size(); ++ei) {
            int nb = adj[src][ei].to_vid;
            if (!visited[nb]) {
                visited[nb] = true;
                first_edge_idx[nb] = static_cast<int>(ei);
                q.push(nb);
            }
        }
        while (!q.empty()) {
            int cur = q.front();
            q.pop();
            for (const auto& e : adj[cur]) {
                if (!visited[e.to_vid]) {
                    visited[e.to_vid] = true;
                    first_edge_idx[e.to_vid] = first_edge_idx[cur];
                    q.push(e.to_vid);
                }
            }
        }

        Ptr<Node> src_node = (src == gw_vid) ? gw_node.Get(0) : sat_nodes.Get(src);
        Ptr<Ipv4StaticRouting> rt = static_rt.GetStaticRouting(src_node->GetObject<Ipv4>());
        for (int dst = 0; dst <= n_sats; ++dst) {
            if (dst == src || first_edge_idx[dst] < 0) continue;
            const auto& fe = adj[src][static_cast<std::size_t>(first_edge_idx[dst])];
            std::ostringstream sub;
            if (dst == gw_vid) {
                sub << "10.53.1.0";
            } else {
                sub << "10.53." << spec.sats[dst].subnet_octet << ".0";
            }
            rt->AddNetworkRouteTo(Ipv4Address(sub.str().c_str()), Ipv4Mask("255.255.255.0"), fe.next_hop, fe.out_if);
        }
    }

    WriteStateJson(state_file, spec.feeder_delay_ms, 0);
    Simulator::Schedule(MilliSeconds(100), &UpdateIslDelays, &isl_state);

    std::cout << "=== [NS3-ISL] Ready (topology=" << topo_path << "): N=" << n_sats
              << " sats, isl_links=" << isl_state.link_map.size()
              << ", feeder_sat=" << spec.feeder_sat_index
              << " (" << spec.feeder_delay_ms << "ms) -> " << tap_gw << " (10.53.1.254) ==="
              << std::endl;

    Simulator::Stop(Seconds(duration_s));
    Simulator::Run();
    Simulator::Destroy();
    return 0;
}

int main(int argc, char* argv[]) {
    std::string tap_sat = "tap-sat-1";
    std::string tap_sat2 = "";
    std::string tap_sat3 = "";
    std::string tap_gw = "tap-gw-1";
    std::string trace_csv = "";
    std::string state_file = "/tmp/ntn5g/isl_state.json";
    std::string topology = "";
    std::string isl_delays_file = "";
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
    cmd.AddValue("topology", "Optional Marco 7 topology.json for dynamic N-sat ISL graph", topology);
    cmd.AddValue("isl-delays-file", "Optional JSON updated at 10 Hz with real 3D ISL delays", isl_delays_file);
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

    if (!topology.empty()) {
        return RunTopologyMode(topology, tap_gw, isl_delays_file, state_file, data_rate, duration_s);
    }

    // === Modo legado M3–M6 (1..3 satélites em cadeia fixa) ===
    NodeContainer sat_edge1, sat_edge2, sat_edge3, gw_edge, sat_nodes, gw_node;
    sat_edge1.Create(1);
    gw_edge.Create(1);
    sat_nodes.Create(3);
    gw_node.Create(1);

    InternetStackHelper internet;
    internet.Install(sat_nodes);
    internet.Install(gw_node);

    CsmaHelper csma_sat1;
    csma_sat1.SetChannelAttribute("DataRate", StringValue("1Gbps"));
    csma_sat1.SetChannelAttribute("Delay", TimeValue(MicroSeconds(10)));
    NetDeviceContainer dev_sat1_csma = csma_sat1.Install(NodeContainer(sat_edge1.Get(0), sat_nodes.Get(0)));

    NetDeviceContainer dev_sat2_csma;
    if (!tap_sat2.empty()) {
        sat_edge2.Create(1);
        CsmaHelper csma_sat2;
        csma_sat2.SetChannelAttribute("DataRate", StringValue("1Gbps"));
        csma_sat2.SetChannelAttribute("Delay", TimeValue(MicroSeconds(10)));
        dev_sat2_csma = csma_sat2.Install(NodeContainer(sat_edge2.Get(0), sat_nodes.Get(1)));
    }

    NetDeviceContainer dev_sat3_csma;
    if (!tap_sat3.empty()) {
        sat_edge3.Create(1);
        CsmaHelper csma_sat3;
        csma_sat3.SetChannelAttribute("DataRate", StringValue("1Gbps"));
        csma_sat3.SetChannelAttribute("Delay", TimeValue(MicroSeconds(10)));
        dev_sat3_csma = csma_sat3.Install(NodeContainer(sat_edge3.Get(0), sat_nodes.Get(2)));
    }

    CsmaHelper csma_gw;
    csma_gw.SetChannelAttribute("DataRate", StringValue("1Gbps"));
    csma_gw.SetChannelAttribute("Delay", TimeValue(MicroSeconds(10)));
    NetDeviceContainer dev_gw_csma = csma_gw.Install(NodeContainer(gw_node.Get(0), gw_edge.Get(0)));

    PointToPointHelper p2p;
    p2p.SetDeviceAttribute("DataRate", StringValue(data_rate));
    const double init_hop_ms = base_isl_ms / 3.0;
    p2p.SetChannelAttribute("Delay", TimeValue(MilliSeconds(init_hop_ms)));

    NetDeviceContainer isl0 = p2p.Install(sat_nodes.Get(0), sat_nodes.Get(1));
    NetDeviceContainer isl1 = p2p.Install(sat_nodes.Get(1), sat_nodes.Get(2));
    NetDeviceContainer feeder = p2p.Install(sat_nodes.Get(2), gw_node.Get(0));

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

    Ipv4StaticRoutingHelper static_rt;
    uint32_t sat0_to_sat1_if = sat_nodes.Get(0)->GetObject<Ipv4>()->GetInterfaceForDevice(isl0.Get(0));
    uint32_t sat1_to_sat0_if = sat_nodes.Get(1)->GetObject<Ipv4>()->GetInterfaceForDevice(isl0.Get(1));
    uint32_t sat1_to_sat2_if = sat_nodes.Get(1)->GetObject<Ipv4>()->GetInterfaceForDevice(isl1.Get(0));
    uint32_t sat2_to_sat1_if = sat_nodes.Get(2)->GetObject<Ipv4>()->GetInterfaceForDevice(isl1.Get(1));
    uint32_t sat2_to_gw_if   = sat_nodes.Get(2)->GetObject<Ipv4>()->GetInterfaceForDevice(feeder.Get(0));
    uint32_t gw_to_sat2_if   = gw_node.Get(0)->GetObject<Ipv4>()->GetInterfaceForDevice(feeder.Get(1));

    static_rt.GetStaticRouting(sat_nodes.Get(0)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.1.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.1.2"), sat0_to_sat1_if);
    static_rt.GetStaticRouting(sat_nodes.Get(0)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.20.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.1.2"), sat0_to_sat1_if);
    static_rt.GetStaticRouting(sat_nodes.Get(0)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.30.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.1.2"), sat0_to_sat1_if);

    static_rt.GetStaticRouting(sat_nodes.Get(1)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.1.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.2.2"), sat1_to_sat2_if);
    static_rt.GetStaticRouting(sat_nodes.Get(1)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.30.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.2.2"), sat1_to_sat2_if);
    static_rt.GetStaticRouting(sat_nodes.Get(1)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.10.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.1.1"), sat1_to_sat0_if);

    static_rt.GetStaticRouting(sat_nodes.Get(2)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.1.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.3.2"), sat2_to_gw_if);
    static_rt.GetStaticRouting(sat_nodes.Get(2)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.10.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.2.1"), sat2_to_sat1_if);
    static_rt.GetStaticRouting(sat_nodes.Get(2)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.20.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.2.1"), sat2_to_sat1_if);

    static_rt.GetStaticRouting(gw_node.Get(0)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.10.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.3.1"), gw_to_sat2_if);
    static_rt.GetStaticRouting(gw_node.Get(0)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.20.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.3.1"), gw_to_sat2_if);
    static_rt.GetStaticRouting(gw_node.Get(0)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("10.53.30.0"), Ipv4Mask("255.255.255.0"), Ipv4Address("10.60.3.1"), gw_to_sat2_if);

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
