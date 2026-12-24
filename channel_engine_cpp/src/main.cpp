#include "dual_sat_mixer.hpp"
#include "dynamic_leo_dsp.hpp"
#include "fixed_delay_line.hpp"
#include "opencl_leo_dsp.hpp"
#include "telemetry_subscriber.hpp"
#include "zmq_ipc_transport.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <zmq.h>

namespace {

std::atomic<bool> g_running{true};
std::mutex g_log_mutex;

void handle_signal(int) {
    g_running.store(false, std::memory_order_relaxed);
}

void log_line(const std::string& line) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    std::cout << line << std::endl;
}

struct DirectionStats {
    std::atomic<std::uint64_t> samples{0};
    std::atomic<std::uint64_t> blocks{0};
    std::atomic<std::uint64_t> slip{0};
    std::atomic<std::uint64_t> total_loop_us{0};
    std::atomic<std::uint64_t> max_loop_us{0};
};

void update_max(std::atomic<std::uint64_t>& target, std::uint64_t value) {
    std::uint64_t current = target.load(std::memory_order_relaxed);
    while (value > current && !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
    }
}

struct Config {
    std::string mode = "static";       // static | leo | multi-leo
    std::string backend = "cpu";       // cpu | opencl
    bool realtime_pace = false;        // true por padrão em --mode leo / multi-leo
    bool realtime_pace_explicit = false;
    bool ho_gain_profile = false;      // rampa determinística de potência p/ Event A3 (Marco 5)
    double ho_hold_s = 12.0;
    double ho_ramp_s = 16.0;
    double srate_hz = 7.68e6;
    double delay_ms = 2.525200;
    double max_delay_ms = 12.0;        // Suficiente para LEO ~600 km até baixa elevação (~2000 km+)
    double fspl_ref_db = 154.8;
    float noise_dbfs = -200.0f;        // <= -150 desabilita AWGN
    std::string dl_in = "ipc:///tmp/ntn5g/sat1_dl_in.ipc";
    std::string dl_in2 = "ipc:///tmp/ntn5g/sat2_dl_in.ipc";
    std::string dl_out = "ipc:///tmp/ntn5g/ue1_dl_in.ipc";
    std::string ul_in = "ipc:///tmp/ntn5g/ue1_ul_in.ipc";
    std::string ul_out = "ipc:///tmp/ntn5g/sat1_ul_out.ipc";
    std::string ul_out2 = "ipc:///tmp/ntn5g/sat2_ul_out.ipc";
    std::string telemetry_ep = "ipc:///tmp/ntn5g/orbital_telemetry.ipc";
    std::string kernel_path = "channel_engine_cpp/kernels/ntn_channel.cl";
    int stats_ms = 1000;
};

float db_to_linear_amp(double db) {
    return static_cast<float>(std::pow(10.0, db / 20.0));
}

void run_direction(void* zmq_ctx,
                   const std::string& name,
                   bool is_dl,
                   const std::string& in_ep,
                   const std::string& out_ep,
                   const Config& cfg,
                   const ntn::TelemetrySubscriber* telemetry,
                   DirectionStats& stats) {
    using Clock = std::chrono::steady_clock;

    ntn::ZmqIpcTransport transport(zmq_ctx, in_ep, out_ep, g_running);
    const auto init_delay_samples = static_cast<std::size_t>(
        std::llround(cfg.delay_ms * 1e-3 * cfg.srate_hz));
    const auto max_delay_samples = static_cast<std::size_t>(
        std::llround(cfg.max_delay_ms * 1e-3 * cfg.srate_hz));
    const float noise_std = (cfg.noise_dbfs > -150.0f) ? db_to_linear_amp(cfg.noise_dbfs) : 0.0f;

    std::unique_ptr<ntn::FixedDelayLine> static_dsp;
    std::unique_ptr<ntn::DynamicLeoDsp> cpu_leo_dsp;
    std::unique_ptr<ntn::OpenCLLeoDsp> ocl_leo_dsp;
    std::string active_backend = "CPU-Static";

    if (cfg.mode == "static") {
        static_dsp = std::make_unique<ntn::FixedDelayLine>(init_delay_samples);
    } else {
        ntn::LeoChannelParams init_params;
        init_params.delay_samples = static_cast<double>(init_delay_samples);
        init_params.doppler_hz = 0.0;
        init_params.gain_linear = 1.0f;
        init_params.noise_std = noise_std;
        if (cfg.backend == "opencl" && ntn::OpenCLLeoDsp::is_available()) {
            try {
                ocl_leo_dsp = std::make_unique<ntn::OpenCLLeoDsp>(
                    cfg.srate_hz, max_delay_samples, 131072, init_params, cfg.kernel_path);
                active_backend = "OpenCL(" + ocl_leo_dsp->device_name() + ")";
            } catch (const std::exception& e) {
                log_line("[" + name + "] OpenCL init fallback -> CPU: " + e.what());
            }
        }
        if (!ocl_leo_dsp) {
            cpu_leo_dsp = std::make_unique<ntn::DynamicLeoDsp>(cfg.srate_hz, max_delay_samples, init_params);
            active_backend = "CPU-Farrow";
        }
    }

    log_line("[" + name + "] Ready: " + in_ep + " -> " + out_ep +
             " (mode=" + cfg.mode + ", backend=" + active_backend +
             ", delay_samples=" + std::to_string(init_delay_samples) + ")");

    std::vector<ntn::Cf32> buf;
    std::uint64_t last_tel_seq = UINT64_MAX;
    const bool do_pace = is_dl && cfg.realtime_pace;
    bool pace_started = false;
    Clock::time_point pace_origin{};
    std::uint64_t paced_samples = 0;

    while (g_running.load(std::memory_order_relaxed)) {
        const auto t0 = Clock::now();
        if (!transport.recv_block(buf)) {
            break;
        }
        if (do_pace && !pace_started && !buf.empty()) {
            pace_origin = Clock::now();
            pace_started = true;
        }

        if (telemetry && (cpu_leo_dsp || ocl_leo_dsp)) {
            const ntn::TelemetrySample tel = telemetry->latest();
            if (tel.valid && tel.seq != last_tel_seq) {
                ntn::LeoChannelParams p;
                p.delay_samples = tel.one_way_delay_us * 1e-6 * cfg.srate_hz;
                p.doppler_hz = is_dl ? tel.doppler_dl_hz : tel.doppler_ul_hz;
                // Atenuação relativa normalizada ao ápice (mantém SNR compatível com tx_gain -12).
                const double rel_loss_db = std::max(0.0, tel.fspl_dl_db - cfg.fspl_ref_db);
                p.gain_linear = db_to_linear_amp(-rel_loss_db);
                p.noise_std = noise_std;
                const std::size_t ramp = static_cast<std::size_t>(cfg.srate_hz * 0.1); // 100 ms
                if (ocl_leo_dsp) {
                    ocl_leo_dsp->set_target_params(p, ramp);
                } else {
                    cpu_leo_dsp->set_target_params(p, ramp);
                }
                last_tel_seq = tel.seq;
            }
        }

        if (static_dsp) {
            static_dsp->process(buf.data(), buf.data(), buf.size());
            stats.slip.store(static_dsp->sample_slip(), std::memory_order_relaxed);
        } else if (ocl_leo_dsp) {
            ocl_leo_dsp->process(buf.data(), buf.data(), buf.size());
            stats.slip.store(ocl_leo_dsp->sample_slip(), std::memory_order_relaxed);
        } else {
            cpu_leo_dsp->process(buf.data(), buf.data(), buf.size());
            stats.slip.store(cpu_leo_dsp->sample_slip(), std::memory_order_relaxed);
        }

        if (!transport.send_block(buf.data(), buf.size())) {
            break;
        }

        // Cadenciamento 1.0x em tempo real APENAS no DL (mantém REQ/REP síncrono e sample_slip=0,
        // alinhando o SFN de OCUDU/OAI 1:1 com a telemetria orbital, sib19_updater e ns-3).
        if (do_pace && pace_started && !buf.empty()) {
            paced_samples += buf.size();
            const double target_s = static_cast<double>(paced_samples) / cfg.srate_hz;
            const auto target_tp = pace_origin + std::chrono::duration_cast<Clock::duration>(
                std::chrono::duration<double>(target_s));
            const auto now = Clock::now();
            if (target_tp > now) {
                std::this_thread::sleep_until(target_tp);
            } else if (now - target_tp > std::chrono::milliseconds(500)) {
                // Evita burst após eventual pausa longa de startup/depuração.
                pace_origin = now;
                paced_samples = 0;
            }
        }
        const auto t1 = Clock::now();
        const auto us = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());

        stats.samples.fetch_add(buf.size(), std::memory_order_relaxed);
        stats.blocks.fetch_add(1, std::memory_order_relaxed);
        stats.total_loop_us.fetch_add(us, std::memory_order_relaxed);
        update_max(stats.max_loop_us, us);
    }
}

void print_usage(const char* prog) {
    std::cout << "Usage: " << prog << " [options]\n"
              << "  --mode static|leo|multi-leo  Operation mode (default: static)\n"
              << "  --backend cpu|opencl         DSP backend for LEO modes (default: cpu)\n"
              << "  --realtime-pace         Lock DL sample cadence to 1.0x wall clock (default ON for leo)\n"
              << "  --no-realtime-pace      Disable 1.0x pacing (run as fast as possible)\n"
              << "  --ho-gain-profile       Apply deterministic beam-gain ramp for XnAP Event A3 HO (Marco 5)\n"
              << "  --ho-hold-s <s>         Seconds holding SAT1 dominant before ramp (default: 12.0)\n"
              << "  --ho-ramp-s <s>         Ramp duration SAT1->SAT2 in seconds (default: 16.0)\n"
              << "  --srate <Hz>            Sample rate in Hz (default: 7.68e6)\n"
              << "  --delay-ms <ms>         Initial/fixed one-way delay in ms\n"
              << "  --max-delay-ms <ms>     Ring buffer max delay in ms (default: 12.0)\n"
              << "  --noise-dbfs <dBFS>     AWGN level per I/Q component (default: off)\n"
              << "  --telemetry <endpoint>  ZMQ SUB telemetry endpoint\n"
              << "  --kernel <path>         Path to ntn_channel.cl\n"
              << "  --dl-in/--dl-out/--ul-in/--ul-out <endpoint>\n"
              << "  --stats-ms <ms>         Telemetry log interval in ms (default: 1000)\n";
}

Config parse_args(int argc, char** argv) {
    Config cfg;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << arg << "\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--mode") cfg.mode = next();
        else if (arg == "--backend") cfg.backend = next();
        else if (arg == "--realtime-pace") { cfg.realtime_pace = true; cfg.realtime_pace_explicit = true; }
        else if (arg == "--no-realtime-pace") { cfg.realtime_pace = false; cfg.realtime_pace_explicit = true; }
        else if (arg == "--ho-gain-profile") cfg.ho_gain_profile = true;
        else if (arg == "--ho-hold-s") cfg.ho_hold_s = std::stod(next());
        else if (arg == "--ho-ramp-s") cfg.ho_ramp_s = std::stod(next());
        else if (arg == "--srate") cfg.srate_hz = std::stod(next());
        else if (arg == "--delay-ms") cfg.delay_ms = std::stod(next());
        else if (arg == "--max-delay-ms") cfg.max_delay_ms = std::stod(next());
        else if (arg == "--noise-dbfs") cfg.noise_dbfs = std::stof(next());
        else if (arg == "--telemetry") cfg.telemetry_ep = next();
        else if (arg == "--kernel") cfg.kernel_path = next();
        else if (arg == "--dl-in") cfg.dl_in = next();
        else if (arg == "--dl-in2") cfg.dl_in2 = next();
        else if (arg == "--dl-out") cfg.dl_out = next();
        else if (arg == "--ul-in") cfg.ul_in = next();
        else if (arg == "--ul-out") cfg.ul_out = next();
        else if (arg == "--ul-out2") cfg.ul_out2 = next();
        else if (arg == "--stats-ms") cfg.stats_ms = std::stoi(next());
        else if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            std::exit(0);
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            print_usage(argv[0]);
            std::exit(2);
        }
    }
    return cfg;
}

/// Ring buffer pré-alocado para fila UL dual-satélite (zero realocação e zero O(N) shift).
struct Cf32RingQueue {
    std::vector<ntn::Cf32> buf;
    std::size_t head = 0;
    std::size_t tail = 0;
    std::size_t count = 0;

    explicit Cf32RingQueue(std::size_t capacity) : buf(capacity, ntn::Cf32{0.0f, 0.0f}) {}

    std::size_t capacity() const { return buf.size(); }
    std::size_t size() const { return count; }

    std::size_t push(const ntn::Cf32* src, std::size_t n) {
        const std::size_t cap = buf.size();
        const std::size_t space = cap - count;
        const std::size_t take = std::min(n, space);
        if (take == 0) return 0;
        const std::size_t first = std::min(take, cap - tail);
        std::memcpy(buf.data() + tail, src, first * sizeof(ntn::Cf32));
        if (take > first) {
            std::memcpy(buf.data(), src + first, (take - first) * sizeof(ntn::Cf32));
        }
        tail = (tail + take) % cap;
        count += take;
        return take;
    }

    std::size_t pop(ntn::Cf32* dst, std::size_t max_n) {
        const std::size_t cap = buf.size();
        const std::size_t take = std::min(max_n, count);
        if (take == 0) return 0;
        const std::size_t first = std::min(take, cap - head);
        std::memcpy(dst, buf.data() + head, first * sizeof(ntn::Cf32));
        if (take > first) {
            std::memcpy(dst + first, buf.data(), (take - first) * sizeof(ntn::Cf32));
        }
        head = (head + take) % cap;
        count -= take;
        return take;
    }
};

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    Config cfg = parse_args(argc, argv);
    if (!cfg.realtime_pace_explicit && (cfg.mode == "leo" || cfg.mode == "multi-leo")) {
        cfg.realtime_pace = true;
    }
    log_line("=== ntn5g_channel_engine (mode=" + cfg.mode + ", backend=" + cfg.backend +
             ", realtime_pace=" + (cfg.realtime_pace ? "on" : "off") +
             ", srate=" + std::to_string(cfg.srate_hz) + ") ===");

    void* zmq_ctx = zmq_ctx_new();
    if (!zmq_ctx) {
        std::cerr << "Failed to create ZMQ context\n";
        return 1;
    }

    std::unique_ptr<ntn::TelemetrySubscriber> telemetry;
    if (cfg.mode == "leo" || cfg.mode == "multi-leo") {
        telemetry = std::make_unique<ntn::TelemetrySubscriber>(zmq_ctx, cfg.telemetry_ep, g_running);
        log_line("[TEL-SUB] Subscribed to " + cfg.telemetry_ep + " (topic ntn.telemetry.v1)");
    }

    DirectionStats dl_stats;
    DirectionStats ul_stats;
    std::atomic<float> last_w1{1.0f};
    std::atomic<float> last_w2{0.0f};

    std::vector<std::thread> workers;
    if (cfg.mode == "multi-leo") {
        constexpr std::size_t kMaxQueue = 7680 * 80; // 80 ms cap pré-alocado
        auto ul_mutex = std::make_shared<std::mutex>();
        auto ul_cv = std::make_shared<std::condition_variable>();
        auto ul_q1 = std::make_shared<Cf32RingQueue>(kMaxQueue);
        auto ul_q2 = std::make_shared<Cf32RingQueue>(kMaxQueue);

        // Captura explícita por valor dos shared_ptr/parâmetros para garantir lifetime seguro
        // após o término do bloco `if (cfg.mode == "multi-leo")`.
        auto run_multi_dl = [zmq_ctx, &cfg, tel_ptr = telemetry.get(), &dl_stats, &last_w1, &last_w2, ul_cv]() {
            try {
                using Clock = std::chrono::steady_clock;
                auto init_dsp = [&](const std::string& tag)
                    -> std::pair<std::unique_ptr<ntn::DynamicLeoDsp>, std::unique_ptr<ntn::OpenCLLeoDsp>> {
                    const auto init_d = static_cast<std::size_t>(std::llround(cfg.delay_ms * 1e-3 * cfg.srate_hz));
                    const auto max_d = static_cast<std::size_t>(std::llround(cfg.max_delay_ms * 1e-3 * cfg.srate_hz));
                    ntn::LeoChannelParams p{static_cast<double>(init_d), 0.0, 1.0f, 0.0f};
                    if (cfg.backend == "opencl" && ntn::OpenCLLeoDsp::is_available()) {
                        try {
                            auto gpu = std::make_unique<ntn::OpenCLLeoDsp>(cfg.srate_hz, max_d, 131072, p, cfg.kernel_path);
                            log_line("[" + tag + "] OpenCL(" + gpu->device_name() + ")");
                            return {nullptr, std::move(gpu)};
                        } catch (const std::exception& e) {
                            log_line("[" + tag + "] OpenCL fallback -> CPU: " + e.what());
                        }
                    }
                    return {std::make_unique<ntn::DynamicLeoDsp>(cfg.srate_hz, max_d, p), nullptr};
                };

                auto [cpu1, gpu1] = init_dsp("DL-SAT1");
                auto [cpu2, gpu2] = init_dsp("DL-SAT2");

                void* req1 = zmq_socket(zmq_ctx, ZMQ_REQ);
                void* req2 = zmq_socket(zmq_ctx, ZMQ_REQ);
                void* rep_ue = zmq_socket(zmq_ctx, ZMQ_REP);
                if (!req1 || !req2 || !rep_ue) {
                    throw std::runtime_error("Failed to create ZMQ sockets in MULTI-DL");
                }
                const int linger = 0;
                const int hwm = 4;
                zmq_setsockopt(req1, ZMQ_LINGER, &linger, sizeof(linger));
                zmq_setsockopt(req2, ZMQ_LINGER, &linger, sizeof(linger));
                zmq_setsockopt(rep_ue, ZMQ_LINGER, &linger, sizeof(linger));
                zmq_setsockopt(req1, ZMQ_RCVHWM, &hwm, sizeof(hwm));
                zmq_setsockopt(req2, ZMQ_RCVHWM, &hwm, sizeof(hwm));
                zmq_setsockopt(rep_ue, ZMQ_SNDHWM, &hwm, sizeof(hwm));
                if (zmq_bind(rep_ue, cfg.dl_out.c_str()) != 0) {
                    throw std::runtime_error("zmq_bind(" + cfg.dl_out + ") failed: " + zmq_strerror(errno));
                }
                if (zmq_connect(req1, cfg.dl_in.c_str()) != 0) {
                    throw std::runtime_error("zmq_connect(" + cfg.dl_in + ") failed: " + zmq_strerror(errno));
                }
                if (zmq_connect(req2, cfg.dl_in2.c_str()) != 0) {
                    throw std::runtime_error("zmq_connect(" + cfg.dl_in2 + ") failed: " + zmq_strerror(errno));
                }

                log_line("[MULTI-DL] Ready: (" + cfg.dl_in + " + " + cfg.dl_in2 + ") -> " + cfg.dl_out + " (w1+w2<=1.0)");

                // Buffers de staging DL para alinhamento sample-exact mesmo se gNB1 e gNB2
                // retornarem tamanhos de bloco diferentes (evita descartar amostras com std::min).
                constexpr std::size_t kDlCap = 7680 * 32; // 320 ms por satélite
                constexpr std::size_t kMaxMixBlock = 7680 * 16; // <= OpenCL max_block_samples (131072)
                Cf32RingQueue dl_q1(kDlCap);
                Cf32RingQueue dl_q2(kDlCap);
                std::vector<ntn::Cf32> b1(kMaxMixBlock), b2(kMaxMixBlock), mixed(kMaxMixBlock);
                std::vector<ntn::Cf32> tmp_rx;
                bool req1_inflight = false;
                bool req2_inflight = false;
                bool logged_first_ue = false;
                bool logged_first_mix = false;

                std::uint64_t last_seq = UINT64_MAX;
                ntn::DualSatWeights weights{1.0f, 0.0f};
                bool pace_started = false;
                Clock::time_point pace_origin{};
                bool ho_started = false;
                Clock::time_point ho_origin{};
                std::uint64_t paced_samples = 0;
                if (cfg.ho_gain_profile) {
                    weights = ntn::compute_ho_profile_weights(0.0, cfg.ho_hold_s, cfg.ho_ramp_s);
                    last_w1.store(weights.w1, std::memory_order_relaxed);
                    last_w2.store(weights.w2, std::memory_order_relaxed);
                    log_line("[MULTI-DL] HO gain profile enabled: hold=" + std::to_string(cfg.ho_hold_s) +
                             "s ramp=" + std::to_string(cfg.ho_ramp_s) + "s (0.85,0.15 -> 0.15,0.85)");
                }

                auto recv_ready = [&](void* sock, Cf32RingQueue& dst, bool& inflight) -> bool {
                    zmq_msg_t msg;
                    zmq_msg_init(&msg);
                    const int n = zmq_msg_recv(&msg, sock, 0);
                    if (n < 0) {
                        zmq_msg_close(&msg);
                        return false;
                    }
                    const std::size_t sc = static_cast<std::size_t>(n) / sizeof(ntn::Cf32);
                    if (sc > 0) {
                        const auto* ptr = static_cast<const ntn::Cf32*>(zmq_msg_data(&msg));
                        if (sc > dst.capacity() - dst.size()) {
                            // Não deveria ocorrer pois só requisitamos quando dst.size() == 0.
                            tmp_rx.assign(ptr, ptr + sc);
                            const std::size_t pushed = dst.push(tmp_rx.data(), sc);
                            dl_stats.slip.fetch_add(sc - pushed, std::memory_order_relaxed);
                        } else {
                            dst.push(ptr, sc);
                        }
                    }
                    zmq_msg_close(&msg);
                    inflight = false;
                    return true;
                };

                while (g_running.load(std::memory_order_relaxed)) {
                    zmq_pollitem_t it_ue{rep_ue, 0, ZMQ_POLLIN, 0};
                    int rc = zmq_poll(&it_ue, 1, 50);
                    if (rc <= 0) { if (rc < 0 && errno != EINTR) break; continue; }
                    zmq_msg_t req_msg; zmq_msg_init(&req_msg);
                    if (zmq_msg_recv(&req_msg, rep_ue, 0) < 0) { zmq_msg_close(&req_msg); break; }
                    zmq_msg_close(&req_msg);

                    if (!logged_first_ue) {
                        log_line("[MULTI-DL] First UE REQ received on " + cfg.dl_out);
                        logged_first_ue = true;
                    }

                    const auto t0 = Clock::now();
                    // Envia REQ em paralelo para ambos os gNBs sempre que um staging estiver vazio.
                    bool ok = true;
                    while (g_running.load(std::memory_order_relaxed) && (dl_q1.size() == 0 || dl_q2.size() == 0)) {
                        unsigned char dummy = 0;
                        if (!req1_inflight && dl_q1.size() == 0) {
                            if (zmq_send(req1, &dummy, 1, 0) < 0) { ok = false; break; }
                            req1_inflight = true;
                        }
                        if (!req2_inflight && dl_q2.size() == 0) {
                            if (zmq_send(req2, &dummy, 1, 0) < 0) { ok = false; break; }
                            req2_inflight = true;
                        }
                        zmq_pollitem_t items[2];
                        int nitems = 0;
                        int idx1 = -1, idx2 = -1;
                        if (req1_inflight) { idx1 = nitems; items[nitems++] = {req1, 0, ZMQ_POLLIN, 0}; }
                        if (req2_inflight) { idx2 = nitems; items[nitems++] = {req2, 0, ZMQ_POLLIN, 0}; }
                        if (nitems == 0) break;
                        const int prc = zmq_poll(items, nitems, 50);
                        if (prc < 0) { if (errno == EINTR) continue; ok = false; break; }
                        if (prc == 0) continue;
                        if (idx1 >= 0 && (items[idx1].revents & ZMQ_POLLIN)) {
                            if (!recv_ready(req1, dl_q1, req1_inflight)) { ok = false; break; }
                        }
                        if (idx2 >= 0 && (items[idx2].revents & ZMQ_POLLIN)) {
                            if (!recv_ready(req2, dl_q2, req2_inflight)) { ok = false; break; }
                        }
                    }
                    if (!ok || !g_running.load(std::memory_order_relaxed)) break;

                    const std::size_t n = std::min({dl_q1.size(), dl_q2.size(), kMaxMixBlock});
                    if (!logged_first_mix && n > 0) {
                        log_line("[MULTI-DL] First aligned blocks received: n=" + std::to_string(n) +
                                 " (q1=" + std::to_string(dl_q1.size()) + ", q2=" + std::to_string(dl_q2.size()) + ")");
                        logged_first_mix = true;
                    }
                    if (!pace_started && n > 0) { pace_origin = Clock::now(); pace_started = true; }
                    if (!ho_started && n > 0) { ho_origin = Clock::now(); ho_started = true; }

                    if (tel_ptr) {
                        const auto tel = tel_ptr->latest();
                        if (tel.valid && tel.seq != last_seq) {
                            const std::size_t ramp = static_cast<std::size_t>(cfg.srate_hz * 0.1);
                            ntn::LeoChannelParams p1{tel.one_way_delay_us * 1e-6 * cfg.srate_hz, tel.doppler_dl_hz, 1.0f, 0.0f};
                            if (gpu1) gpu1->set_target_params(p1, ramp); else cpu1->set_target_params(p1, ramp);
                            if (tel.has_sat2) {
                                ntn::LeoChannelParams p2{tel.sat2_one_way_delay_us * 1e-6 * cfg.srate_hz, tel.sat2_doppler_dl_hz, 1.0f, 0.0f};
                                if (gpu2) gpu2->set_target_params(p2, ramp); else cpu2->set_target_params(p2, ramp);
                                if (!cfg.ho_gain_profile) {
                                    weights = ntn::compute_safe_dl_weights(tel.elevation_deg, tel.fspl_dl_db,
                                                                           tel.sat2_elevation_deg, tel.sat2_fspl_dl_db);
                                    last_w1.store(weights.w1, std::memory_order_relaxed);
                                    last_w2.store(weights.w2, std::memory_order_relaxed);
                                }
                            }
                            last_seq = tel.seq;
                        }
                    }
                    if (cfg.ho_gain_profile && ho_started) {
                        const double elapsed_s = std::chrono::duration<double>(Clock::now() - ho_origin).count();
                        weights = ntn::compute_ho_profile_weights(elapsed_s, cfg.ho_hold_s, cfg.ho_ramp_s);
                        last_w1.store(weights.w1, std::memory_order_relaxed);
                        last_w2.store(weights.w2, std::memory_order_relaxed);
                    }

                    if (n > 0) {
                        dl_q1.pop(b1.data(), n);
                        dl_q2.pop(b2.data(), n);
                        if (gpu1) gpu1->process(b1.data(), b1.data(), n); else cpu1->process(b1.data(), b1.data(), n);
                        if (gpu2) gpu2->process(b2.data(), b2.data(), n); else cpu2->process(b2.data(), b2.data(), n);
                        ntn::mix_dual_sat_dl(b1.data(), b2.data(), mixed.data(), n, weights);
                    }

                    zmq_msg_t out_msg;
                    if (zmq_msg_init_size(&out_msg, n * sizeof(ntn::Cf32)) != 0) break;
                    if (n > 0) std::memcpy(zmq_msg_data(&out_msg), mixed.data(), n * sizeof(ntn::Cf32));
                    if (zmq_msg_send(&out_msg, rep_ue, 0) < 0) { zmq_msg_close(&out_msg); break; }
                    zmq_msg_close(&out_msg);

                    if (cfg.realtime_pace && pace_started && n > 0) {
                        paced_samples += n;
                        auto tp = pace_origin + std::chrono::duration_cast<Clock::duration>(
                            std::chrono::duration<double>(static_cast<double>(paced_samples) / cfg.srate_hz));
                        auto now = Clock::now();
                        if (tp > now) std::this_thread::sleep_until(tp);
                        else if (now - tp > std::chrono::milliseconds(500)) { pace_origin = now; paced_samples = 0; }
                    }

                    const auto us = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count());
                    dl_stats.samples.fetch_add(n, std::memory_order_relaxed);
                    dl_stats.blocks.fetch_add(1, std::memory_order_relaxed);
                    dl_stats.total_loop_us.fetch_add(us, std::memory_order_relaxed);
                    update_max(dl_stats.max_loop_us, us);
                    const auto slip = (gpu1 ? gpu1->sample_slip() : cpu1->sample_slip()) +
                                      (gpu2 ? gpu2->sample_slip() : cpu2->sample_slip());
                    dl_stats.slip.store(slip, std::memory_order_relaxed);
                }

                zmq_close(req1); zmq_close(req2); zmq_close(rep_ue);
            } catch (const std::exception& e) {
                log_line(std::string("[MULTI-DL] Fatal error: ") + e.what());
                g_running.store(false, std::memory_order_relaxed);
                ul_cv->notify_all();
            }
        };

        // UL deadlock-free e sem overflow pré-attach:
        // NÃO injeta zeros artificiais antes do OAI UE iniciar — aguarda amostras reais de
        // `run_multi_ul_reader` (mesmo contrato de backpressure do M3 ZmqIpcTransport).
        auto run_multi_ul_sat = [zmq_ctx, &cfg, tel_ptr = telemetry.get(), &ul_stats, ul_mutex, ul_cv, ul_q1, ul_q2](
                                    int sat_idx, std::string rep_ep) {
            try {
                using Clock = std::chrono::steady_clock;
                const auto init_d = static_cast<std::size_t>(std::llround(cfg.delay_ms * 1e-3 * cfg.srate_hz));
                const auto max_d = static_cast<std::size_t>(std::llround(cfg.max_delay_ms * 1e-3 * cfg.srate_hz));
                ntn::DynamicLeoDsp dsp(cfg.srate_hz, max_d, {static_cast<double>(init_d), 0.0, 1.0f, 0.0f});

                void* rep = zmq_socket(zmq_ctx, ZMQ_REP);
                if (!rep) {
                    throw std::runtime_error("Failed to create ZMQ_REP socket");
                }
                const int linger = 0;
                const int hwm = 4;
                zmq_setsockopt(rep, ZMQ_LINGER, &linger, sizeof(linger));
                zmq_setsockopt(rep, ZMQ_SNDHWM, &hwm, sizeof(hwm));
                if (zmq_bind(rep, rep_ep.c_str()) != 0) {
                    throw std::runtime_error("zmq_bind(" + rep_ep + ") failed: " + zmq_strerror(errno));
                }

                auto& my_q = (sat_idx == 1) ? *ul_q1 : *ul_q2;
                constexpr std::size_t kDefaultBlock = 7680;
                std::vector<ntn::Cf32> chunk(kDefaultBlock, ntn::Cf32{0.0f, 0.0f});
                std::vector<ntn::Cf32> out_buf(kDefaultBlock, ntn::Cf32{0.0f, 0.0f});
                std::uint64_t last_seq = UINT64_MAX;
                bool logged_first_ul = false;
                log_line("[MULTI-UL-SAT" + std::to_string(sat_idx) + "] REP bound: " + rep_ep);

                while (g_running.load(std::memory_order_relaxed)) {
                    zmq_pollitem_t it{rep, 0, ZMQ_POLLIN, 0};
                    int rc = zmq_poll(&it, 1, 50);
                    if (rc <= 0) { if (rc < 0 && errno != EINTR) break; continue; }
                    zmq_msg_t req; zmq_msg_init(&req);
                    int rn = zmq_msg_recv(&req, rep, 0);
                    zmq_msg_close(&req);
                    if (rn < 0) break;

                    const auto t0 = Clock::now();
                    std::size_t got = 0;
                    {
                        std::unique_lock<std::mutex> lk(*ul_mutex);
                        while (g_running.load(std::memory_order_relaxed) && my_q.size() == 0) {
                            ul_cv->wait_for(lk, std::chrono::milliseconds(20));
                        }
                        if (!g_running.load(std::memory_order_relaxed)) break;
                        got = my_q.pop(chunk.data(), kDefaultBlock);
                    }
                    ul_cv->notify_all();
                    if (got == 0) continue;
                    if (!logged_first_ul) {
                        log_line("[MULTI-UL-SAT" + std::to_string(sat_idx) + "] First real UE UL block sent: n=" + std::to_string(got));
                        logged_first_ul = true;
                    }

                    if (tel_ptr) {
                        const auto tel = tel_ptr->latest();
                        if (tel.valid && tel.seq != last_seq) {
                            const std::size_t ramp = static_cast<std::size_t>(cfg.srate_hz * 0.1);
                            if (sat_idx == 1) {
                                dsp.set_target_params({tel.one_way_delay_us * 1e-6 * cfg.srate_hz, tel.doppler_ul_hz, 1.0f, 0.0f}, ramp);
                            } else if (tel.has_sat2) {
                                dsp.set_target_params({tel.sat2_one_way_delay_us * 1e-6 * cfg.srate_hz, tel.sat2_doppler_ul_hz, 1.0f, 0.0f}, ramp);
                            }
                            last_seq = tel.seq;
                        }
                    }

                    dsp.process(chunk.data(), out_buf.data(), got);

                    zmq_msg_t out_msg;
                    if (zmq_msg_init_size(&out_msg, got * sizeof(ntn::Cf32)) != 0) break;
                    std::memcpy(zmq_msg_data(&out_msg), out_buf.data(), got * sizeof(ntn::Cf32));
                    if (zmq_msg_send(&out_msg, rep, 0) < 0) { zmq_msg_close(&out_msg); break; }
                    zmq_msg_close(&out_msg);

                    if (sat_idx == 1) {
                        const auto us = static_cast<std::uint64_t>(
                            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count());
                        ul_stats.samples.fetch_add(got, std::memory_order_relaxed);
                        ul_stats.blocks.fetch_add(1, std::memory_order_relaxed);
                        ul_stats.total_loop_us.fetch_add(us, std::memory_order_relaxed);
                        update_max(ul_stats.max_loop_us, us);
                        ul_stats.slip.store(dsp.sample_slip(), std::memory_order_relaxed);
                    }
                }
                zmq_close(rep);
            } catch (const std::exception& e) {
                log_line("[MULTI-UL-SAT" + std::to_string(sat_idx) + "] Fatal error: " + e.what());
                g_running.store(false, std::memory_order_relaxed);
                ul_cv->notify_all();
            }
        };

        auto run_multi_ul_reader = [zmq_ctx, &cfg, ul_mutex, ul_cv, ul_q1, ul_q2]() {
            try {
                void* req_ue = zmq_socket(zmq_ctx, ZMQ_REQ);
                if (!req_ue) {
                    throw std::runtime_error("Failed to create ZMQ_REQ socket");
                }
                const int linger = 0;
                const int hwm = 4;
                zmq_setsockopt(req_ue, ZMQ_LINGER, &linger, sizeof(linger));
                zmq_setsockopt(req_ue, ZMQ_RCVHWM, &hwm, sizeof(hwm));
                if (zmq_connect(req_ue, cfg.ul_in.c_str()) != 0) {
                    throw std::runtime_error("zmq_connect(" + cfg.ul_in + ") failed: " + zmq_strerror(errno));
                }
                log_line("[MULTI-UL-READER] REQ connected: " + cfg.ul_in);
                while (g_running.load(std::memory_order_relaxed)) {
                    {
                        // Backpressure lockstep: só lê mais do UE quando AMBAS as filas têm espaço,
                        // evitando drift/drop entre sat1 e sat2.
                        std::unique_lock<std::mutex> lk(*ul_mutex);
                        while (g_running.load(std::memory_order_relaxed) &&
                               (ul_q1->size() >= ul_q1->capacity() / 2 ||
                                ul_q2->size() >= ul_q2->capacity() / 2)) {
                            ul_cv->wait_for(lk, std::chrono::milliseconds(10));
                        }
                        if (!g_running.load(std::memory_order_relaxed)) break;
                    }
                    unsigned char dummy = 0;
                    if (zmq_send(req_ue, &dummy, 1, 0) < 0) break;
                    zmq_pollitem_t it{req_ue, 0, ZMQ_POLLIN, 0};
                    int rc = zmq_poll(&it, 1, 50);
                    if (rc < 0) { if (errno == EINTR) continue; break; }
                    if (rc == 0) {
                        // Espera o reply para manter a máquina de estados REQ/REP válida
                        while (g_running.load(std::memory_order_relaxed)) {
                            rc = zmq_poll(&it, 1, 50);
                            if (rc != 0) break;
                        }
                        if (rc <= 0) break;
                    }
                    zmq_msg_t m; zmq_msg_init(&m);
                    int n = zmq_msg_recv(&m, req_ue, 0);
                    if (n < 0) { zmq_msg_close(&m); break; }
                    std::size_t sc = static_cast<std::size_t>(n) / sizeof(ntn::Cf32);
                    const auto* ptr = static_cast<const ntn::Cf32*>(zmq_msg_data(&m));
                    if (sc > 0) {
                        {
                            std::lock_guard<std::mutex> lk(*ul_mutex);
                            ul_q1->push(ptr, sc);
                            ul_q2->push(ptr, sc);
                        }
                        ul_cv->notify_all();
                    }
                    zmq_msg_close(&m);
                }
                zmq_close(req_ue);
            } catch (const std::exception& e) {
                log_line(std::string("[MULTI-UL-READER] Fatal error: ") + e.what());
                g_running.store(false, std::memory_order_relaxed);
                ul_cv->notify_all();
            }
        };

        workers.emplace_back(run_multi_dl);
        workers.emplace_back(run_multi_ul_reader);
        workers.emplace_back(run_multi_ul_sat, 1, cfg.ul_out);
        workers.emplace_back(run_multi_ul_sat, 2, cfg.ul_out2);
    } else {
        workers.emplace_back(run_direction, zmq_ctx, "DL", true, cfg.dl_in, cfg.dl_out, std::cref(cfg), telemetry.get(), std::ref(dl_stats));
        workers.emplace_back(run_direction, zmq_ctx, "UL", false, cfg.ul_in, cfg.ul_out, std::cref(cfg), telemetry.get(), std::ref(ul_stats));
    }

    std::uint64_t prev_dl_s = 0;
    auto prev_stats_tp = std::chrono::steady_clock::now();

    while (g_running.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(cfg.stats_ms));
        if (!g_running.load(std::memory_order_relaxed)) break;

        const auto now_stats = std::chrono::steady_clock::now();
        const double dt_stats_s = std::chrono::duration<double>(now_stats - prev_stats_tp).count();
        prev_stats_tp = now_stats;

        const auto dl_s = dl_stats.samples.load(std::memory_order_relaxed);
        const double eff_msps = (dt_stats_s > 0.0)
            ? (static_cast<double>(dl_s - prev_dl_s) / dt_stats_s) * 1.0e-6
            : 0.0;
        prev_dl_s = dl_s;
        const auto dl_b = dl_stats.blocks.load(std::memory_order_relaxed);
        const auto dl_avg = dl_b > 0 ? dl_stats.total_loop_us.load(std::memory_order_relaxed) / dl_b : 0;
        const auto dl_max = dl_stats.max_loop_us.load(std::memory_order_relaxed);
        const auto ul_s = ul_stats.samples.load(std::memory_order_relaxed);
        const auto ul_b = ul_stats.blocks.load(std::memory_order_relaxed);
        const auto ul_avg = ul_b > 0 ? ul_stats.total_loop_us.load(std::memory_order_relaxed) / ul_b : 0;
        const auto ul_max = ul_stats.max_loop_us.load(std::memory_order_relaxed);
        const auto total_slip = dl_stats.slip.load(std::memory_order_relaxed) +
                                ul_stats.slip.load(std::memory_order_relaxed);

        std::string extra;
        if (telemetry) {
            const auto t = telemetry->latest();
            if (t.valid) {
                extra = " elev=" + std::to_string(t.elevation_deg) +
                        " delay_us=" + std::to_string(t.one_way_delay_us) +
                        " doppler_dl_hz=" + std::to_string(t.doppler_dl_hz);
                if (t.has_sat2) {
                    char wbuf[64];
                    std::snprintf(wbuf, sizeof(wbuf), " sat2_elev=%.3f w=(%.2f,%.2f)",
                                  t.sat2_elevation_deg,
                                  last_w1.load(std::memory_order_relaxed),
                                  last_w2.load(std::memory_order_relaxed));
                    extra += wbuf;
                }
            }
        }

        char msps_buf[32];
        std::snprintf(msps_buf, sizeof(msps_buf), "%.2f", eff_msps);
        log_line("[STATS] eff_msps=" + std::string(msps_buf) +
                 " dl_samples=" + std::to_string(dl_s) +
                 " ul_samples=" + std::to_string(ul_s) +
                 " sample_slip=" + std::to_string(total_slip) +
                 " dl_loop_us(avg/max)=" + std::to_string(dl_avg) + "/" + std::to_string(dl_max) +
                 " ul_loop_us(avg/max)=" + std::to_string(ul_avg) + "/" + std::to_string(ul_max) +
                 extra);
    }

    for (auto& w : workers) {
        w.join();
    }
    telemetry.reset();
    zmq_ctx_term(zmq_ctx);
    return 0;
}
