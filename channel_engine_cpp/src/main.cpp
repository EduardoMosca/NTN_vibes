#include "dual_sat_mixer.hpp"
#include "dynamic_leo_dsp.hpp"
#include "fixed_delay_line.hpp"
#include "ntn_link_budget.hpp"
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
#include <unistd.h>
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
    std::string mode = "static";       // static | leo | multi-leo | constellation
    int num_sats = 2;                  // 2 (multi-leo) | 3 (constellation / multi-leo --num-sats 3)
    std::string backend = "cpu";       // cpu | opencl
    bool realtime_pace = false;        // true por padrão em --mode leo / multi-leo / constellation
    bool realtime_pace_explicit = false;
    bool ho_gain_profile = false;      // rampa determinística de potência p/ Event A3 / XnAP (Marco 5/6)
    double ho_hold_s = 12.0;
    double ho_ramp_s = 16.0;
    std::string ho_trigger_file;       // se definido, segura estágio 0 até este arquivo surgir
    std::string ho_trigger_file2;      // Marco 6 (3 sats): segura estágio 1 até este arquivo surgir
    double srate_hz = 7.68e6;
    double delay_ms = 2.525200;
    double max_delay_ms = 12.0;        // Suficiente para LEO ~600 km até baixa elevação (~2000 km+)
    double ta_margin_us = 0.0;         // Margem one-way opcional em us (ex.: 3.0 p/ evitar ta < 0 no OCUDU PRACH)
    double fspl_ref_db = 154.8;
    float noise_dbfs = -200.0f;        // <= -150 desabilita AWGN legado
    ntn::NtnLinkBudgetConfig link_budget;
    std::string dl_in = "ipc:///tmp/ntn5g/sat1_dl_in.ipc";
    std::string dl_in2 = "ipc:///tmp/ntn5g/sat2_dl_in.ipc";
    std::string dl_in3 = "ipc:///tmp/ntn5g/sat3_dl_in.ipc";
    std::string dl_out = "ipc:///tmp/ntn5g/ue1_dl_in.ipc";
    std::string ul_in = "ipc:///tmp/ntn5g/ue1_ul_in.ipc";
    std::string ul_out = "ipc:///tmp/ntn5g/sat1_ul_out.ipc";
    std::string ul_out2 = "ipc:///tmp/ntn5g/sat2_ul_out.ipc";
    std::string ul_out3 = "ipc:///tmp/ntn5g/sat3_ul_out.ipc";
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
                   DirectionStats& stats,
                   std::atomic<double>* snr_dl_out = nullptr) {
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
    ntn::ActiveSymbolRmsTracker rms_tracker;
    ntn::NtnTdlDFader fader(is_dl ? 0x1111u : 0x2222u);
    ntn::LinkBudgetEval last_eval = ntn::evaluate_ntn_link_budget(90.0, cfg.link_budget.altitude_m, cfg.link_budget);
    double last_doppler_hz = 0.0;
    const bool tdl_on = (cfg.link_budget.tdl_profile == ntn::TdlProfile::NtnTdlD);
    const double occ_factor = is_dl ? 0.50 : 0.35;
    const double ta_margin_samples = cfg.ta_margin_us * 1e-6 * cfg.srate_hz;
    const double max_d_double = static_cast<double>(max_delay_samples);
    bool has_prev_tel = false;
    double prev_delay_s = 0.0;
    double prev_dop_hz = 0.0;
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
        if (cfg.link_budget.enabled && !buf.empty()) {
            rms_tracker.update(buf.data(), buf.size());
        }

        if (telemetry && (cpu_leo_dsp || ocl_leo_dsp)) {
            const ntn::TelemetrySample tel = telemetry->latest();
            if (tel.valid && tel.seq != last_tel_seq) {
                const double raw_delay_s = tel.one_way_delay_us * 1e-6 * cfg.srate_hz;
                const double raw_dop_hz = is_dl ? tel.doppler_dl_hz : tel.doppler_ul_hz;
                const auto nominal_ramp = static_cast<std::size_t>(cfg.srate_hz * 0.1); // 100 ms
                const auto ext = ntn::compute_zero_lag_target(
                    raw_delay_s, raw_dop_hz, has_prev_tel, prev_delay_s, prev_dop_hz,
                    max_d_double, ta_margin_samples, nominal_ramp);
                has_prev_tel = true;
                prev_delay_s = raw_delay_s;
                prev_dop_hz = raw_dop_hz;

                ntn::LeoChannelParams p;
                p.delay_samples = ext.delay_samples;
                p.doppler_hz = ext.doppler_hz;
                last_doppler_hz = raw_dop_hz;
                if (cfg.link_budget.enabled) {
                    last_eval = ntn::evaluate_ntn_link_budget(tel.elevation_deg, tel.slant_range_m, cfg.link_budget);
                    p.gain_linear = last_eval.gain_linear;
                    p.noise_std = rms_tracker.zenith_noise_std(cfg.link_budget.snr_zenith_db, occ_factor);
                    if (is_dl && snr_dl_out) {
                        snr_dl_out->store(last_eval.snr_eff_db, std::memory_order_relaxed);
                    }
                } else {
                    // Modo legado: atenuação relativa normalizada ao ápice (mantém SNR compatível com tx_gain -12).
                    const double rel_loss_db = std::max(0.0, tel.fspl_dl_db - cfg.fspl_ref_db);
                    p.gain_linear = db_to_linear_amp(-rel_loss_db);
                    p.noise_std = noise_std;
                }
                if (ocl_leo_dsp) {
                    ocl_leo_dsp->set_target_params(p, ext.ramp_samples);
                } else {
                    cpu_leo_dsp->set_target_params(p, ext.ramp_samples);
                }
                last_tel_seq = tel.seq;
            }
        }

        if ((cfg.link_budget.enabled || tdl_on) && (cpu_leo_dsp || ocl_leo_dsp) && !buf.empty()) {
            const float eff_noise = cfg.link_budget.enabled
                ? rms_tracker.zenith_noise_std(cfg.link_budget.snr_zenith_db, occ_factor)
                : noise_std;
            const std::array<ntn::Cf32, 4> taps = tdl_on
                ? fader.step(static_cast<double>(buf.size()) / cfg.srate_hz, last_eval.k_factor_db, last_doppler_hz)
                : std::array<ntn::Cf32, 4>{{{1.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}}};
            if (ocl_leo_dsp) {
                ocl_leo_dsp->update_fast_params(eff_noise, tdl_on, taps);
            } else {
                cpu_leo_dsp->update_fast_params(eff_noise, tdl_on, taps);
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
              << "  --mode static|leo|multi-leo|constellation  Operation mode (default: static)\n"
              << "  --num-sats 2|3          Satellite count for multi-leo (default: 2; constellation forces 3)\n"
              << "  --backend cpu|opencl    DSP backend for LEO modes (default: cpu)\n"
              << "  --realtime-pace         Lock DL sample cadence to 1.0x wall clock (default ON for leo)\n"
              << "  --no-realtime-pace      Disable 1.0x pacing (run as fast as possible)\n"
              << "  --ho-gain-profile       Apply deterministic beam-gain ramp for XnAP HO (Marco 5/6)\n"
              << "  --ho-hold-s <s>         Seconds holding SAT1 dominant before ramp (default: 12.0)\n"
              << "  --ho-ramp-s <s>         Ramp duration between satellites in seconds (default: 16.0)\n"
              << "  --ho-trigger-file <p>   Hold stage 0 until file <p> exists, then ramp\n"
              << "  --ho-trigger-file2 <p>  Hold stage 1 (3-sat) until file <p> exists, then ramp HO #2\n"
              << "  --srate <Hz>            Sample rate in Hz (default: 7.68e6)\n"
              << "  --delay-ms <ms>         Initial/fixed one-way delay in ms\n"
              << "  --max-delay-ms <ms>     Ring buffer max delay in ms (default: 12.0)\n"
              << "  --ta-margin-us <us>     Optional one-way delay margin in us (default: 0.0)\n"
              << "  --noise-dbfs <dBFS>     Legacy AWGN level per I/Q component (default: off)\n"
              << "  --snr-zenith-db <dB>    Enable TR 38.811/38.821 NTN link budget with zenith SNR\n"
              << "  --ntn-profile <p>       clean|rural|suburban (default: clean)\n"
              << "  --tdl-profile <p>       none|ntn-tdl-d (default: none)\n"
              << "  --altitude-km <km>      Reference LEO altitude in km (default: 600.0)\n"
              << "  --telemetry <endpoint>  ZMQ SUB telemetry endpoint\n"
              << "  --kernel <path>         Path to ntn_channel.cl\n"
              << "  --dl-in/--dl-in2/--dl-in3/--dl-out/--ul-in/--ul-out/--ul-out2/--ul-out3 <endpoint>\n"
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
        else if (arg == "--num-sats") cfg.num_sats = std::stoi(next());
        else if (arg == "--backend") cfg.backend = next();
        else if (arg == "--realtime-pace") { cfg.realtime_pace = true; cfg.realtime_pace_explicit = true; }
        else if (arg == "--no-realtime-pace") { cfg.realtime_pace = false; cfg.realtime_pace_explicit = true; }
        else if (arg == "--ho-gain-profile") cfg.ho_gain_profile = true;
        else if (arg == "--ho-hold-s") cfg.ho_hold_s = std::stod(next());
        else if (arg == "--ho-ramp-s") cfg.ho_ramp_s = std::stod(next());
        else if (arg == "--ho-trigger-file") cfg.ho_trigger_file = next();
        else if (arg == "--ho-trigger-file2") cfg.ho_trigger_file2 = next();
        else if (arg == "--srate") cfg.srate_hz = std::stod(next());
        else if (arg == "--delay-ms") cfg.delay_ms = std::stod(next());
        else if (arg == "--max-delay-ms") cfg.max_delay_ms = std::stod(next());
        else if (arg == "--ta-margin-us") cfg.ta_margin_us = std::stod(next());
        else if (arg == "--noise-dbfs") cfg.noise_dbfs = std::stof(next());
        else if (arg == "--snr-zenith-db") { cfg.link_budget.enabled = true; cfg.link_budget.snr_zenith_db = std::stod(next()); }
        else if (arg == "--ntn-profile") cfg.link_budget.ntn_profile = ntn::parse_ntn_profile(next());
        else if (arg == "--tdl-profile") cfg.link_budget.tdl_profile = ntn::parse_tdl_profile(next());
        else if (arg == "--altitude-km") cfg.link_budget.altitude_m = std::stod(next()) * 1000.0;
        else if (arg == "--telemetry") cfg.telemetry_ep = next();
        else if (arg == "--kernel") cfg.kernel_path = next();
        else if (arg == "--dl-in") cfg.dl_in = next();
        else if (arg == "--dl-in2") cfg.dl_in2 = next();
        else if (arg == "--dl-in3") cfg.dl_in3 = next();
        else if (arg == "--dl-out") cfg.dl_out = next();
        else if (arg == "--ul-in") cfg.ul_in = next();
        else if (arg == "--ul-out") cfg.ul_out = next();
        else if (arg == "--ul-out2") cfg.ul_out2 = next();
        else if (arg == "--ul-out3") cfg.ul_out3 = next();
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
    if (cfg.mode == "constellation") {
        cfg.mode = "multi-leo";
        cfg.num_sats = 3;
    }
    if (cfg.num_sats < 2 || cfg.num_sats > 3) {
        std::cerr << "Invalid --num-sats " << cfg.num_sats << " (must be 2 or 3)\n";
        return 2;
    }
    if (!cfg.realtime_pace_explicit && (cfg.mode == "leo" || cfg.mode == "multi-leo")) {
        cfg.realtime_pace = true;
    }
    log_line("=== ntn5g_channel_engine (mode=" + cfg.mode + ", num_sats=" +
             std::to_string(cfg.mode == "multi-leo" ? cfg.num_sats : 1) +
             ", backend=" + cfg.backend +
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
    std::atomic<float> last_w3{0.0f};
    std::atomic<double> last_snr_dl_db{NAN};
    std::atomic<double> last_sat2_snr_dl_db{NAN};
    std::atomic<double> last_sat3_snr_dl_db{NAN};

    std::vector<std::thread> workers;
    if (cfg.mode == "multi-leo") {
        const int n_sats = cfg.num_sats;
        constexpr std::size_t kMaxQueue = 7680 * 80; // 80 ms cap pré-alocado
        auto ul_mutex = std::make_shared<std::mutex>();
        auto ul_cv = std::make_shared<std::condition_variable>();
        auto ul_queues = std::make_shared<std::vector<std::unique_ptr<Cf32RingQueue>>>();
        for (int s = 0; s < n_sats; ++s) {
            ul_queues->push_back(std::make_unique<Cf32RingQueue>(kMaxQueue));
        }

        // Captura explícita por valor dos shared_ptr/parâmetros para garantir lifetime seguro.
        auto run_multi_dl = [zmq_ctx, &cfg, n_sats, tel_ptr = telemetry.get(), &dl_stats,
                             &last_w1, &last_w2, &last_w3,
                             &last_snr_dl_db, &last_sat2_snr_dl_db, &last_sat3_snr_dl_db, ul_cv]() {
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

                const std::uint32_t rng_seeds[3] = {0x10102020u, 0x30304040u, 0x9090A0A0u};
                const std::uint32_t fader_seeds[3] = {0x101u, 0x202u, 0x303u};
                const std::string dl_eps[3] = {cfg.dl_in, cfg.dl_in2, cfg.dl_in3};

                std::vector<std::unique_ptr<ntn::DynamicLeoDsp>> cpu_dsps(n_sats);
                std::vector<std::unique_ptr<ntn::OpenCLLeoDsp>> gpu_dsps(n_sats);
                std::vector<ntn::NtnTdlDFader> faders;
                faders.reserve(n_sats);
                std::vector<ntn::LinkBudgetEval> evals(
                    n_sats, ntn::evaluate_ntn_link_budget(90.0, cfg.link_budget.altitude_m, cfg.link_budget));
                std::vector<double> dops_hz(n_sats, 0.0);
                std::vector<bool> has_prev(n_sats, false);
                std::vector<double> prev_d(n_sats, 0.0);
                std::vector<double> prev_f(n_sats, 0.0);

                for (int s = 0; s < n_sats; ++s) {
                    auto [c, g] = init_dsp("DL-SAT" + std::to_string(s + 1));
                    if (g) g->set_rng_seed(rng_seeds[s]);
                    else c->set_rng_seed(rng_seeds[s]);
                    cpu_dsps[s] = std::move(c);
                    gpu_dsps[s] = std::move(g);
                    faders.emplace_back(fader_seeds[s]);
                }

                ntn::ActiveSymbolRmsTracker rms_dl;
                const bool tdl_on = (cfg.link_budget.tdl_profile == ntn::TdlProfile::NtnTdlD);

                std::vector<void*> req_socks(n_sats, nullptr);
                void* rep_ue = zmq_socket(zmq_ctx, ZMQ_REP);
                if (!rep_ue) {
                    throw std::runtime_error("Failed to create ZMQ_REP socket in MULTI-DL");
                }
                const int linger = 0;
                const int hwm = 4;
                zmq_setsockopt(rep_ue, ZMQ_LINGER, &linger, sizeof(linger));
                zmq_setsockopt(rep_ue, ZMQ_SNDHWM, &hwm, sizeof(hwm));
                if (zmq_bind(rep_ue, cfg.dl_out.c_str()) != 0) {
                    throw std::runtime_error("zmq_bind(" + cfg.dl_out + ") failed: " + zmq_strerror(errno));
                }
                std::string ready_eps;
                for (int s = 0; s < n_sats; ++s) {
                    req_socks[s] = zmq_socket(zmq_ctx, ZMQ_REQ);
                    if (!req_socks[s]) {
                        throw std::runtime_error("Failed to create ZMQ_REQ socket in MULTI-DL");
                    }
                    zmq_setsockopt(req_socks[s], ZMQ_LINGER, &linger, sizeof(linger));
                    zmq_setsockopt(req_socks[s], ZMQ_RCVHWM, &hwm, sizeof(hwm));
                    if (zmq_connect(req_socks[s], dl_eps[s].c_str()) != 0) {
                        throw std::runtime_error("zmq_connect(" + dl_eps[s] + ") failed: " + zmq_strerror(errno));
                    }
                    if (s > 0) ready_eps += " + ";
                    ready_eps += dl_eps[s];
                }
                log_line("[MULTI-DL] Ready (" + std::to_string(n_sats) + " sats): (" + ready_eps + ") -> " +
                         cfg.dl_out + " (sum_w<=1.0)");

                constexpr std::size_t kDlCap = 7680 * 32; // 320 ms por satélite
                constexpr std::size_t kMaxMixBlock = 7680 * 16; // <= OpenCL max_block_samples (131072)
                std::vector<Cf32RingQueue> dl_qs;
                dl_qs.reserve(n_sats);
                std::vector<std::vector<ntn::Cf32>> bufs(n_sats);
                std::vector<bool> req_inflight(n_sats, false);
                for (int s = 0; s < n_sats; ++s) {
                    dl_qs.emplace_back(kDlCap);
                    bufs[s].resize(kMaxMixBlock);
                }
                std::vector<ntn::Cf32> mixed(kMaxMixBlock);
                std::vector<ntn::Cf32> tmp_rx;
                bool logged_first_ue = false;
                bool logged_first_mix = false;

                std::uint64_t last_seq = UINT64_MAX;
                const double max_d_double = std::llround(cfg.max_delay_ms * 1e-3 * cfg.srate_hz);
                const double ta_margin_samples = cfg.ta_margin_us * 1e-6 * cfg.srate_hz;
                ntn::TriSatWeights weights{1.0f, 0.0f, 0.0f};
                bool pace_started = false;
                Clock::time_point pace_origin{};
                bool ho_started = false;
                bool ho_triggered = cfg.ho_trigger_file.empty();
                int ho_stage = 0; // 3-sat: 0=(0.85,0.15,0), 1->(0,0.85,0.15), 2->(0,0.15,0.85)
                Clock::time_point ho_origin{};
                Clock::time_point last_trig_check{};
                std::uint64_t paced_samples = 0;

                auto store_weights = [&](const ntn::TriSatWeights& w) {
                    last_w1.store(w.w1, std::memory_order_relaxed);
                    last_w2.store(w.w2, std::memory_order_relaxed);
                    last_w3.store(w.w3, std::memory_order_relaxed);
                };

                if (cfg.ho_gain_profile) {
                    if (n_sats == 3) {
                        weights = ntn::compute_constellation_ho_weights(0, 0.0, cfg.ho_ramp_s);
                        store_weights(weights);
                        log_line("[MULTI-DL] 3-sat HO gain profile enabled (trig1=" + cfg.ho_trigger_file +
                                 ", trig2=" + cfg.ho_trigger_file2 + ", ramp=" + std::to_string(cfg.ho_ramp_s) +
                                 "s, (0.85,0.15,0.00)->(0.00,0.85,0.15)->(0.00,0.15,0.85))");
                    } else {
                        const auto dw = ntn::compute_ho_profile_weights(0.0, cfg.ho_hold_s, cfg.ho_ramp_s);
                        weights = {dw.w1, dw.w2, 0.0f};
                        store_weights(weights);
                        if (!cfg.ho_trigger_file.empty()) {
                            log_line("[MULTI-DL] HO gain profile enabled (trigger_file=" + cfg.ho_trigger_file +
                                     ", ramp=" + std::to_string(cfg.ho_ramp_s) + "s, 0.85,0.15 -> 0.15,0.85)");
                        } else {
                            log_line("[MULTI-DL] HO gain profile enabled: hold=" + std::to_string(cfg.ho_hold_s) +
                                     "s ramp=" + std::to_string(cfg.ho_ramp_s) + "s (0.85,0.15 -> 0.15,0.85)");
                        }
                    }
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
                    bool ok = true;
                    auto any_empty = [&]() {
                        for (int s = 0; s < n_sats; ++s) {
                            if (dl_qs[s].size() == 0) return true;
                        }
                        return false;
                    };
                    while (g_running.load(std::memory_order_relaxed) && any_empty()) {
                        unsigned char dummy = 0;
                        for (int s = 0; s < n_sats; ++s) {
                            if (!req_inflight[s] && dl_qs[s].size() == 0) {
                                if (zmq_send(req_socks[s], &dummy, 1, 0) < 0) { ok = false; break; }
                                req_inflight[s] = true;
                            }
                        }
                        if (!ok) break;
                        zmq_pollitem_t items[3];
                        int item_sat[3];
                        int nitems = 0;
                        for (int s = 0; s < n_sats; ++s) {
                            if (req_inflight[s]) {
                                item_sat[nitems] = s;
                                items[nitems++] = {req_socks[s], 0, ZMQ_POLLIN, 0};
                            }
                        }
                        if (nitems == 0) break;
                        const int prc = zmq_poll(items, nitems, 50);
                        if (prc < 0) { if (errno == EINTR) continue; ok = false; break; }
                        if (prc == 0) continue;
                        for (int i = 0; i < nitems; ++i) {
                            if (items[i].revents & ZMQ_POLLIN) {
                                const int s = item_sat[i];
                                bool infl = req_inflight[s];
                                if (!recv_ready(req_socks[s], dl_qs[s], infl)) { ok = false; break; }
                                req_inflight[s] = infl;
                            }
                        }
                    }
                    if (!ok || !g_running.load(std::memory_order_relaxed)) break;

                    std::size_t n = kMaxMixBlock;
                    for (int s = 0; s < n_sats; ++s) n = std::min(n, dl_qs[s].size());
                    if (!logged_first_mix && n > 0) {
                        std::string qinfo;
                        for (int s = 0; s < n_sats; ++s) {
                            if (s > 0) qinfo += ", ";
                            qinfo += "q" + std::to_string(s + 1) + "=" + std::to_string(dl_qs[s].size());
                        }
                        log_line("[MULTI-DL] First aligned blocks received: n=" + std::to_string(n) + " (" + qinfo + ")");
                        logged_first_mix = true;
                    }
                    if (!pace_started && n > 0) { pace_origin = Clock::now(); pace_started = true; }
                    if (!ho_started && n > 0) { ho_origin = Clock::now(); ho_started = true; }

                    if (tel_ptr) {
                        const auto tel = tel_ptr->latest();
                        if (tel.valid && tel.seq != last_seq) {
                            const auto nominal_ramp = static_cast<std::size_t>(cfg.srate_hz * 0.1);
                            const float w_cur[3] = {
                                last_w1.load(std::memory_order_relaxed),
                                last_w2.load(std::memory_order_relaxed),
                                last_w3.load(std::memory_order_relaxed),
                            };
                            auto apply_sat = [&](int s, bool present, double elev, double range, double delay_us,
                                                 double dop_hz, std::atomic<double>& snr_atom) {
                                if (!present) return;
                                dops_hz[s] = dop_hz;
                                float g = 1.0f;
                                if (cfg.link_budget.enabled) {
                                    evals[s] = ntn::evaluate_ntn_link_budget(elev, range, cfg.link_budget);
                                    g = evals[s].gain_linear;
                                    snr_atom.store(evals[s].snr_eff_db, std::memory_order_relaxed);
                                }
                                const double raw_d = delay_us * 1e-6 * cfg.srate_hz;
                                const auto ext = ntn::compute_zero_lag_target(
                                    raw_d, dop_hz, has_prev[s], prev_d[s], prev_f[s],
                                    max_d_double, ta_margin_samples, nominal_ramp);
                                has_prev[s] = true;
                                prev_d[s] = raw_d;
                                prev_f[s] = dop_hz;
                                // Enquanto o satélite estiver mudo (w_i == 0 em 3-sat), dá snap imediato
                                // para evitar estado `current_` congelado ao acordar no handover.
                                const std::size_t ramp_s = (n_sats >= 3 && w_cur[s] <= 0.0f) ? 0u : ext.ramp_samples;
                                ntn::LeoChannelParams p{ext.delay_samples, ext.doppler_hz, g, 0.0f};
                                if (gpu_dsps[s]) gpu_dsps[s]->set_target_params(p, ramp_s);
                                else cpu_dsps[s]->set_target_params(p, ramp_s);
                            };

                            apply_sat(0, true, tel.elevation_deg, tel.slant_range_m, tel.one_way_delay_us,
                                      tel.doppler_dl_hz, last_snr_dl_db);
                            apply_sat(1, tel.has_sat2, tel.sat2_elevation_deg, tel.sat2_slant_range_m,
                                      tel.sat2_one_way_delay_us, tel.sat2_doppler_dl_hz, last_sat2_snr_dl_db);
                            if (n_sats >= 3) {
                                apply_sat(2, tel.has_sat3, tel.sat3_elevation_deg, tel.sat3_slant_range_m,
                                          tel.sat3_one_way_delay_us, tel.sat3_doppler_dl_hz, last_sat3_snr_dl_db);
                            }

                            if (!cfg.ho_gain_profile) {
                                if (n_sats >= 3 && tel.has_sat2 && tel.has_sat3) {
                                    weights = ntn::compute_safe_tri_dl_weights(
                                        tel.elevation_deg, tel.fspl_dl_db,
                                        tel.sat2_elevation_deg, tel.sat2_fspl_dl_db,
                                        tel.sat3_elevation_deg, tel.sat3_fspl_dl_db);
                                    store_weights(weights);
                                } else if (tel.has_sat2) {
                                    const auto dw = ntn::compute_safe_dl_weights(
                                        tel.elevation_deg, tel.fspl_dl_db,
                                        tel.sat2_elevation_deg, tel.sat2_fspl_dl_db);
                                    weights = {dw.w1, dw.w2, 0.0f};
                                    store_weights(weights);
                                }
                            }
                            last_seq = tel.seq;
                        }
                    }

                    if (cfg.ho_gain_profile && ho_started) {
                        const auto now_ho = Clock::now();
                        if (n_sats >= 3) {
                            if (now_ho - last_trig_check >= std::chrono::milliseconds(5)) {
                                last_trig_check = now_ho;
                                if (ho_stage == 0 && !cfg.ho_trigger_file.empty() &&
                                    ::access(cfg.ho_trigger_file.c_str(), F_OK) == 0) {
                                    ho_stage = 1;
                                    ho_origin = now_ho;
                                    log_line("[MULTI-DL] HO #1 trigger detected — ramping (0.85,0.15,0.00) -> (0.00,0.85,0.15) over " +
                                             std::to_string(cfg.ho_ramp_s) + "s");
                                } else if (ho_stage == 1 && !cfg.ho_trigger_file2.empty() &&
                                           std::chrono::duration<double>(now_ho - ho_origin).count() >= cfg.ho_ramp_s &&
                                           ::access(cfg.ho_trigger_file2.c_str(), F_OK) == 0) {
                                    ho_stage = 2;
                                    ho_origin = now_ho;
                                    log_line("[MULTI-DL] HO #2 trigger detected — ramping (0.00,0.85,0.15) -> (0.00,0.15,0.85) over " +
                                             std::to_string(cfg.ho_ramp_s) + "s");
                                }
                            }
                            const double elapsed_s = std::chrono::duration<double>(now_ho - ho_origin).count();
                            weights = ntn::compute_constellation_ho_weights(ho_stage, elapsed_s, cfg.ho_ramp_s);
                        } else {
                            if (!ho_triggered) {
                                if (now_ho - last_trig_check >= std::chrono::milliseconds(5)) {
                                    last_trig_check = now_ho;
                                    if (::access(cfg.ho_trigger_file.c_str(), F_OK) == 0) {
                                        ho_triggered = true;
                                        ho_origin = now_ho;
                                        log_line("[MULTI-DL] HO trigger file detected — ramping w=(0.85,0.15) -> (0.15,0.85) over " +
                                                 std::to_string(cfg.ho_ramp_s) + "s");
                                    }
                                }
                                const auto dw = ntn::compute_ho_profile_weights(0.0, 1.0, cfg.ho_ramp_s);
                                weights = {dw.w1, dw.w2, 0.0f};
                            } else {
                                const double hold = cfg.ho_trigger_file.empty() ? cfg.ho_hold_s : 0.0;
                                const double elapsed_s = std::chrono::duration<double>(now_ho - ho_origin).count();
                                const auto dw = ntn::compute_ho_profile_weights(elapsed_s, hold, cfg.ho_ramp_s);
                                weights = {dw.w1, dw.w2, 0.0f};
                            }
                        }
                        store_weights(weights);
                    }

                    if (n > 0) {
                        const float w_arr[3] = {weights.w1, weights.w2, weights.w3};
                        for (int s = 0; s < n_sats; ++s) dl_qs[s].pop(bufs[s].data(), n);
                        if (cfg.link_budget.enabled || tdl_on) {
                            float sigma_per_sat = 0.0f;
                            if (cfg.link_budget.enabled) {
                                for (int s = 0; s < n_sats; ++s) {
                                    if (w_arr[s] > 0.0f) rms_dl.update(bufs[s].data(), n);
                                }
                                const float sigma_rx = rms_dl.zenith_noise_std(cfg.link_budget.snr_zenith_db, 0.50);
                                const float w_norm = std::max(
                                    std::sqrt(weights.w1 * weights.w1 + weights.w2 * weights.w2 + weights.w3 * weights.w3),
                                    0.15f);
                                sigma_per_sat = (0.85f * sigma_rx) / w_norm;
                            }
                            const double dt_s = static_cast<double>(n) / cfg.srate_hz;
                            for (int s = 0; s < n_sats; ++s) {
                                if (n_sats >= 3 && w_arr[s] <= 0.0f) continue;
                                const std::array<ntn::Cf32, 4> taps = tdl_on
                                    ? faders[s].step(dt_s, evals[s].k_factor_db, dops_hz[s])
                                    : std::array<ntn::Cf32, 4>{{{1.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}}};
                                if (gpu_dsps[s]) gpu_dsps[s]->update_fast_params(sigma_per_sat, tdl_on, taps);
                                else cpu_dsps[s]->update_fast_params(sigma_per_sat, tdl_on, taps);
                            }
                        }
                        for (int s = 0; s < n_sats; ++s) {
                            // Mantém lockstep ZMQ drenado acima, mas pula DSP/OpenCL no satélite com peso zero.
                            if (n_sats >= 3 && w_arr[s] <= 0.0f) continue;
                            if (gpu_dsps[s]) gpu_dsps[s]->process(bufs[s].data(), bufs[s].data(), n);
                            else cpu_dsps[s]->process(bufs[s].data(), bufs[s].data(), n);
                        }
                        if (n_sats >= 3) {
                            ntn::mix_tri_sat_dl(bufs[0].data(), bufs[1].data(), bufs[2].data(), mixed.data(), n, weights);
                        } else {
                            ntn::mix_dual_sat_dl(bufs[0].data(), bufs[1].data(), mixed.data(), n, {weights.w1, weights.w2});
                        }
                    }

                    zmq_msg_t out_msg;
                    if (zmq_msg_init_size(&out_msg, n * sizeof(ntn::Cf32)) != 0) break;
                    if (n > 0) std::memcpy(zmq_msg_data(&out_msg), mixed.data(), n * sizeof(ntn::Cf32));
                    if (zmq_msg_send(&out_msg, rep_ue, 0) < 0) { zmq_msg_close(&out_msg); break; }
                    zmq_msg_close(&out_msg);

                    const auto us = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count());

                    if (cfg.realtime_pace && pace_started && n > 0) {
                        paced_samples += n;
                        auto tp = pace_origin + std::chrono::duration_cast<Clock::duration>(
                            std::chrono::duration<double>(static_cast<double>(paced_samples) / cfg.srate_hz));
                        auto now = Clock::now();
                        if (tp > now) std::this_thread::sleep_until(tp);
                        else if (now - tp > std::chrono::milliseconds(2000)) { pace_origin = now; paced_samples = 0; }
                    }

                    dl_stats.samples.fetch_add(n, std::memory_order_relaxed);
                    dl_stats.blocks.fetch_add(1, std::memory_order_relaxed);
                    dl_stats.total_loop_us.fetch_add(us, std::memory_order_relaxed);
                    update_max(dl_stats.max_loop_us, us);
                    std::size_t slip = 0;
                    for (int s = 0; s < n_sats; ++s) {
                        slip += gpu_dsps[s] ? gpu_dsps[s]->sample_slip() : cpu_dsps[s]->sample_slip();
                    }
                    dl_stats.slip.store(slip, std::memory_order_relaxed);
                }

                for (auto* sock : req_socks) zmq_close(sock);
                zmq_close(rep_ue);
            } catch (const std::exception& e) {
                log_line(std::string("[MULTI-DL] Fatal error: ") + e.what());
                g_running.store(false, std::memory_order_relaxed);
                ul_cv->notify_all();
            }
        };

        // UL deadlock-free e sem overflow pré-attach:
        auto run_multi_ul_sat = [zmq_ctx, &cfg, n_sats, tel_ptr = telemetry.get(), &ul_stats,
                                 &last_w1, &last_w2, &last_w3, ul_mutex, ul_cv, ul_queues](
                                    int sat_idx, std::string rep_ep) {
            try {
                using Clock = std::chrono::steady_clock;
                const auto init_d = static_cast<std::size_t>(std::llround(cfg.delay_ms * 1e-3 * cfg.srate_hz));
                const auto max_d = static_cast<std::size_t>(std::llround(cfg.max_delay_ms * 1e-3 * cfg.srate_hz));
                ntn::DynamicLeoDsp dsp(cfg.srate_hz, max_d, {static_cast<double>(init_d), 0.0, 1.0f, 0.0f});
                const std::uint32_t ul_seeds[3] = {0x50506060u, 0x70708080u, 0xB0B0C0C0u};
                const std::uint32_t fader_seeds[3] = {0x303u, 0x404u, 0x505u};
                dsp.set_rng_seed(ul_seeds[sat_idx - 1]);
                ntn::ActiveSymbolRmsTracker rms_ul;
                ntn::NtnTdlDFader fader_ul(fader_seeds[sat_idx - 1]);
                ntn::LinkBudgetEval last_eval = ntn::evaluate_ntn_link_budget(90.0, cfg.link_budget.altitude_m, cfg.link_budget);
                double last_dop_hz = 0.0;
                const bool tdl_on = (cfg.link_budget.tdl_profile == ntn::TdlProfile::NtnTdlD);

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

                auto& my_q = *(*ul_queues)[sat_idx - 1];
                constexpr std::size_t kDefaultBlock = 7680;
                std::vector<ntn::Cf32> chunk(kDefaultBlock, ntn::Cf32{0.0f, 0.0f});
                std::vector<ntn::Cf32> out_buf(kDefaultBlock, ntn::Cf32{0.0f, 0.0f});
                const std::vector<ntn::Cf32> zero_buf(kDefaultBlock, ntn::Cf32{0.0f, 0.0f});
                std::uint64_t last_seq = UINT64_MAX;
                const double max_d_double = static_cast<double>(max_d);
                const double ta_margin_samples = cfg.ta_margin_us * 1e-6 * cfg.srate_hz;
                bool has_prev_tel = false;
                double prev_delay_s = 0.0, prev_dop_hz = 0.0;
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

                    const float w_sat = (sat_idx == 1) ? last_w1.load(std::memory_order_relaxed)
                                      : (sat_idx == 2) ? last_w2.load(std::memory_order_relaxed)
                                                       : last_w3.load(std::memory_order_relaxed);
                    const bool skip_dsp = (n_sats >= 3 && w_sat <= 0.0f);

                    if (tel_ptr) {
                        const auto tel = tel_ptr->latest();
                        if (tel.valid && tel.seq != last_seq) {
                            const auto nominal_ramp = static_cast<std::size_t>(cfg.srate_hz * 0.1);
                            bool present = false;
                            double elev = 90.0, range = cfg.link_budget.altitude_m, delay_us = 0.0, dop_hz = 0.0;
                            if (sat_idx == 1) {
                                present = true; elev = tel.elevation_deg; range = tel.slant_range_m;
                                delay_us = tel.one_way_delay_us; dop_hz = tel.doppler_ul_hz;
                            } else if (sat_idx == 2 && tel.has_sat2) {
                                present = true; elev = tel.sat2_elevation_deg; range = tel.sat2_slant_range_m;
                                delay_us = tel.sat2_one_way_delay_us; dop_hz = tel.sat2_doppler_ul_hz;
                            } else if (sat_idx == 3 && tel.has_sat3) {
                                present = true; elev = tel.sat3_elevation_deg; range = tel.sat3_slant_range_m;
                                delay_us = tel.sat3_one_way_delay_us; dop_hz = tel.sat3_doppler_ul_hz;
                            }
                            if (present) {
                                last_dop_hz = dop_hz;
                                float g = 1.0f;
                                if (cfg.link_budget.enabled) {
                                    last_eval = ntn::evaluate_ntn_link_budget(elev, range, cfg.link_budget);
                                    g = last_eval.gain_linear;
                                }
                                const double raw_d = delay_us * 1e-6 * cfg.srate_hz;
                                const auto ext = ntn::compute_zero_lag_target(
                                    raw_d, dop_hz, has_prev_tel, prev_delay_s, prev_dop_hz,
                                    max_d_double, ta_margin_samples, nominal_ramp);
                                has_prev_tel = true;
                                prev_delay_s = raw_d;
                                prev_dop_hz = dop_hz;
                                const std::size_t ramp_s = skip_dsp ? 0u : ext.ramp_samples;
                                dsp.set_target_params({ext.delay_samples, ext.doppler_hz, g, 0.0f}, ramp_s);
                            }
                            last_seq = tel.seq;
                        }
                    }

                    const ntn::Cf32* send_ptr = zero_buf.data();
                    if (!skip_dsp) {
                        if (cfg.link_budget.enabled || tdl_on) {
                            float sigma_ul = 0.0f;
                            if (cfg.link_budget.enabled) {
                                rms_ul.update(chunk.data(), got);
                                sigma_ul = rms_ul.zenith_noise_std(cfg.link_budget.snr_zenith_db, 0.35);
                            }
                            const std::array<ntn::Cf32, 4> taps = tdl_on
                                ? fader_ul.step(static_cast<double>(got) / cfg.srate_hz, last_eval.k_factor_db, last_dop_hz)
                                : std::array<ntn::Cf32, 4>{{{1.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}}};
                            dsp.update_fast_params(sigma_ul, tdl_on, taps);
                        }

                        dsp.process(chunk.data(), out_buf.data(), got);
                        send_ptr = out_buf.data();
                    }

                    zmq_msg_t out_msg;
                    if (zmq_msg_init_size(&out_msg, got * sizeof(ntn::Cf32)) != 0) break;
                    std::memcpy(zmq_msg_data(&out_msg), send_ptr, got * sizeof(ntn::Cf32));
                    if (zmq_msg_send(&out_msg, rep, 0) < 0) { zmq_msg_close(&out_msg); break; }
                    zmq_msg_close(&out_msg);

                    if (sat_idx == 1) {
                        const auto us = static_cast<std::uint64_t>(
                            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count());
                        ul_stats.samples.fetch_add(got, std::memory_order_relaxed);
                        ul_stats.blocks.fetch_add(1, std::memory_order_relaxed);
                        ul_stats.total_loop_us.fetch_add(us, std::memory_order_relaxed);
                        update_max(ul_stats.max_loop_us, us);
                    }
                    if (dsp.sample_slip() > 0) {
                        ul_stats.slip.fetch_add(dsp.sample_slip(), std::memory_order_relaxed);
                    }
                }
                zmq_close(rep);
            } catch (const std::exception& e) {
                log_line("[MULTI-UL-SAT" + std::to_string(sat_idx) + "] Fatal error: " + e.what());
                g_running.store(false, std::memory_order_relaxed);
                ul_cv->notify_all();
            }
        };

        auto run_multi_ul_reader = [zmq_ctx, &cfg, n_sats, &ul_stats, ul_mutex, ul_cv, ul_queues]() {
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
                auto any_half_full = [&]() {
                    for (int s = 0; s < n_sats; ++s) {
                        if ((*ul_queues)[s]->size() >= (*ul_queues)[s]->capacity() / 2) return true;
                    }
                    return false;
                };
                while (g_running.load(std::memory_order_relaxed)) {
                    {
                        // Backpressure lockstep: só lê mais do UE quando TODAS as filas têm espaço.
                        std::unique_lock<std::mutex> lk(*ul_mutex);
                        while (g_running.load(std::memory_order_relaxed) && any_half_full()) {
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
                            for (int s = 0; s < n_sats; ++s) {
                                const std::size_t pushed = (*ul_queues)[s]->push(ptr, sc);
                                if (pushed < sc) {
                                    ul_stats.slip.fetch_add(sc - pushed, std::memory_order_relaxed);
                                }
                            }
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

        const std::string ul_eps[3] = {cfg.ul_out, cfg.ul_out2, cfg.ul_out3};
        workers.emplace_back(run_multi_dl);
        workers.emplace_back(run_multi_ul_reader);
        for (int s = 0; s < n_sats; ++s) {
            workers.emplace_back(run_multi_ul_sat, s + 1, ul_eps[s]);
        }
    } else {
        workers.emplace_back(run_direction, zmq_ctx, "DL", true, cfg.dl_in, cfg.dl_out, std::cref(cfg), telemetry.get(), std::ref(dl_stats), &last_snr_dl_db);
        workers.emplace_back(run_direction, zmq_ctx, "UL", false, cfg.ul_in, cfg.ul_out, std::cref(cfg), telemetry.get(), std::ref(ul_stats), nullptr);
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
                if (t.has_sat2 && cfg.mode == "multi-leo" && cfg.num_sats >= 3) {
                    char wbuf[96];
                    std::snprintf(wbuf, sizeof(wbuf), " sat2_elev=%.3f sat3_elev=%.3f w=(%.2f,%.2f,%.2f)",
                                  t.sat2_elevation_deg,
                                  t.sat3_elevation_deg,
                                  last_w1.load(std::memory_order_relaxed),
                                  last_w2.load(std::memory_order_relaxed),
                                  last_w3.load(std::memory_order_relaxed));
                    extra += wbuf;
                } else if (t.has_sat2) {
                    char wbuf[64];
                    std::snprintf(wbuf, sizeof(wbuf), " sat2_elev=%.3f w=(%.2f,%.2f)",
                                  t.sat2_elevation_deg,
                                  last_w1.load(std::memory_order_relaxed),
                                  last_w2.load(std::memory_order_relaxed));
                    extra += wbuf;
                }
                if (cfg.link_budget.enabled) {
                    const double snr1 = last_snr_dl_db.load(std::memory_order_relaxed);
                    if (std::isfinite(snr1)) {
                        char sbuf[128];
                        if (t.has_sat3 && cfg.mode == "multi-leo" && cfg.num_sats >= 3) {
                            const double snr2 = last_sat2_snr_dl_db.load(std::memory_order_relaxed);
                            const double snr3 = last_sat3_snr_dl_db.load(std::memory_order_relaxed);
                            if (std::isfinite(snr2) && std::isfinite(snr3)) {
                                std::snprintf(sbuf, sizeof(sbuf),
                                              " snr_dl_db=%.2f sat2_snr_dl_db=%.2f sat3_snr_dl_db=%.2f",
                                              snr1, snr2, snr3);
                            } else {
                                std::snprintf(sbuf, sizeof(sbuf), " snr_dl_db=%.2f", snr1);
                            }
                        } else if (t.has_sat2) {
                            const double snr2 = last_sat2_snr_dl_db.load(std::memory_order_relaxed);
                            if (std::isfinite(snr2)) {
                                std::snprintf(sbuf, sizeof(sbuf), " snr_dl_db=%.2f sat2_snr_dl_db=%.2f", snr1, snr2);
                            } else {
                                std::snprintf(sbuf, sizeof(sbuf), " snr_dl_db=%.2f", snr1);
                            }
                        } else {
                            std::snprintf(sbuf, sizeof(sbuf), " snr_dl_db=%.2f", snr1);
                        }
                        extra += sbuf;
                    }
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
