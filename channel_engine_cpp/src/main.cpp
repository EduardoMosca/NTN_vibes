#include "dual_sat_mixer.hpp"
#include "dynamic_leo_dsp.hpp"
#include "fixed_delay_line.hpp"
#include "ntn_link_budget.hpp"
#include "opencl_leo_dsp.hpp"
#include "telemetry_subscriber.hpp"
#include "zmq_ipc_transport.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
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
    int num_sats = 2;                  // 2..24 (constellation default 3 if unset)
    int num_ues = 1;                   // 1..16 (Marco 8: Multi-UE 3D N_sat x M_UE)
    std::string backend = "cpu";       // cpu | opencl
    bool realtime_pace = false;        // true por padrão em --mode leo / multi-leo / constellation
    bool realtime_pace_explicit = false;
    bool ho_gain_profile = false;      // rampa determinística de potência p/ Event A3 / XnAP (Marco 5/6/7)
    double ho_hold_s = 12.0;
    double ho_ramp_s = 16.0;
    std::string ho_trigger_file;       // se definido, segura estágio 0 até este arquivo surgir
    std::string ho_trigger_file2;      // Marco 6 (3 sats): segura estágio 1 até este arquivo surgir
    std::string ho_trigger_files_csv;  // Marco 7 (N sats): lista separada por vírgula
    std::string ho_chain_csv;          // Marco 7 (N sats): índices 1-based visíveis, ex.: "1,2,3"
    std::string rf_sats_csv;           // Marco 7: índices 1-based com lockstep RF ZMQ/OpenCL (vazio = todos)
    std::string ipc_dir = "/tmp/ntn5g";
    double srate_hz = 7.68e6;
    double delay_ms = 2.525200;
    double max_delay_ms = 12.0;        // Suficiente para LEO ~600 km até baixa elevação (~2000 km+)
    double ta_margin_us = 0.0;         // Margem one-way opcional em us (ex.: 1.5 p/ evitar ta < 0 no OCUDU PRACH)
    double fspl_ref_db = 154.8;
    float noise_dbfs = -200.0f;        // <= -150 desabilita AWGN legado
    bool bandwidth_mhz_explicit = false;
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

constexpr int kMaxConstellationSats = 24;
constexpr int kMaxUes = 16;

std::string replace_ue_placeholder(std::string tpl, int ue_idx_1based) {
    constexpr const char* kTag = "{ue}";
    const std::string rep = std::to_string(ue_idx_1based);
    std::size_t pos = 0;
    while ((pos = tpl.find(kTag, pos)) != std::string::npos) {
        tpl.replace(pos, 4, rep);
        pos += rep.size();
    }
    return tpl;
}

const ntn::SatTelemetry* find_sat_for_ue(const ntn::TelemetrySample& tel, int ue_0idx, int sat_1idx) {
    const std::vector<ntn::SatTelemetry>* vec = nullptr;
    if (!tel.ues.empty()) {
        for (const auto& u : tel.ues) {
            if (u.ue_idx == ue_0idx + 1) {
                vec = &u.sats;
                break;
            }
        }
        if (!vec) {
            const std::size_t ui = (static_cast<std::size_t>(ue_0idx) < tel.ues.size())
                ? static_cast<std::size_t>(ue_0idx) : 0u;
            vec = &tel.ues[ui].sats;
        }
    } else if (!tel.sats.empty()) {
        vec = &tel.sats;
    }
    if (!vec || vec->empty()) {
        return nullptr;
    }
    for (const auto& st : *vec) {
        if (st.index == sat_1idx) {
            return &st;
        }
    }
    const std::size_t si = static_cast<std::size_t>(sat_1idx - 1);
    if (si < vec->size()) {
        return &(*vec)[si];
    }
    return nullptr;
}

std::vector<std::string> split_csv(const std::string& s) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    std::string item;
    while (std::getline(ss, item, ',')) {
        const auto b = item.find_first_not_of(" \t\r\n");
        const auto e = item.find_last_not_of(" \t\r\n");
        if (b != std::string::npos && e != std::string::npos) {
            out.push_back(item.substr(b, e - b + 1));
        }
    }
    return out;
}

double dl_occ_factor_for_bw(double bw_mhz) {
    // Ocupação real da grade OFDM (N_sc / N_fft) para wideband; mantém 0.50 em 5 MHz (M5–M9).
    if (bw_mhz >= 19.0) return 1272.0 / 2048.0; // 106 PRB / 2048 FFT (20 MHz)
    if (bw_mhz >= 9.0)  return 624.0 / 1024.0;  // 52 PRB / 1024 FFT (10 MHz)
    return 0.50;
}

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

    const std::size_t samples_per_ms = std::max<std::size_t>(1, static_cast<std::size_t>(std::llround(cfg.srate_hz * 1e-3)));
    const std::size_t max_ocl_block = std::max<std::size_t>(131072, samples_per_ms * 16);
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
                    cfg.srate_hz, max_delay_samples, max_ocl_block, init_params, cfg.kernel_path);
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
    const std::size_t rms_sym_len = std::max<std::size_t>(64, samples_per_ms / 14);
    ntn::ActiveSymbolRmsTracker rms_tracker(rms_sym_len);
    const std::uint32_t base_seed = cfg.link_budget.channel_seed ^ (is_dl ? 0x1111u : 0x2222u);
    ntn::NtnTdlDFader fader(base_seed);
    ntn::Tr38811ChannelState ch_state(base_seed ^ 0xA3C5u, 0.0, 2.0,
                                     cfg.link_budget.sf_clamp_db, cfg.link_budget.los_warmup_s);
    ntn::LinkBudgetEval last_eval = ntn::evaluate_ntn_link_budget(90.0, cfg.link_budget.altitude_m, cfg.link_budget);
    double last_doppler_hz = 0.0;
    const bool tdl_on = (cfg.link_budget.tdl_profile != ntn::TdlProfile::None);
    const double occ_factor = is_dl ? dl_occ_factor_for_bw(cfg.link_budget.bandwidth_mhz) : 0.35;
    const double ta_margin_samples = cfg.ta_margin_us * 1e-6 * cfg.srate_hz;
    const double max_d_double = static_cast<double>(max_delay_samples);
    bool has_prev_tel = false;
    double prev_delay_s = 0.0;
    double prev_dop_hz = 0.0;
    const bool do_pace = is_dl && cfg.realtime_pace;
    bool pace_started = false;
    Clock::time_point pace_origin{};
    std::uint64_t paced_samples = 0;

    std::uint64_t block_idx = 0;
    while (g_running.load(std::memory_order_relaxed)) {
        if (!transport.recv_block(buf)) {
            break;
        }
        const auto t_dsp0 = Clock::now();
        if (do_pace && !pace_started && !buf.empty()) {
            pace_origin = t_dsp0;
            pace_started = true;
        }
        if (cfg.link_budget.enabled && !buf.empty() && (block_idx < 20 || (block_idx % 10 == 0))) {
            rms_tracker.update(buf.data(), buf.size());
        }
        ++block_idx;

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
                    if (cfg.link_budget.apply_shadow_fading) {
                        ch_state.step(0.1, tel.elevation_deg, cfg.link_budget.ntn_profile, cfg.link_budget.los_mode);
                        last_eval = ntn::evaluate_ntn_link_budget(
                            tel.elevation_deg, tel.slant_range_m, cfg.link_budget,
                            ch_state.los_state(), ch_state.shadow_fading_db());
                    } else {
                        last_eval = ntn::evaluate_ntn_link_budget(tel.elevation_deg, tel.slant_range_m, cfg.link_budget);
                    }
                    p.gain_linear = last_eval.gain_linear;
                    p.noise_std = rms_tracker.zenith_noise_std(cfg.link_budget.snr_zenith_db, occ_factor) * last_eval.noise_scale;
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
                ? (rms_tracker.zenith_noise_std(cfg.link_budget.snr_zenith_db, occ_factor) * last_eval.noise_scale)
                : noise_std;
            std::array<int, 4> delays = ntn::NtnTdlDFader::kDefaultDelays;
            std::array<ntn::Cf32, 4> taps = {{{1.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}}};
            const ntn::TdlProfile active_tdl = cfg.link_budget.apply_shadow_fading
                ? last_eval.tdl_active
                : cfg.link_budget.tdl_profile;
            const bool active_tdl_on = (active_tdl != ntn::TdlProfile::None);
            if (active_tdl_on) {
                const auto tr = ntn::evaluate_tr38811_sband(
                    telemetry ? telemetry->latest().elevation_deg : 90.0, cfg.link_budget.ntn_profile);
                const double ds_ns = cfg.link_budget.apply_shadow_fading
                    ? ((last_eval.los_state == ntn::LosState::Los) ? tr.ds_los_ns : tr.ds_nlos_ns)
                    : 0.0;
                taps = fader.step_profile(static_cast<double>(buf.size()) / cfg.srate_hz,
                                          active_tdl, last_eval.k_factor_db, last_doppler_hz,
                                          cfg.srate_hz, ds_ns, delays);
            }
            if (ocl_leo_dsp) {
                ocl_leo_dsp->update_fast_params(eff_noise, active_tdl_on, taps, delays);
            } else {
                cpu_leo_dsp->update_fast_params(eff_noise, active_tdl_on, taps, delays);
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

        const auto t_dsp1 = Clock::now();
        const auto us = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(t_dsp1 - t_dsp0).count());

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

        stats.samples.fetch_add(buf.size(), std::memory_order_relaxed);
        stats.blocks.fetch_add(1, std::memory_order_relaxed);
        stats.total_loop_us.fetch_add(us, std::memory_order_relaxed);
        update_max(stats.max_loop_us, us);
    }
}

void print_usage(const char* prog) {
    std::cout << "Usage: " << prog << " [options]\n"
              << "  --mode static|leo|multi-leo|constellation  Operation mode (default: static)\n"
              << "  --num-sats 2..24        Satellite count for multi-leo/constellation (default: 2)\n"
              << "  --num-ues 1..16         UE count for N_sat x M_UE matrix (default: 1)\n"
              << "  --ipc-dir <dir>         Base IPC directory for sat{1..N} sockets (default: /tmp/ntn5g)\n"
              << "  --ho-chain <csv>        1-based visible sat indices for HO chain, e.g. 1,2,3\n"
              << "  --rf-sats <csv>         1-based sat indices attached to RF ZMQ/OpenCL lockstep (default: all)\n"
              << "  --ho-trigger-files <c>  Comma-separated HO trigger files for N-sat chain\n"
              << "  --backend cpu|opencl    DSP backend for LEO modes (default: cpu)\n"
              << "  --realtime-pace         Lock DL sample cadence to 1.0x wall clock (default ON for leo)\n"
              << "  --no-realtime-pace      Disable 1.0x pacing (run as fast as possible)\n"
              << "  --ho-gain-profile       Apply deterministic beam-gain ramp for XnAP HO (Marco 5/6)\n"
              << "  --ho-hold-s <s>         Seconds holding SAT1 dominant before ramp (default: 12.0)\n"
              << "  --ho-ramp-s <s>         Ramp duration between satellites in seconds (default: 16.0)\n"
              << "  --ho-trigger-file <p>   Hold stage 0 until file <p> exists, then ramp\n"
              << "  --ho-trigger-file2 <p>  Hold stage 1 (3-sat) until file <p> exists, then ramp HO #2\n"
              << "  --srate <Hz>            Sample rate in Hz (default: 7.68e6)\n"
              << "  --bandwidth-mhz <MHz>   Channel bandwidth in MHz for TR 38.821 EIRP density (default: auto)\n"
              << "  --delay-ms <ms>         Initial/fixed one-way delay in ms\n"
              << "  --max-delay-ms <ms>     Ring buffer max delay in ms (default: 12.0)\n"
              << "  --ta-margin-us <us>     Optional one-way delay margin in us (default: 0.0)\n"
              << "  --noise-dbfs <dBFS>     Legacy AWGN level per I/Q component (default: off)\n"
              << "  --snr-zenith-db <dB>    Enable TR 38.811/38.821 NTN link budget with zenith SNR\n"
              << "  --ntn-profile <p>       clean|rural|suburban|urban|dense-urban (default: clean)\n"
              << "  --channel-profile <p>   TR 38.811 profile: rural|suburban|urban|dense-urban (enables Markov LOS/NLOS + AR(1) SF)\n"
              << "  --channel-seed <int>    Deterministic seed for TR 38.811 fading/Markov/SF (default: 20903)\n"
              << "  --los-mode <m>          auto|los|nlos (default: auto)\n"
              << "  --los-warmup-s <s>      Initial LOS warmup window for attach (default: 18.0)\n"
              << "  --nlos-tdl <p>          ntn-tdl-a|ntn-tdl-c (default: ntn-tdl-a)\n"
              << "  --tdl-profile <p>       none|auto|ntn-tdl-d|ntn-tdl-a|ntn-tdl-c (default: none)\n"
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
        else if (arg == "--num-ues") cfg.num_ues = std::stoi(next());
        else if (arg == "--backend") cfg.backend = next();
        else if (arg == "--realtime-pace") { cfg.realtime_pace = true; cfg.realtime_pace_explicit = true; }
        else if (arg == "--no-realtime-pace") { cfg.realtime_pace = false; cfg.realtime_pace_explicit = true; }
        else if (arg == "--ho-gain-profile") cfg.ho_gain_profile = true;
        else if (arg == "--ho-hold-s") cfg.ho_hold_s = std::stod(next());
        else if (arg == "--ho-ramp-s") cfg.ho_ramp_s = std::stod(next());
        else if (arg == "--ho-trigger-file") cfg.ho_trigger_file = next();
        else if (arg == "--ho-trigger-file2") cfg.ho_trigger_file2 = next();
        else if (arg == "--ho-trigger-files") cfg.ho_trigger_files_csv = next();
        else if (arg == "--ho-chain") cfg.ho_chain_csv = next();
        else if (arg == "--rf-sats") cfg.rf_sats_csv = next();
        else if (arg == "--ipc-dir") cfg.ipc_dir = next();
        else if (arg == "--srate") cfg.srate_hz = std::stod(next());
        else if (arg == "--bandwidth-mhz") { cfg.link_budget.bandwidth_mhz = std::stod(next()); cfg.bandwidth_mhz_explicit = true; }
        else if (arg == "--delay-ms") cfg.delay_ms = std::stod(next());
        else if (arg == "--max-delay-ms") cfg.max_delay_ms = std::stod(next());
        else if (arg == "--ta-margin-us") cfg.ta_margin_us = std::stod(next());
        else if (arg == "--noise-dbfs") cfg.noise_dbfs = std::stof(next());
        else if (arg == "--snr-zenith-db") { cfg.link_budget.enabled = true; cfg.link_budget.snr_zenith_db = std::stod(next()); }
        else if (arg == "--ntn-profile") cfg.link_budget.ntn_profile = ntn::parse_ntn_profile(next());
        else if (arg == "--channel-profile") {
            cfg.link_budget.ntn_profile = ntn::parse_ntn_profile(next());
            cfg.link_budget.apply_shadow_fading = true;
            if (cfg.link_budget.tdl_profile == ntn::TdlProfile::None) {
                cfg.link_budget.tdl_profile = ntn::TdlProfile::Auto;
            }
        }
        else if (arg == "--channel-seed") cfg.link_budget.channel_seed = static_cast<std::uint32_t>(std::stoul(next()));
        else if (arg == "--los-mode") cfg.link_budget.los_mode = ntn::parse_los_mode(next());
        else if (arg == "--los-warmup-s") cfg.link_budget.los_warmup_s = std::stod(next());
        else if (arg == "--nlos-tdl") cfg.link_budget.nlos_tdl_profile = ntn::parse_tdl_profile(next());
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

    std::size_t discard(std::size_t max_n) {
        const std::size_t take = std::min(max_n, count);
        if (take == 0) return 0;
        head = (head + take) % buf.size();
        count -= take;
        return take;
    }
};

/// Pool persistente leve (zero criação de thread por bloco) para paralelizar
/// o processamento DSP de múltiplos UEs no fallback CPU.
class ParallelTaskPool {
public:
    explicit ParallelTaskPool(int max_tasks) {
        const int extra = std::max(0, max_tasks - 1);
        workers_.reserve(static_cast<std::size_t>(extra));
        for (int i = 0; i < extra; ++i) {
            const int tid = i + 1;
            workers_.emplace_back([this, tid]() {
                std::uint64_t seen_gen = 0;
                while (true) {
                    std::function<void(int)> fn_local;
                    {
                        std::unique_lock<std::mutex> lk(mu_);
                        cv_.wait(lk, [&]() { return stop_ || gen_ != seen_gen; });
                        if (stop_) return;
                        seen_gen = gen_;
                        if (tid >= count_) continue;
                        fn_local = fn_;
                    }
                    if (fn_local) {
                        fn_local(tid);
                    }
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        if (--pending_ == 0) {
                            done_cv_.notify_one();
                        }
                    }
                }
            });
        }
    }

    ~ParallelTaskPool() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& t : workers_) {
            if (t.joinable()) t.join();
        }
    }

    ParallelTaskPool(const ParallelTaskPool&) = delete;
    ParallelTaskPool& operator=(const ParallelTaskPool&) = delete;

    void run(int count, const std::function<void(int)>& fn) {
        if (count <= 0) return;
        if (count == 1 || workers_.empty()) {
            for (int i = 0; i < count; ++i) fn(i);
            return;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            fn_ = fn;
            count_ = count;
            pending_ = std::min(count - 1, static_cast<int>(workers_.size()));
            ++gen_;
        }
        cv_.notify_all();
        fn(0);
        // Caso count exceda workers_+1, executa o restante na thread chamadora.
        for (int i = static_cast<int>(workers_.size()) + 1; i < count; ++i) {
            fn(i);
        }
        std::unique_lock<std::mutex> lk(mu_);
        done_cv_.wait(lk, [&]() { return pending_ == 0; });
        fn_ = nullptr;
    }

private:
    std::vector<std::thread> workers_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable done_cv_;
    std::function<void(int)> fn_;
    int count_ = 0;
    int pending_ = 0;
    std::uint64_t gen_ = 0;
    bool stop_ = false;
};

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    Config cfg = parse_args(argc, argv);
    if (!cfg.bandwidth_mhz_explicit && cfg.srate_hz > 10.0e6) {
        cfg.link_budget.bandwidth_mhz = (cfg.srate_hz > 20.0e6) ? 20.0 : 10.0;
    }
    if (cfg.mode == "constellation") {
        cfg.mode = "multi-leo";
        if (cfg.num_sats < 3) cfg.num_sats = 3;
    }
    if (cfg.num_sats < 2 || cfg.num_sats > kMaxConstellationSats) {
        std::cerr << "Invalid --num-sats " << cfg.num_sats << " (must be 2.." << kMaxConstellationSats << ")\n";
        return 2;
    }
    if (cfg.num_ues < 1 || cfg.num_ues > kMaxUes) {
        std::cerr << "Invalid --num-ues " << cfg.num_ues << " (must be 1.." << kMaxUes << ")\n";
        return 2;
    }
    if (!cfg.realtime_pace_explicit && (cfg.mode == "leo" || cfg.mode == "multi-leo")) {
        cfg.realtime_pace = true;
    }
    log_line("=== ntn5g_channel_engine (mode=" + cfg.mode + ", num_sats=" +
             std::to_string(cfg.mode == "multi-leo" ? cfg.num_sats : 1) +
             ", num_ues=" + std::to_string(cfg.num_ues) +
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
    using WeightMatrix = std::array<std::array<std::atomic<float>, kMaxConstellationSats>, kMaxUes>;
    using VisMatrix = std::array<std::array<std::atomic<bool>, kMaxConstellationSats>, kMaxUes>;
    using SnrMatrix = std::array<std::array<std::atomic<double>, kMaxConstellationSats>, kMaxUes>;
    auto shared_weights = std::make_shared<WeightMatrix>();
    auto shared_vis = std::make_shared<VisMatrix>();
    auto shared_snr = std::make_shared<SnrMatrix>();
    for (int u = 0; u < kMaxUes; ++u) {
        for (int i = 0; i < kMaxConstellationSats; ++i) {
            (*shared_weights)[u][i].store(i == 0 ? 1.0f : 0.0f, std::memory_order_relaxed);
            (*shared_vis)[u][i].store(true, std::memory_order_relaxed);
            (*shared_snr)[u][i].store(NAN, std::memory_order_relaxed);
        }
    }

    // Endpoints DL/UL dinâmicos por UE (preserva --dl-out / --ul-in para UE1).
    std::vector<std::string> ue_dl_eps(static_cast<std::size_t>(cfg.num_ues));
    std::vector<std::string> ue_ul_eps(static_cast<std::size_t>(cfg.num_ues));
    for (int u = 0; u < cfg.num_ues; ++u) {
        if (u == 0) {
            ue_dl_eps[0] = cfg.dl_out;
            ue_ul_eps[0] = cfg.ul_in;
        } else {
            const std::string uid = std::to_string(u + 1);
            ue_dl_eps[static_cast<std::size_t>(u)] = "ipc://" + cfg.ipc_dir + "/ue" + uid + "_dl_in.ipc";
            ue_ul_eps[static_cast<std::size_t>(u)] = "ipc://" + cfg.ipc_dir + "/ue" + uid + "_ul_in.ipc";
        }
    }

    // Endpoints DL/UL dinâmicos para sat1..satN (preserva overrides legados --dl-in{,2,3} / --ul-out{,2,3}).
    std::vector<std::string> dl_eps_all(static_cast<std::size_t>(cfg.num_sats));
    std::vector<std::string> ul_eps_all(static_cast<std::size_t>(cfg.num_sats));
    for (int s = 0; s < cfg.num_sats; ++s) {
        const std::string idx_s = std::to_string(s + 1);
        if (s == 0) {
            dl_eps_all[s] = cfg.dl_in;
            ul_eps_all[s] = cfg.ul_out;
        } else if (s == 1) {
            dl_eps_all[s] = cfg.dl_in2;
            ul_eps_all[s] = cfg.ul_out2;
        } else if (s == 2) {
            dl_eps_all[s] = cfg.dl_in3;
            ul_eps_all[s] = cfg.ul_out3;
        } else {
            dl_eps_all[s] = "ipc://" + cfg.ipc_dir + "/sat" + idx_s + "_dl_in.ipc";
            ul_eps_all[s] = "ipc://" + cfg.ipc_dir + "/sat" + idx_s + "_ul_out.ipc";
        }
    }

    // Cadeia de handover (índices 0-based) e arquivos trigger correspondentes.
    std::vector<int> ho_chain_0idx;
    if (!cfg.ho_chain_csv.empty()) {
        for (const auto& tok : split_csv(cfg.ho_chain_csv)) {
            const int idx1 = std::stoi(tok);
            if (idx1 >= 1 && idx1 <= cfg.num_sats) {
                ho_chain_0idx.push_back(idx1 - 1);
            }
        }
    }
    if (ho_chain_0idx.empty()) {
        for (int s = 0; s < std::min(cfg.num_sats, 3); ++s) {
            ho_chain_0idx.push_back(s);
        }
    }
    std::vector<std::string> ho_trig_files;
    if (!cfg.ho_trigger_files_csv.empty()) {
        ho_trig_files = split_csv(cfg.ho_trigger_files_csv);
    } else {
        if (!cfg.ho_trigger_file.empty()) ho_trig_files.push_back(cfg.ho_trigger_file);
        if (!cfg.ho_trigger_file2.empty()) ho_trig_files.push_back(cfg.ho_trigger_file2);
    }

    std::vector<std::vector<std::string>> ue_ho_trig_files(static_cast<std::size_t>(cfg.num_ues));
    for (int u = 0; u < cfg.num_ues; ++u) {
        ue_ho_trig_files[static_cast<std::size_t>(u)].reserve(ho_trig_files.size());
        for (const auto& tpl : ho_trig_files) {
            ue_ho_trig_files[static_cast<std::size_t>(u)].push_back(replace_ue_placeholder(tpl, u + 1));
        }
    }

    // Satélites acoplados ao lockstep ZMQ/OpenCL (0-based). Vazio = todos (retrocompatível M4–M6).
    std::vector<int> rf_sat_0idx;
    std::vector<int> sat_to_rf(static_cast<std::size_t>(cfg.num_sats), -1);
    if (!cfg.rf_sats_csv.empty()) {
        for (const auto& tok : split_csv(cfg.rf_sats_csv)) {
            const int idx1 = std::stoi(tok);
            if (idx1 >= 1 && idx1 <= cfg.num_sats && sat_to_rf[static_cast<std::size_t>(idx1 - 1)] < 0) {
                sat_to_rf[static_cast<std::size_t>(idx1 - 1)] = static_cast<int>(rf_sat_0idx.size());
                rf_sat_0idx.push_back(idx1 - 1);
            }
        }
    }
    if (rf_sat_0idx.empty()) {
        sat_to_rf.assign(static_cast<std::size_t>(cfg.num_sats), -1);
        for (int s = 0; s < cfg.num_sats; ++s) {
            sat_to_rf[static_cast<std::size_t>(s)] = s;
            rf_sat_0idx.push_back(s);
        }
    }

    std::vector<std::thread> workers;
    if (cfg.mode == "multi-leo") {
        const int n_sats = cfg.num_sats;
        const int n_ues = cfg.num_ues;
        const int rf_count = static_cast<int>(rf_sat_0idx.size());
        const std::size_t samples_per_ms = std::max<std::size_t>(1, static_cast<std::size_t>(std::llround(cfg.srate_hz * 1e-3)));
        const std::size_t max_ocl_block = std::max<std::size_t>(131072, samples_per_ms * 16);
        const std::size_t kMaxQueue = samples_per_ms * 80; // 80 ms cap pré-alocado (escala p/ 10/20 MHz)
        auto ul_mutex = std::make_shared<std::mutex>();
        auto ul_cv = std::make_shared<std::condition_variable>();
        using QueueMatrix = std::vector<std::vector<std::unique_ptr<Cf32RingQueue>>>;
        auto ul_queues = std::make_shared<QueueMatrix>(static_cast<std::size_t>(rf_count));
        for (int r = 0; r < rf_count; ++r) {
            (*ul_queues)[static_cast<std::size_t>(r)].reserve(static_cast<std::size_t>(n_ues));
            for (int u = 0; u < n_ues; ++u) {
                (*ul_queues)[static_cast<std::size_t>(r)].push_back(std::make_unique<Cf32RingQueue>(kMaxQueue));
            }
        }

        // Captura explícita por valor dos shared_ptr/parâmetros para garantir lifetime seguro.
        auto run_multi_dl = [zmq_ctx, &cfg, n_sats, n_ues, rf_count, rf_sat_0idx, sat_to_rf,
                             samples_per_ms, max_ocl_block,
                             dl_eps_all, ue_dl_eps, ho_chain_0idx, ue_ho_trig_files,
                             tel_ptr = telemetry.get(), &dl_stats,
                             shared_weights, shared_vis, shared_snr, ul_cv]() {
            try {
                using Clock = std::chrono::steady_clock;
                auto init_dsp = [&](const std::string& tag)
                    -> std::pair<std::unique_ptr<ntn::DynamicLeoDsp>, std::unique_ptr<ntn::OpenCLLeoDsp>> {
                    const auto init_d = static_cast<std::size_t>(std::llround(cfg.delay_ms * 1e-3 * cfg.srate_hz));
                    const auto max_d = static_cast<std::size_t>(std::llround(cfg.max_delay_ms * 1e-3 * cfg.srate_hz));
                    ntn::LeoChannelParams p{static_cast<double>(init_d), 0.0, 1.0f, 0.0f};
                    if (cfg.backend == "opencl" && ntn::OpenCLLeoDsp::is_available()) {
                        try {
                            auto gpu = std::make_unique<ntn::OpenCLLeoDsp>(cfg.srate_hz, max_d, max_ocl_block, p, cfg.kernel_path);
                            log_line("[" + tag + "] OpenCL(" + gpu->device_name() + ")");
                            return {nullptr, std::move(gpu)};
                        } catch (const std::exception& e) {
                            log_line("[" + tag + "] OpenCL fallback -> CPU: " + e.what());
                        }
                    }
                    return {std::make_unique<ntn::DynamicLeoDsp>(cfg.srate_hz, max_d, p), nullptr};
                };

                // Matriz M_UE x rf_count de DSPs, faders, estados TR 38.811 e rastreadores cinemáticos independentes.
                std::vector<std::vector<std::unique_ptr<ntn::DynamicLeoDsp>>> cpu_dsps(static_cast<std::size_t>(n_ues));
                std::vector<std::vector<std::unique_ptr<ntn::OpenCLLeoDsp>>> gpu_dsps(static_cast<std::size_t>(n_ues));
                std::vector<std::vector<ntn::NtnTdlDFader>> faders(static_cast<std::size_t>(n_ues));
                std::vector<std::vector<ntn::Tr38811ChannelState>> ch_states(static_cast<std::size_t>(n_ues));
                std::vector<std::vector<ntn::LinkBudgetEval>> evals(
                    static_cast<std::size_t>(n_ues),
                    std::vector<ntn::LinkBudgetEval>(
                        static_cast<std::size_t>(n_sats),
                        ntn::evaluate_ntn_link_budget(90.0, cfg.link_budget.altitude_m, cfg.link_budget)));
                std::vector<std::vector<double>> elevs_deg(static_cast<std::size_t>(n_ues), std::vector<double>(static_cast<std::size_t>(n_sats), 90.0));
                std::vector<std::vector<double>> dops_hz(static_cast<std::size_t>(n_ues), std::vector<double>(static_cast<std::size_t>(n_sats), 0.0));
                std::vector<std::vector<bool>> has_prev(static_cast<std::size_t>(n_ues), std::vector<bool>(static_cast<std::size_t>(n_sats), false));
                std::vector<std::vector<double>> prev_d(static_cast<std::size_t>(n_ues), std::vector<double>(static_cast<std::size_t>(n_sats), 0.0));
                std::vector<std::vector<double>> prev_f(static_cast<std::size_t>(n_ues), std::vector<double>(static_cast<std::size_t>(n_sats), 0.0));
                const std::size_t rms_sym_len = std::max<std::size_t>(64, samples_per_ms / 14);
                std::vector<ntn::ActiveSymbolRmsTracker> rms_dl;
                rms_dl.reserve(static_cast<std::size_t>(n_ues));
                for (int u = 0; u < n_ues; ++u) {
                    rms_dl.emplace_back(rms_sym_len);
                }

                for (int u = 0; u < n_ues; ++u) {
                    const auto ui = static_cast<std::size_t>(u);
                    cpu_dsps[ui].resize(static_cast<std::size_t>(rf_count));
                    gpu_dsps[ui].resize(static_cast<std::size_t>(rf_count));
                    faders[ui].reserve(static_cast<std::size_t>(rf_count));
                    ch_states[ui].reserve(static_cast<std::size_t>(rf_count));
                    for (int r = 0; r < rf_count; ++r) {
                        const int s = rf_sat_0idx[static_cast<std::size_t>(r)];
                        const std::string tag = (n_ues > 1)
                            ? ("DL-UE" + std::to_string(u + 1) + "-SAT" + std::to_string(s + 1))
                            : ("DL-SAT" + std::to_string(s + 1));
                        auto [c, g] = init_dsp(tag);
                        const std::uint32_t seed = cfg.link_budget.channel_seed ^ (0x10102020u
                                                 + static_cast<std::uint32_t>(s) * 0x20202020u
                                                 + static_cast<std::uint32_t>(u) * 0x01010303u);
                        if (g) g->set_rng_seed(seed);
                        else c->set_rng_seed(seed);
                        cpu_dsps[ui][static_cast<std::size_t>(r)] = std::move(c);
                        gpu_dsps[ui][static_cast<std::size_t>(r)] = std::move(g);
                        faders[ui].emplace_back(seed ^ 0x101u);
                        ch_states[ui].emplace_back(seed ^ 0xA3C5u, 0.0, 2.0,
                                                   cfg.link_budget.sf_clamp_db, cfg.link_budget.los_warmup_s);
                    }
                }

                const bool tdl_on = (cfg.link_budget.tdl_profile != ntn::TdlProfile::None);

                std::vector<void*> req_socks(static_cast<std::size_t>(rf_count), nullptr);
                std::vector<void*> rep_ues(static_cast<std::size_t>(n_ues), nullptr);
                const int linger = 0;
                const int hwm = 4;
                std::string ue_eps_str;
                for (int u = 0; u < n_ues; ++u) {
                    const auto ui = static_cast<std::size_t>(u);
                    rep_ues[ui] = zmq_socket(zmq_ctx, ZMQ_REP);
                    if (!rep_ues[ui]) {
                        throw std::runtime_error("Failed to create ZMQ_REP socket in MULTI-DL");
                    }
                    zmq_setsockopt(rep_ues[ui], ZMQ_LINGER, &linger, sizeof(linger));
                    zmq_setsockopt(rep_ues[ui], ZMQ_SNDHWM, &hwm, sizeof(hwm));
                    if (zmq_bind(rep_ues[ui], ue_dl_eps[ui].c_str()) != 0) {
                        throw std::runtime_error("zmq_bind(" + ue_dl_eps[ui] + ") failed: " + zmq_strerror(errno));
                    }
                    if (u > 0) ue_eps_str += ", ";
                    ue_eps_str += ue_dl_eps[ui];
                }
                std::string ready_eps;
                for (int r = 0; r < rf_count; ++r) {
                    const auto ri = static_cast<std::size_t>(r);
                    const auto si = static_cast<std::size_t>(rf_sat_0idx[ri]);
                    req_socks[ri] = zmq_socket(zmq_ctx, ZMQ_REQ);
                    if (!req_socks[ri]) {
                        throw std::runtime_error("Failed to create ZMQ_REQ socket in MULTI-DL");
                    }
                    zmq_setsockopt(req_socks[ri], ZMQ_LINGER, &linger, sizeof(linger));
                    zmq_setsockopt(req_socks[ri], ZMQ_RCVHWM, &hwm, sizeof(hwm));
                    if (zmq_connect(req_socks[ri], dl_eps_all[si].c_str()) != 0) {
                        throw std::runtime_error("zmq_connect(" + dl_eps_all[si] + ") failed: " + zmq_strerror(errno));
                    }
                    if (r > 0) ready_eps += " + ";
                    ready_eps += dl_eps_all[si];
                }
                log_line("[MULTI-DL] Ready (" + std::to_string(rf_count) + "/" + std::to_string(n_sats) +
                         " RF sats x " + std::to_string(n_ues) + " UEs): (" + ready_eps + ") -> (" + ue_eps_str + ") (sum_w<=1.0)");

                const std::size_t kDlCap = samples_per_ms * 32; // 32 ms por satélite (escala p/ 10/20 MHz)
                const std::size_t kMaxMixBlock = std::min<std::size_t>(samples_per_ms * 16, max_ocl_block);
                std::vector<Cf32RingQueue> dl_qs;
                dl_qs.reserve(static_cast<std::size_t>(rf_count));
                std::vector<std::vector<ntn::Cf32>> raw_sat_bufs(static_cast<std::size_t>(rf_count));
                // Buffers de saída isolados em 2D [ue][rf] para dispatch OpenCL/CPU 100% paralelo.
                std::vector<std::vector<std::vector<ntn::Cf32>>> ue_sat_out(
                    static_cast<std::size_t>(n_ues),
                    std::vector<std::vector<ntn::Cf32>>(
                        static_cast<std::size_t>(rf_count),
                        std::vector<ntn::Cf32>(kMaxMixBlock)));
                std::vector<std::vector<ntn::Cf32>> mixed_ues(static_cast<std::size_t>(n_ues));
                std::vector<bool> req_inflight(static_cast<std::size_t>(rf_count), false);
                for (int r = 0; r < rf_count; ++r) {
                    dl_qs.emplace_back(kDlCap);
                    raw_sat_bufs[static_cast<std::size_t>(r)].resize(kMaxMixBlock);
                }
                for (int u = 0; u < n_ues; ++u) {
                    mixed_ues[static_cast<std::size_t>(u)].resize(kMaxMixBlock);
                }
                bool any_cpu_dl = false;
                for (int u = 0; u < n_ues && !any_cpu_dl; ++u) {
                    for (int r = 0; r < rf_count; ++r) {
                        if (!gpu_dsps[static_cast<std::size_t>(u)][static_cast<std::size_t>(r)]) {
                            any_cpu_dl = true;
                            break;
                        }
                    }
                }
                ParallelTaskPool dl_cpu_pool(any_cpu_dl ? n_ues : 1);
                std::vector<ntn::Cf32> tmp_rx;
                std::vector<const ntn::Cf32*> mix_ptrs(static_cast<std::size_t>(n_sats), nullptr);
                bool logged_first_ue = false;
                bool logged_first_mix = false;

                std::uint64_t last_seq = UINT64_MAX;
                const double max_d_double = std::llround(cfg.max_delay_ms * 1e-3 * cfg.srate_hz);
                const double ta_margin_samples = cfg.ta_margin_us * 1e-6 * cfg.srate_hz;
                std::vector<std::vector<float>> weights(static_cast<std::size_t>(n_ues), std::vector<float>(static_cast<std::size_t>(n_sats), 0.0f));
                bool pace_started = false;
                Clock::time_point pace_origin{};
                bool ho_started = false;
                std::vector<bool> ho_triggered(static_cast<std::size_t>(n_ues), false);
                std::vector<int> ho_stage(static_cast<std::size_t>(n_ues), 0);
                std::vector<Clock::time_point> ho_origin(static_cast<std::size_t>(n_ues));
                std::uint64_t paced_samples = 0;

                auto store_weights_ue = [&](int u, const std::vector<float>& wv) {
                    for (int s = 0; s < n_sats && s < kMaxConstellationSats; ++s) {
                        (*shared_weights)[static_cast<std::size_t>(u)][static_cast<std::size_t>(s)].store(
                            wv[static_cast<std::size_t>(s)], std::memory_order_relaxed);
                    }
                };

                for (int u = 0; u < n_ues; ++u) {
                    const auto ui = static_cast<std::size_t>(u);
                    weights[ui][static_cast<std::size_t>(rf_sat_0idx[0])] = 1.0f;
                    ho_triggered[ui] = ue_ho_trig_files[ui].empty();
                    if (cfg.ho_gain_profile) {
                        if (n_sats >= 3) {
                            weights[ui] = ntn::compute_nsat_ho_weights(n_sats, ho_chain_0idx, 0, 0.0, cfg.ho_ramp_s);
                        } else {
                            const auto dw = ntn::compute_ho_profile_weights(0.0, cfg.ho_hold_s, cfg.ho_ramp_s);
                            weights[ui] = {dw.w1, dw.w2};
                        }
                    }
                    store_weights_ue(u, weights[ui]);
                }

                if (cfg.ho_gain_profile) {
                    if (n_sats >= 3) {
                        std::string ch_str;
                        for (std::size_t k = 0; k < ho_chain_0idx.size(); ++k) {
                            if (k > 0) ch_str += "->";
                            ch_str += std::to_string(ho_chain_0idx[k] + 1);
                        }
                        log_line("[MULTI-DL] " + std::to_string(n_sats) + "-sat x " + std::to_string(n_ues) +
                                 "-UE HO gain profile enabled (chain=" + ch_str +
                                 ", triggers=" + std::to_string(ue_ho_trig_files[0].size()) +
                                 ", ramp=" + std::to_string(cfg.ho_ramp_s) + "s)");
                    } else if (!ue_ho_trig_files[0].empty()) {
                        log_line("[MULTI-DL] HO gain profile enabled (trigger_file=" + ue_ho_trig_files[0][0] +
                                 ", ramp=" + std::to_string(cfg.ho_ramp_s) + "s, 0.85,0.15 -> 0.15,0.85)");
                    } else {
                        log_line("[MULTI-DL] HO gain profile enabled: hold=" + std::to_string(cfg.ho_hold_s) +
                                 "s ramp=" + std::to_string(cfg.ho_ramp_s) + "s (0.85,0.15 -> 0.15,0.85)");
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

                std::vector<zmq_pollitem_t> poll_items(static_cast<std::size_t>(rf_count));
                std::vector<int> item_sat(static_cast<std::size_t>(rf_count));
                std::vector<zmq_pollitem_t> ue_poll_items(static_cast<std::size_t>(n_ues));
                std::vector<int> ue_poll_idx(static_cast<std::size_t>(n_ues));
                std::vector<bool> ue_req_got(static_cast<std::size_t>(n_ues), false);

                std::uint64_t dl_block_idx = 0;
                while (g_running.load(std::memory_order_relaxed)) {
                    // 1) Prefetch sobreposto: puxa bloco alinhado dos gNBs enquanto os UEs processam o bloco anterior.
                    bool ok = true;
                    auto any_empty = [&]() {
                        for (int r = 0; r < rf_count; ++r) {
                            if (dl_qs[static_cast<std::size_t>(r)].size() == 0) return true;
                        }
                        return false;
                    };
                    while (g_running.load(std::memory_order_relaxed) && any_empty()) {
                        unsigned char dummy = 0;
                        for (int r = 0; r < rf_count; ++r) {
                            const auto ri = static_cast<std::size_t>(r);
                            if (!req_inflight[ri] && dl_qs[ri].size() == 0) {
                                if (zmq_send(req_socks[ri], &dummy, 1, 0) < 0) { ok = false; break; }
                                req_inflight[ri] = true;
                            }
                        }
                        if (!ok) break;
                        int nitems = 0;
                        for (int r = 0; r < rf_count; ++r) {
                            const auto ri = static_cast<std::size_t>(r);
                            if (req_inflight[ri]) {
                                item_sat[static_cast<std::size_t>(nitems)] = r;
                                poll_items[static_cast<std::size_t>(nitems)] = {req_socks[ri], 0, ZMQ_POLLIN, 0};
                                ++nitems;
                            }
                        }
                        if (nitems == 0) break;
                        const int prc = zmq_poll(poll_items.data(), nitems, 50);
                        if (prc < 0) { if (errno == EINTR) continue; ok = false; break; }
                        if (prc == 0) continue;
                        for (int i = 0; i < nitems; ++i) {
                            if (poll_items[static_cast<std::size_t>(i)].revents & ZMQ_POLLIN) {
                                const int r = item_sat[static_cast<std::size_t>(i)];
                                const auto ri = static_cast<std::size_t>(r);
                                bool infl = req_inflight[ri];
                                if (!recv_ready(req_socks[ri], dl_qs[ri], infl)) { ok = false; break; }
                                req_inflight[ri] = infl;
                            }
                        }
                    }
                    if (!ok || !g_running.load(std::memory_order_relaxed)) break;

                    const auto t0 = Clock::now();
                    std::size_t n = kMaxMixBlock;
                    for (int r = 0; r < rf_count; ++r) n = std::min(n, dl_qs[static_cast<std::size_t>(r)].size());
                    if (!logged_first_mix && n > 0) {
                        std::string qinfo;
                        for (int r = 0; r < rf_count; ++r) {
                            if (r > 0) qinfo += ", ";
                            qinfo += "q" + std::to_string(rf_sat_0idx[static_cast<std::size_t>(r)] + 1) + "=" +
                                     std::to_string(dl_qs[static_cast<std::size_t>(r)].size());
                        }
                        log_line("[MULTI-DL] First aligned blocks received: n=" + std::to_string(n) + " (" + qinfo + ")");
                        logged_first_mix = true;
                    }

                    if (tel_ptr) {
                        const auto tel = tel_ptr->latest();
                        if (tel.valid && tel.seq != last_seq) {
                            const auto nominal_ramp = static_cast<std::size_t>(cfg.srate_hz * 0.1);
                            auto apply_sat_ue = [&](int u, int s, bool present, bool visible, double elev, double range,
                                                    double delay_us, double dop_hz) {
                                if (!present || s >= n_sats) return;
                                const auto ui = static_cast<std::size_t>(u);
                                const auto si = static_cast<std::size_t>(s);
                                (*shared_vis)[ui][si].store(visible, std::memory_order_relaxed);
                                const float w_cur = (*shared_weights)[ui][si].load(std::memory_order_relaxed);
                                dops_hz[ui][si] = dop_hz;
                                elevs_deg[ui][si] = elev;
                                float g = 1.0f;
                                if (cfg.link_budget.enabled && visible) {
                                    const int r_cs = sat_to_rf[si];
                                    if (cfg.link_budget.apply_shadow_fading && r_cs >= 0) {
                                        const auto ri_cs = static_cast<std::size_t>(r_cs);
                                        ch_states[ui][ri_cs].step(0.1, elev, cfg.link_budget.ntn_profile, cfg.link_budget.los_mode);
                                        evals[ui][si] = ntn::evaluate_ntn_link_budget(
                                            elev, range, cfg.link_budget,
                                            ch_states[ui][ri_cs].los_state(), ch_states[ui][ri_cs].shadow_fading_db());
                                    } else {
                                        evals[ui][si] = ntn::evaluate_ntn_link_budget(elev, range, cfg.link_budget);
                                    }
                                    g = evals[ui][si].gain_linear;
                                    (*shared_snr)[ui][si].store(evals[ui][si].snr_eff_db, std::memory_order_relaxed);
                                }
                                const int r = sat_to_rf[si];
                                if (r < 0) return;
                                const auto ri = static_cast<std::size_t>(r);
                                const double raw_d = delay_us * 1e-6 * cfg.srate_hz;
                                const auto ext = ntn::compute_zero_lag_target(
                                    raw_d, dop_hz, has_prev[ui][si], prev_d[ui][si], prev_f[ui][si],
                                    max_d_double, ta_margin_samples, nominal_ramp);
                                has_prev[ui][si] = true;
                                prev_d[ui][si] = raw_d;
                                prev_f[ui][si] = dop_hz;
                                // Enquanto o satélite estiver mudo (w<=1e-6) ou fora de visada, dá snap imediato.
                                const std::size_t ramp_s = (!visible || w_cur <= 1e-6f) ? 0u : ext.ramp_samples;
                                ntn::LeoChannelParams p{ext.delay_samples, ext.doppler_hz, g, 0.0f};
                                if (gpu_dsps[ui][ri]) gpu_dsps[ui][ri]->set_target_params(p, ramp_s);
                                else cpu_dsps[ui][ri]->set_target_params(p, ramp_s);
                            };

                            for (int u = 0; u < n_ues; ++u) {
                                const auto ui = static_cast<std::size_t>(u);
                                if (!tel.ues.empty() || !tel.sats.empty()) {
                                    std::vector<ntn::SatTelemetry> w_sats;
                                    w_sats.reserve(static_cast<std::size_t>(n_sats));
                                    for (int s = 0; s < n_sats; ++s) {
                                        const ntn::SatTelemetry* st = find_sat_for_ue(tel, u, s + 1);
                                        if (st) {
                                            apply_sat_ue(u, s, true, st->visible, st->elev_deg, st->range_km * 1000.0,
                                                         st->delay_us, st->doppler_dl_hz);
                                            w_sats.push_back(*st);
                                        }
                                    }
                                    if (!cfg.ho_gain_profile && !w_sats.empty()) {
                                        auto w_auto = ntn::compute_safe_nsat_dl_weights(w_sats, 10.0);
                                        w_auto.resize(static_cast<std::size_t>(n_sats), 0.0f);
                                        weights[ui] = std::move(w_auto);
                                        store_weights_ue(u, weights[ui]);
                                    }
                                } else {
                                    apply_sat_ue(u, 0, true, tel.elevation_deg >= 10.0, tel.elevation_deg, tel.slant_range_m,
                                                 tel.one_way_delay_us, tel.doppler_dl_hz);
                                    apply_sat_ue(u, 1, tel.has_sat2, tel.sat2_elevation_deg >= 10.0, tel.sat2_elevation_deg,
                                                 tel.sat2_slant_range_m, tel.sat2_one_way_delay_us, tel.sat2_doppler_dl_hz);
                                    if (n_sats >= 3) {
                                        apply_sat_ue(u, 2, tel.has_sat3, tel.sat3_elevation_deg >= 10.0, tel.sat3_elevation_deg,
                                                     tel.sat3_slant_range_m, tel.sat3_one_way_delay_us, tel.sat3_doppler_dl_hz);
                                    }
                                    if (!cfg.ho_gain_profile) {
                                        if (n_sats == 3 && tel.has_sat2 && tel.has_sat3) {
                                            const auto tw = ntn::compute_safe_tri_dl_weights(
                                                tel.elevation_deg, tel.fspl_dl_db,
                                                tel.sat2_elevation_deg, tel.sat2_fspl_dl_db,
                                                tel.sat3_elevation_deg, tel.sat3_fspl_dl_db);
                                            weights[ui] = {tw.w1, tw.w2, tw.w3};
                                        } else if (tel.has_sat2) {
                                            const auto dw = ntn::compute_safe_dl_weights(
                                                tel.elevation_deg, tel.fspl_dl_db,
                                                tel.sat2_elevation_deg, tel.sat2_fspl_dl_db);
                                            weights[ui].assign(static_cast<std::size_t>(n_sats), 0.0f);
                                            weights[ui][0] = dw.w1;
                                            weights[ui][1] = dw.w2;
                                        }
                                        store_weights_ue(u, weights[ui]);
                                    }
                                }
                            }
                            last_seq = tel.seq;
                        }
                    }

                    if (cfg.ho_gain_profile && ho_started) {
                        const auto now_ho = Clock::now();
                        // Checa arquivos trigger a cada bloco DL (~1 ms) apenas para UEs com estágio pendente.
                        for (int u = 0; u < n_ues; ++u) {
                            const auto ui = static_cast<std::size_t>(u);
                            const auto& u_trigs = ue_ho_trig_files[ui];
                            if (n_sats >= 3) {
                                const std::size_t trig_idx = static_cast<std::size_t>(ho_stage[ui]);
                                if (trig_idx < u_trigs.size() &&
                                    (ho_stage[ui] == 0 || std::chrono::duration<double>(now_ho - ho_origin[ui]).count() >= cfg.ho_ramp_s) &&
                                    !u_trigs[trig_idx].empty() &&
                                    ::access(u_trigs[trig_idx].c_str(), F_OK) == 0) {
                                    ho_stage[ui] += 1;
                                    ho_origin[ui] = now_ho;
                                    const std::string utag = (n_ues > 1) ? (" UE" + std::to_string(u + 1)) : "";
                                    log_line("[MULTI-DL]" + utag + " HO #" + std::to_string(ho_stage[ui]) +
                                             " trigger detected (" + u_trigs[trig_idx] + ") — ramping over " +
                                             std::to_string(cfg.ho_ramp_s) + "s");
                                }
                                const double elapsed_s = std::chrono::duration<double>(now_ho - ho_origin[ui]).count();
                                weights[ui] = ntn::compute_nsat_ho_weights(n_sats, ho_chain_0idx, ho_stage[ui], elapsed_s, cfg.ho_ramp_s);
                            } else {
                                if (!ho_triggered[ui]) {
                                    if (!u_trigs.empty() && ::access(u_trigs[0].c_str(), F_OK) == 0) {
                                        ho_triggered[ui] = true;
                                        ho_origin[ui] = now_ho;
                                        const std::string utag = (n_ues > 1) ? (" UE" + std::to_string(u + 1)) : "";
                                        log_line("[MULTI-DL]" + utag + " HO trigger file detected — ramping w=(0.85,0.15) -> (0.15,0.85) over " +
                                                 std::to_string(cfg.ho_ramp_s) + "s");
                                    }
                                    const auto dw = ntn::compute_ho_profile_weights(0.0, 1.0, cfg.ho_ramp_s);
                                    weights[ui] = {dw.w1, dw.w2};
                                } else {
                                    const double hold = u_trigs.empty() ? cfg.ho_hold_s : 0.0;
                                    const double elapsed_s = std::chrono::duration<double>(now_ho - ho_origin[ui]).count();
                                    const auto dw = ntn::compute_ho_profile_weights(elapsed_s, hold, cfg.ho_ramp_s);
                                    weights[ui] = {dw.w1, dw.w2};
                                }
                            }
                            store_weights_ue(u, weights[ui]);
                        }
                    }

                    if (n > 0) {
                        auto is_active_rf = [&](int u, int r) -> bool {
                            const auto ui = static_cast<std::size_t>(u);
                            const auto si = static_cast<std::size_t>(rf_sat_0idx[static_cast<std::size_t>(r)]);
                            if (weights[ui][si] <= 1e-6f) return false;
                            if (n_sats >= 3) return (*shared_vis)[ui][si].load(std::memory_order_relaxed);
                            return true;
                        };

                        for (int r = 0; r < rf_count; ++r) {
                            bool any_ue_active = false;
                            for (int u = 0; u < n_ues; ++u) {
                                if (is_active_rf(u, r)) { any_ue_active = true; break; }
                            }
                            if (any_ue_active) {
                                dl_qs[static_cast<std::size_t>(r)].pop(raw_sat_bufs[static_cast<std::size_t>(r)].data(), n);
                            } else {
                                dl_qs[static_cast<std::size_t>(r)].discard(n);
                            }
                        }

                        // Prefetch imediato: sobrepõe geração do próximo subquadro nos gNBs com OpenCL DSP e UEs.
                        if (g_running.load(std::memory_order_relaxed)) {
                            unsigned char dummy = 0;
                            for (int r = 0; r < rf_count; ++r) {
                                const auto ri = static_cast<std::size_t>(r);
                                if (!req_inflight[ri] && dl_qs[ri].size() == 0) {
                                    if (zmq_send(req_socks[ri], &dummy, 1, 0) < 0) { ok = false; break; }
                                    req_inflight[ri] = true;
                                }
                            }
                            if (!ok) break;
                        }

                        const double dt_s = static_cast<double>(n) / cfg.srate_hz;
                        const bool update_rms = (dl_block_idx < 20 || (dl_block_idx % 10 == 0));

                        // Atualiza parâmetros rápidos (RMS/AWGN/TDL-D) apenas para pares ativos.
                        for (int u = 0; u < n_ues; ++u) {
                            const auto ui = static_cast<std::size_t>(u);
                            if (cfg.link_budget.enabled || tdl_on) {
                                float sigma_per_sat = 0.0f;
                                if (cfg.link_budget.enabled) {
                                    float w_sq_sum = 0.0f;
                                    for (int r = 0; r < rf_count; ++r) {
                                        const auto ri = static_cast<std::size_t>(r);
                                        const auto si = static_cast<std::size_t>(rf_sat_0idx[ri]);
                                        if (is_active_rf(u, r)) {
                                            if (update_rms) {
                                                rms_dl[ui].update(raw_sat_bufs[ri].data(), n);
                                            }
                                            w_sq_sum += weights[ui][si] * weights[ui][si];
                                        }
                                    }
                                    const float sigma_rx = rms_dl[ui].zenith_noise_std(
                                        cfg.link_budget.snr_zenith_db,
                                        dl_occ_factor_for_bw(cfg.link_budget.bandwidth_mhz));
                                    const float w_norm = std::max(std::sqrt(w_sq_sum), 0.15f);
                                    sigma_per_sat = (0.85f * sigma_rx) / w_norm;
                                }
                                for (int r = 0; r < rf_count; ++r) {
                                    if (!is_active_rf(u, r)) continue;
                                    const auto ri = static_cast<std::size_t>(r);
                                    const auto si = static_cast<std::size_t>(rf_sat_0idx[ri]);
                                    std::array<int, 4> delays = ntn::NtnTdlDFader::kDefaultDelays;
                                    std::array<ntn::Cf32, 4> taps = {{{1.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}}};
                                    const ntn::TdlProfile active_tdl = cfg.link_budget.apply_shadow_fading
                                        ? evals[ui][si].tdl_active
                                        : cfg.link_budget.tdl_profile;
                                    const bool active_tdl_on = (active_tdl != ntn::TdlProfile::None);
                                    if (active_tdl_on) {
                                        const auto tr = ntn::evaluate_tr38811_sband(elevs_deg[ui][si], cfg.link_budget.ntn_profile);
                                        const double ds_ns = cfg.link_budget.apply_shadow_fading
                                            ? ((evals[ui][si].los_state == ntn::LosState::Los) ? tr.ds_los_ns : tr.ds_nlos_ns)
                                            : 0.0;
                                        taps = faders[ui][ri].step_profile(dt_s, active_tdl, evals[ui][si].k_factor_db,
                                                                           dops_hz[ui][si], cfg.srate_hz, ds_ns, delays);
                                    }
                                    if (gpu_dsps[ui][ri]) gpu_dsps[ui][ri]->update_fast_params(sigma_per_sat * evals[ui][si].noise_scale, active_tdl_on, taps, delays);
                                    else cpu_dsps[ui][ri]->update_fast_params(sigma_per_sat * evals[ui][si].noise_scale, active_tdl_on, taps, delays);
                                }
                            }
                        }

                        // Fase 1 (OpenCL): enfileira TODOS os canais ativos em paralelo nas suas command queues
                        // isoladas (skip analítico O(1) para pares com w <= 1e-6f).
                        for (int u = 0; u < n_ues; ++u) {
                            const auto ui = static_cast<std::size_t>(u);
                            for (int r = 0; r < rf_count; ++r) {
                                const auto ri = static_cast<std::size_t>(r);
                                if (!gpu_dsps[ui][ri]) continue;
                                if (is_active_rf(u, r)) {
                                    gpu_dsps[ui][ri]->enqueue_process(
                                        raw_sat_bufs[ri].data(), ue_sat_out[ui][ri].data(), n);
                                } else {
                                    gpu_dsps[ui][ri]->advance_phase_only(n);
                                }
                            }
                        }

                        // Execução paralela CPU (apenas para canais sem OpenCL) sobreposta ao trabalho da GPU.
                        if (any_cpu_dl) {
                            dl_cpu_pool.run(n_ues, [&](int u) {
                                const auto ui = static_cast<std::size_t>(u);
                                for (int r = 0; r < rf_count; ++r) {
                                    const auto ri = static_cast<std::size_t>(r);
                                    if (!cpu_dsps[ui][ri]) continue;
                                    if (is_active_rf(u, r)) {
                                        cpu_dsps[ui][ri]->process(
                                            raw_sat_bufs[ri].data(), ue_sat_out[ui][ri].data(), n);
                                    } else {
                                        cpu_dsps[ui][ri]->advance_phase_only(n);
                                    }
                                }
                            });
                        }

                        // Fase 2 (OpenCL): aguarda conclusão apenas dos canais ativos enfileirados.
                        for (int u = 0; u < n_ues; ++u) {
                            const auto ui = static_cast<std::size_t>(u);
                            for (int r = 0; r < rf_count; ++r) {
                                const auto ri = static_cast<std::size_t>(r);
                                if (gpu_dsps[ui][ri] && is_active_rf(u, r)) {
                                    gpu_dsps[ui][ri]->wait_process();
                                }
                            }
                        }

                        // Mixa saída DL isolada por UE respeitando sum_s w[u][s] <= 1.0.
                        for (int u = 0; u < n_ues; ++u) {
                            const auto ui = static_cast<std::size_t>(u);
                            int active_cnt = 0;
                            int only_r = -1;
                            std::fill(mix_ptrs.begin(), mix_ptrs.end(), nullptr);
                            for (int r = 0; r < rf_count; ++r) {
                                const auto ri = static_cast<std::size_t>(r);
                                const auto si = static_cast<std::size_t>(rf_sat_0idx[ri]);
                                if (is_active_rf(u, r)) {
                                    mix_ptrs[si] = ue_sat_out[ui][ri].data();
                                    ++active_cnt;
                                    only_r = r;
                                }
                            }
                            if (active_cnt == 0) {
                                std::fill_n(mixed_ues[ui].begin(), n, ntn::Cf32{0.0f, 0.0f});
                            } else if (active_cnt == 1) {
                                const auto ri = static_cast<std::size_t>(only_r);
                                const auto si = static_cast<std::size_t>(rf_sat_0idx[ri]);
                                const float w = weights[ui][si];
                                if (std::fabs(w - 1.0f) <= 1e-6f) {
                                    std::memcpy(mixed_ues[ui].data(), ue_sat_out[ui][ri].data(), n * sizeof(ntn::Cf32));
                                } else {
                                    const ntn::Cf32* src = ue_sat_out[ui][ri].data();
                                    ntn::Cf32* dst = mixed_ues[ui].data();
                                    for (std::size_t i = 0; i < n; ++i) {
                                        dst[i] = src[i] * w;
                                    }
                                }
                            } else if (rf_count == n_sats && n_sats == 2 &&
                                       weights[ui][0] > 1e-6f && weights[ui][1] > 1e-6f) {
                                ntn::mix_dual_sat_dl(ue_sat_out[ui][0].data(), ue_sat_out[ui][1].data(),
                                                     mixed_ues[ui].data(), n, {weights[ui][0], weights[ui][1]});
                            } else if (rf_count == n_sats && n_sats == 3 &&
                                       weights[ui][0] > 1e-6f && weights[ui][1] > 1e-6f && weights[ui][2] > 1e-6f) {
                                ntn::mix_tri_sat_dl(ue_sat_out[ui][0].data(), ue_sat_out[ui][1].data(), ue_sat_out[ui][2].data(),
                                                    mixed_ues[ui].data(), n, {weights[ui][0], weights[ui][1], weights[ui][2]});
                            } else {
                                ntn::mix_nsat_dl(mix_ptrs, weights[ui], mixed_ues[ui].data(), n);
                            }
                        }
                        ++dl_block_idx;
                    }

                    const auto dsp_us = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count());

                    // 4) Entrega imediata (zero head-of-line blocking): responde cada UE assim que seu REQ chega.
                    std::fill(ue_req_got.begin(), ue_req_got.end(), false);
                    bool ue_ok = true;
                    while (g_running.load(std::memory_order_relaxed)) {
                        int pending = 0;
                        for (int u = 0; u < n_ues; ++u) {
                            const auto ui = static_cast<std::size_t>(u);
                            if (!ue_req_got[ui]) {
                                ue_poll_idx[static_cast<std::size_t>(pending)] = u;
                                ue_poll_items[static_cast<std::size_t>(pending)] = {rep_ues[ui], 0, ZMQ_POLLIN, 0};
                                ++pending;
                            }
                        }
                        if (pending == 0) break;
                        const int rc = zmq_poll(ue_poll_items.data(), pending, 50);
                        if (rc == 0) continue;
                        if (rc < 0) {
                            if (errno == EINTR) continue;
                            ue_ok = false;
                            break;
                        }
                        for (int i = 0; i < pending; ++i) {
                            if (ue_poll_items[static_cast<std::size_t>(i)].revents & ZMQ_POLLIN) {
                                const auto ui = static_cast<std::size_t>(ue_poll_idx[static_cast<std::size_t>(i)]);
                                zmq_msg_t req_msg; zmq_msg_init(&req_msg);
                                if (zmq_msg_recv(&req_msg, rep_ues[ui], 0) < 0) {
                                    zmq_msg_close(&req_msg);
                                    ue_ok = false;
                                    break;
                                }
                                zmq_msg_close(&req_msg);

                                zmq_msg_t out_msg;
                                if (zmq_msg_init_size(&out_msg, n * sizeof(ntn::Cf32)) != 0) {
                                    ue_ok = false;
                                    break;
                                }
                                if (n > 0) std::memcpy(zmq_msg_data(&out_msg), mixed_ues[ui].data(), n * sizeof(ntn::Cf32));
                                if (zmq_msg_send(&out_msg, rep_ues[ui], 0) < 0) {
                                    zmq_msg_close(&out_msg);
                                    ue_ok = false;
                                    break;
                                }
                                zmq_msg_close(&out_msg);
                                ue_req_got[ui] = true;
                            }
                        }
                        if (!ue_ok) break;
                    }
                    if (!ue_ok || !g_running.load(std::memory_order_relaxed)) break;

                    const bool first_delivery = !logged_first_ue;
                    if (first_delivery) {
                        log_line("[MULTI-DL] First synchronized block delivered to all " + std::to_string(n_ues) + " UE(s)");
                        logged_first_ue = true;
                        const auto origin_now = Clock::now();
                        pace_origin = origin_now;
                        pace_started = true;
                        for (int u = 0; u < n_ues; ++u) ho_origin[static_cast<std::size_t>(u)] = origin_now;
                        ho_started = true;
                    }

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
                    if (!first_delivery) {
                        dl_stats.total_loop_us.fetch_add(dsp_us, std::memory_order_relaxed);
                        update_max(dl_stats.max_loop_us, dsp_us);
                    }
                    std::size_t slip = 0;
                    for (int u = 0; u < n_ues; ++u) {
                        const auto ui = static_cast<std::size_t>(u);
                        for (int r = 0; r < rf_count; ++r) {
                            const auto ri = static_cast<std::size_t>(r);
                            slip += gpu_dsps[ui][ri] ? gpu_dsps[ui][ri]->sample_slip() : cpu_dsps[ui][ri]->sample_slip();
                        }
                    }
                    dl_stats.slip.store(slip, std::memory_order_relaxed);
                }

                for (auto* sock : req_socks) zmq_close(sock);
                for (auto* sock : rep_ues) zmq_close(sock);
            } catch (const std::exception& e) {
                log_line(std::string("[MULTI-DL] Fatal error: ") + e.what());
                g_running.store(false, std::memory_order_relaxed);
                ul_cv->notify_all();
            }
        };

        // UL deadlock-free e sem overflow pré-attach (superposição de M UEs por satélite RF):
        auto run_multi_ul_sat = [zmq_ctx, &cfg, n_sats, n_ues, samples_per_ms, max_ocl_block,
                                 tel_ptr = telemetry.get(), &ul_stats,
                                 shared_weights, shared_vis, ul_mutex, ul_cv, ul_queues](
                                    int sat_idx, int rf_idx, std::string rep_ep) {
            try {
                using Clock = std::chrono::steady_clock;
                const auto init_d = static_cast<std::size_t>(std::llround(cfg.delay_ms * 1e-3 * cfg.srate_hz));
                const auto max_d = static_cast<std::size_t>(std::llround(cfg.max_delay_ms * 1e-3 * cfg.srate_hz));

                std::vector<std::unique_ptr<ntn::DynamicLeoDsp>> cpu_dsps(static_cast<std::size_t>(n_ues));
                std::vector<std::unique_ptr<ntn::OpenCLLeoDsp>> gpu_dsps(static_cast<std::size_t>(n_ues));
                std::vector<ntn::NtnTdlDFader> faders_ul;
                std::vector<ntn::Tr38811ChannelState> ch_states_ul;
                faders_ul.reserve(static_cast<std::size_t>(n_ues));
                ch_states_ul.reserve(static_cast<std::size_t>(n_ues));
                std::vector<ntn::LinkBudgetEval> last_evals(
                    static_cast<std::size_t>(n_ues),
                    ntn::evaluate_ntn_link_budget(90.0, cfg.link_budget.altitude_m, cfg.link_budget));
                std::vector<double> last_elevs_deg(static_cast<std::size_t>(n_ues), 90.0);
                std::vector<double> last_dops_hz(static_cast<std::size_t>(n_ues), 0.0);
                std::vector<bool> has_prev_tel(static_cast<std::size_t>(n_ues), false);
                std::vector<double> prev_delay_s(static_cast<std::size_t>(n_ues), 0.0);
                std::vector<double> prev_dop_hz(static_cast<std::size_t>(n_ues), 0.0);
                std::string ul_backend_tag = "CPU-Farrow";
                bool any_cpu_ul = false;

                for (int u = 0; u < n_ues; ++u) {
                    const auto ui = static_cast<std::size_t>(u);
                    const ntn::LeoChannelParams init_p{static_cast<double>(init_d), 0.0, 1.0f, 0.0f};
                    const std::uint32_t ul_seed = cfg.link_budget.channel_seed ^ (0x50506060u
                                                + static_cast<std::uint32_t>(sat_idx - 1) * 0x20202020u
                                                + static_cast<std::uint32_t>(u) * 0x01010505u);
                    const std::uint32_t fader_seed = ul_seed ^ 0x303u;
                    if (cfg.backend == "opencl" && ntn::OpenCLLeoDsp::is_available()) {
                        try {
                            gpu_dsps[ui] = std::make_unique<ntn::OpenCLLeoDsp>(
                                cfg.srate_hz, max_d, max_ocl_block, init_p, cfg.kernel_path);
                            gpu_dsps[ui]->set_rng_seed(ul_seed);
                            ul_backend_tag = "OpenCL(" + gpu_dsps[ui]->device_name() + ")";
                        } catch (const std::exception& e) {
                            log_line("[MULTI-UL-SAT" + std::to_string(sat_idx) + "] OpenCL fallback -> CPU: " + e.what());
                        }
                    }
                    if (!gpu_dsps[ui]) {
                        cpu_dsps[ui] = std::make_unique<ntn::DynamicLeoDsp>(cfg.srate_hz, max_d, init_p);
                        cpu_dsps[ui]->set_rng_seed(ul_seed);
                        any_cpu_ul = true;
                    }
                    faders_ul.emplace_back(fader_seed);
                    ch_states_ul.emplace_back(ul_seed ^ 0x5C3Au, 0.0, 2.0,
                                              cfg.link_budget.sf_clamp_db, cfg.link_budget.los_warmup_s);
                }
                ParallelTaskPool ul_cpu_pool(any_cpu_ul ? n_ues : 1);
                const std::size_t rms_sym_len_ul = std::max<std::size_t>(64, samples_per_ms / 14);
                ntn::ActiveSymbolRmsTracker rms_ul(rms_sym_len_ul);
                const bool tdl_on = (cfg.link_budget.tdl_profile != ntn::TdlProfile::None);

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

                auto& my_qs = (*ul_queues)[static_cast<std::size_t>(rf_idx)];
                const std::size_t kDefaultBlock = samples_per_ms;
                std::vector<std::vector<ntn::Cf32>> chunks(static_cast<std::size_t>(n_ues),
                                                           std::vector<ntn::Cf32>(kDefaultBlock, ntn::Cf32{0.0f, 0.0f}));
                std::vector<std::vector<ntn::Cf32>> tmp_bufs(static_cast<std::size_t>(n_ues),
                                                             std::vector<ntn::Cf32>(kDefaultBlock, ntn::Cf32{0.0f, 0.0f}));
                std::vector<bool> active_mask(static_cast<std::size_t>(n_ues), false);
                std::vector<ntn::Cf32> sum_buf(kDefaultBlock, ntn::Cf32{0.0f, 0.0f});
                const std::vector<ntn::Cf32> zero_buf(kDefaultBlock, ntn::Cf32{0.0f, 0.0f});
                std::uint64_t last_seq = UINT64_MAX;
                const double max_d_double = static_cast<double>(max_d);
                const double ta_margin_samples = cfg.ta_margin_us * 1e-6 * cfg.srate_hz;
                bool logged_first_ul = false;
                log_line("[MULTI-UL-SAT" + std::to_string(sat_idx) + "] REP bound: " + rep_ep +
                         " (summing " + std::to_string(n_ues) + " UE(s), backend=" + ul_backend_tag + ")");

                std::uint64_t ul_block_idx = 0;
                while (g_running.load(std::memory_order_relaxed)) {
                    zmq_pollitem_t it{rep, 0, ZMQ_POLLIN, 0};
                    int rc = zmq_poll(&it, 1, 50);
                    if (rc <= 0) { if (rc < 0 && errno != EINTR) break; continue; }
                    zmq_msg_t req; zmq_msg_init(&req);
                    int rn = zmq_msg_recv(&req, rep, 0);
                    zmq_msg_close(&req);
                    if (rn < 0) break;

                    const auto si = static_cast<std::size_t>(sat_idx - 1);
                    for (int u = 0; u < n_ues; ++u) {
                        const auto ui = static_cast<std::size_t>(u);
                        const float w_sat = (*shared_weights)[ui][si].load(std::memory_order_relaxed);
                        const bool vis_sat = (*shared_vis)[ui][si].load(std::memory_order_relaxed);
                        active_mask[ui] = (n_sats < 3) ? (w_sat > 1e-6f) : (vis_sat && w_sat > 1e-6f);
                    }

                    const auto t0 = Clock::now();
                    std::size_t got = 0;
                    {
                        std::unique_lock<std::mutex> lk(*ul_mutex);
                        auto any_ue_empty = [&]() {
                            for (int u = 0; u < n_ues; ++u) {
                                if (my_qs[static_cast<std::size_t>(u)]->size() == 0) return true;
                            }
                            return false;
                        };
                        while (g_running.load(std::memory_order_relaxed) && any_ue_empty()) {
                            ul_cv->wait_for(lk, std::chrono::milliseconds(20));
                        }
                        if (!g_running.load(std::memory_order_relaxed)) break;
                        got = kDefaultBlock;
                        for (int u = 0; u < n_ues; ++u) {
                            got = std::min(got, my_qs[static_cast<std::size_t>(u)]->size());
                        }
                        for (int u = 0; u < n_ues; ++u) {
                            const auto ui = static_cast<std::size_t>(u);
                            if (active_mask[ui]) {
                                my_qs[ui]->pop(chunks[ui].data(), got);
                            } else {
                                my_qs[ui]->discard(got);
                            }
                        }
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
                            const auto nominal_ramp = static_cast<std::size_t>(cfg.srate_hz * 0.1);
                            for (int u = 0; u < n_ues; ++u) {
                                const auto ui = static_cast<std::size_t>(u);
                                const float w_sat = (*shared_weights)[ui][si].load(std::memory_order_relaxed);
                                const bool vis_sat = (*shared_vis)[ui][si].load(std::memory_order_relaxed);
                                const bool skip_u = (!vis_sat || w_sat <= 1e-6f);
                                bool present = false;
                                double elev = 90.0, range = cfg.link_budget.altitude_m, delay_us = 0.0, dop_hz = 0.0;
                                const ntn::SatTelemetry* match = find_sat_for_ue(tel, u, sat_idx);
                                if (match) {
                                    present = match->visible;
                                    elev = match->elev_deg;
                                    range = match->range_km * 1000.0;
                                    delay_us = match->delay_us;
                                    dop_hz = match->doppler_ul_hz;
                                } else if (sat_idx == 1) {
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
                                    last_dops_hz[ui] = dop_hz;
                                    last_elevs_deg[ui] = elev;
                                    float g = 1.0f;
                                    if (cfg.link_budget.enabled) {
                                        if (cfg.link_budget.apply_shadow_fading) {
                                            ch_states_ul[ui].step(0.1, elev, cfg.link_budget.ntn_profile, cfg.link_budget.los_mode);
                                            last_evals[ui] = ntn::evaluate_ntn_link_budget(
                                                elev, range, cfg.link_budget,
                                                ch_states_ul[ui].los_state(), ch_states_ul[ui].shadow_fading_db());
                                        } else {
                                            last_evals[ui] = ntn::evaluate_ntn_link_budget(elev, range, cfg.link_budget);
                                        }
                                        g = last_evals[ui].gain_linear;
                                    }
                                    const double raw_d = delay_us * 1e-6 * cfg.srate_hz;
                                    const auto ext = ntn::compute_zero_lag_target(
                                        raw_d, dop_hz, has_prev_tel[ui], prev_delay_s[ui], prev_dop_hz[ui],
                                        max_d_double, ta_margin_samples, nominal_ramp);
                                    has_prev_tel[ui] = true;
                                    prev_delay_s[ui] = raw_d;
                                    prev_dop_hz[ui] = dop_hz;
                                    const std::size_t ramp_s = skip_u ? 0u : ext.ramp_samples;
                                    const ntn::LeoChannelParams p{ext.delay_samples, ext.doppler_hz, g, 0.0f};
                                    if (gpu_dsps[ui]) gpu_dsps[ui]->set_target_params(p, ramp_s);
                                    else cpu_dsps[ui]->set_target_params(p, ramp_s);
                                }
                            }
                            last_seq = tel.seq;
                        }
                    }

                    std::size_t active_ues = 0;
                    int only_active_u = -1;
                    const bool update_rms_ul = (ul_block_idx < 20 || (ul_block_idx % 10 == 0));
                    for (int u = 0; u < n_ues; ++u) {
                        const auto ui = static_cast<std::size_t>(u);
                        const bool is_active = active_mask[ui];
                        if (!is_active) {
                            if (gpu_dsps[ui]) gpu_dsps[ui]->advance_phase_only(got);
                            else cpu_dsps[ui]->advance_phase_only(got);
                            continue;
                        }
                        if (cfg.link_budget.enabled && update_rms_ul) {
                            rms_ul.update(chunks[ui].data(), got);
                        }
                        ++active_ues;
                        only_active_u = u;
                    }
                    ++ul_block_idx;

                    const ntn::Cf32* send_ptr = zero_buf.data();
                    if (active_ues > 0) {
                        const float sigma_ul = cfg.link_budget.enabled
                            ? rms_ul.zenith_noise_std(cfg.link_budget.snr_zenith_db, 0.35)
                            : 0.0f;
                        const double dt_s = static_cast<double>(got) / cfg.srate_hz;
                        bool noise_added = false;
                        for (int u = 0; u < n_ues; ++u) {
                            const auto ui = static_cast<std::size_t>(u);
                            if (!active_mask[ui]) continue;
                            if (cfg.link_budget.enabled || tdl_on) {
                                // Soma AWGN térmico uma única vez no receptor do satélite (evita multiplicar variância por M).
                                const float eff_sigma = noise_added ? 0.0f : (sigma_ul * last_evals[ui].noise_scale);
                                noise_added = true;
                                std::array<int, 4> delays = ntn::NtnTdlDFader::kDefaultDelays;
                                std::array<ntn::Cf32, 4> taps = {{{1.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}}};
                                const ntn::TdlProfile active_tdl = cfg.link_budget.apply_shadow_fading
                                    ? last_evals[ui].tdl_active
                                    : cfg.link_budget.tdl_profile;
                                const bool active_tdl_on = (active_tdl != ntn::TdlProfile::None);
                                if (active_tdl_on) {
                                    const auto tr = ntn::evaluate_tr38811_sband(last_elevs_deg[ui], cfg.link_budget.ntn_profile);
                                    const double ds_ns = cfg.link_budget.apply_shadow_fading
                                        ? ((last_evals[ui].los_state == ntn::LosState::Los) ? tr.ds_los_ns : tr.ds_nlos_ns)
                                        : 0.0;
                                    taps = faders_ul[ui].step_profile(dt_s, active_tdl, last_evals[ui].k_factor_db,
                                                                      last_dops_hz[ui], cfg.srate_hz, ds_ns, delays);
                                }
                                if (gpu_dsps[ui]) gpu_dsps[ui]->update_fast_params(eff_sigma, active_tdl_on, taps, delays);
                                else cpu_dsps[ui]->update_fast_params(eff_sigma, active_tdl_on, taps, delays);
                            }
                        }

                        // Fase 1 (OpenCL): enfileira todos os UEs ativos em paralelo.
                        for (int u = 0; u < n_ues; ++u) {
                            const auto ui = static_cast<std::size_t>(u);
                            if (active_mask[ui] && gpu_dsps[ui]) {
                                gpu_dsps[ui]->enqueue_process(chunks[ui].data(), tmp_bufs[ui].data(), got);
                            }
                        }
                        // Execução paralela CPU (fallback / --backend cpu).
                        if (any_cpu_ul) {
                            ul_cpu_pool.run(n_ues, [&](int u) {
                                const auto ui = static_cast<std::size_t>(u);
                                if (active_mask[ui] && cpu_dsps[ui]) {
                                    cpu_dsps[ui]->process(chunks[ui].data(), tmp_bufs[ui].data(), got);
                                }
                            });
                        }
                        // Fase 2 (OpenCL): aguarda conclusão dos UEs ativos.
                        for (int u = 0; u < n_ues; ++u) {
                            const auto ui = static_cast<std::size_t>(u);
                            if (active_mask[ui] && gpu_dsps[ui]) {
                                gpu_dsps[ui]->wait_process();
                            }
                        }

                        if (active_ues == 1 && only_active_u >= 0) {
                            send_ptr = tmp_bufs[static_cast<std::size_t>(only_active_u)].data();
                        } else {
                            std::fill_n(sum_buf.begin(), got, ntn::Cf32{0.0f, 0.0f});
                            for (int u = 0; u < n_ues; ++u) {
                                const auto ui = static_cast<std::size_t>(u);
                                if (!active_mask[ui]) continue;
                                for (std::size_t i = 0; i < got; ++i) {
                                    sum_buf[i] += tmp_bufs[ui][i];
                                }
                            }
                            send_ptr = sum_buf.data();
                        }
                    }

                    zmq_msg_t out_msg;
                    if (zmq_msg_init_size(&out_msg, got * sizeof(ntn::Cf32)) != 0) break;
                    std::memcpy(zmq_msg_data(&out_msg), send_ptr, got * sizeof(ntn::Cf32));
                    if (zmq_msg_send(&out_msg, rep, 0) < 0) { zmq_msg_close(&out_msg); break; }
                    zmq_msg_close(&out_msg);

                    if (rf_idx == 0) {
                        const auto us = static_cast<std::uint64_t>(
                            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count());
                        ul_stats.samples.fetch_add(got, std::memory_order_relaxed);
                        ul_stats.blocks.fetch_add(1, std::memory_order_relaxed);
                        ul_stats.total_loop_us.fetch_add(us, std::memory_order_relaxed);
                        update_max(ul_stats.max_loop_us, us);
                    }
                    std::size_t slip = 0;
                    for (int u = 0; u < n_ues; ++u) {
                        const auto ui = static_cast<std::size_t>(u);
                        slip += gpu_dsps[ui] ? gpu_dsps[ui]->sample_slip() : cpu_dsps[ui]->sample_slip();
                    }
                    if (slip > 0) {
                        ul_stats.slip.fetch_add(slip, std::memory_order_relaxed);
                    }
                }
                zmq_close(rep);
            } catch (const std::exception& e) {
                log_line("[MULTI-UL-SAT" + std::to_string(sat_idx) + "] Fatal error: " + e.what());
                g_running.store(false, std::memory_order_relaxed);
                ul_cv->notify_all();
            }
        };

        auto run_multi_ul_reader = [zmq_ctx, rf_count, &ul_stats, ul_mutex, ul_cv, ul_queues](int ue_idx, std::string ue_ul_ep) {
            try {
                const auto ui = static_cast<std::size_t>(ue_idx);
                void* req_ue = zmq_socket(zmq_ctx, ZMQ_REQ);
                if (!req_ue) {
                    throw std::runtime_error("Failed to create ZMQ_REQ socket");
                }
                const int linger = 0;
                const int hwm = 4;
                zmq_setsockopt(req_ue, ZMQ_LINGER, &linger, sizeof(linger));
                zmq_setsockopt(req_ue, ZMQ_RCVHWM, &hwm, sizeof(hwm));
                if (zmq_connect(req_ue, ue_ul_ep.c_str()) != 0) {
                    throw std::runtime_error("zmq_connect(" + ue_ul_ep + ") failed: " + zmq_strerror(errno));
                }
                log_line("[MULTI-UL-READER UE" + std::to_string(ue_idx + 1) + "] REQ connected: " + ue_ul_ep);
                auto any_half_full = [&]() {
                    for (int r = 0; r < rf_count; ++r) {
                        auto& q = (*ul_queues)[static_cast<std::size_t>(r)][ui];
                        if (q->size() >= q->capacity() / 2) return true;
                    }
                    return false;
                };
                while (g_running.load(std::memory_order_relaxed)) {
                    {
                        // Backpressure lockstep: só lê mais deste UE quando TODAS as filas RF têm espaço.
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
                            for (int r = 0; r < rf_count; ++r) {
                                const std::size_t pushed = (*ul_queues)[static_cast<std::size_t>(r)][ui]->push(ptr, sc);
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
                log_line("[MULTI-UL-READER UE" + std::to_string(ue_idx + 1) + "] Fatal error: " + e.what());
                g_running.store(false, std::memory_order_relaxed);
                ul_cv->notify_all();
            }
        };

        workers.emplace_back(run_multi_dl);
        for (int u = 0; u < n_ues; ++u) {
            workers.emplace_back(run_multi_ul_reader, u, ue_ul_eps[static_cast<std::size_t>(u)]);
        }
        for (int r = 0; r < rf_count; ++r) {
            const int s = rf_sat_0idx[static_cast<std::size_t>(r)];
            workers.emplace_back(run_multi_ul_sat, s + 1, r, ul_eps_all[static_cast<std::size_t>(s)]);
        }
    } else {
        workers.emplace_back(run_direction, zmq_ctx, "DL", true, cfg.dl_in, cfg.dl_out, std::cref(cfg), telemetry.get(), std::ref(dl_stats), &(*shared_snr)[0][0]);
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
                if (cfg.mode == "multi-leo") {
                    if (cfg.num_ues > 1) {
                        extra += " ues=" + std::to_string(cfg.num_ues);
                        for (int u = 0; u < cfg.num_ues; ++u) {
                            const auto ui = static_cast<std::size_t>(u);
                            std::string wlist = " u" + std::to_string(u + 1) + "_w=(";
                            for (int s = 0; s < cfg.num_sats; ++s) {
                                char wb[16];
                                std::snprintf(wb, sizeof(wb), "%s%.2f", s > 0 ? "," : "",
                                              (*shared_weights)[ui][static_cast<std::size_t>(s)].load(std::memory_order_relaxed));
                                wlist += wb;
                            }
                            wlist += ")";
                            extra += wlist;
                        }
                    } else {
                        std::string wlist = " w=(";
                        for (int s = 0; s < cfg.num_sats; ++s) {
                            char wb[16];
                            std::snprintf(wb, sizeof(wb), "%s%.2f", s > 0 ? "," : "",
                                          (*shared_weights)[0][static_cast<std::size_t>(s)].load(std::memory_order_relaxed));
                            wlist += wb;
                        }
                        wlist += ")";
                        if (cfg.num_sats == 2 && t.has_sat2) {
                            char eb[48];
                            std::snprintf(eb, sizeof(eb), " sat2_elev=%.3f", t.sat2_elevation_deg);
                            extra += eb;
                        } else if (cfg.num_sats == 3 && t.has_sat2 && t.has_sat3) {
                            char eb[64];
                            std::snprintf(eb, sizeof(eb), " sat2_elev=%.3f sat3_elev=%.3f",
                                          t.sat2_elevation_deg, t.sat3_elevation_deg);
                            extra += eb;
                        }
                        extra += wlist;
                    }
                }
                if (cfg.link_budget.enabled) {
                    const double snr1 = (*shared_snr)[0][0].load(std::memory_order_relaxed);
                    if (std::isfinite(snr1)) {
                        char sbuf[128];
                        if (cfg.mode == "multi-leo" && cfg.num_ues > 1) {
                            for (int u = 0; u < cfg.num_ues; ++u) {
                                const double su = (*shared_snr)[static_cast<std::size_t>(u)][0].load(std::memory_order_relaxed);
                                if (std::isfinite(su)) {
                                    std::snprintf(sbuf, sizeof(sbuf), " u%d_snr=%.2f", u + 1, su);
                                    extra += sbuf;
                                }
                            }
                        } else if (cfg.mode == "multi-leo" && cfg.num_sats >= 3) {
                            const double snr2 = (*shared_snr)[0][1].load(std::memory_order_relaxed);
                            const double snr3 = (*shared_snr)[0][2].load(std::memory_order_relaxed);
                            if (std::isfinite(snr2) && std::isfinite(snr3)) {
                                std::snprintf(sbuf, sizeof(sbuf),
                                              " snr_dl_db=%.2f sat2_snr_dl_db=%.2f sat3_snr_dl_db=%.2f",
                                              snr1, snr2, snr3);
                            } else {
                                std::snprintf(sbuf, sizeof(sbuf), " snr_dl_db=%.2f", snr1);
                            }
                            extra += sbuf;
                        } else if (t.has_sat2) {
                            const double snr2 = (*shared_snr)[0][1].load(std::memory_order_relaxed);
                            if (std::isfinite(snr2)) {
                                std::snprintf(sbuf, sizeof(sbuf), " snr_dl_db=%.2f sat2_snr_dl_db=%.2f", snr1, snr2);
                            } else {
                                std::snprintf(sbuf, sizeof(sbuf), " snr_dl_db=%.2f", snr1);
                            }
                            extra += sbuf;
                        } else {
                            std::snprintf(sbuf, sizeof(sbuf), " snr_dl_db=%.2f", snr1);
                            extra += sbuf;
                        }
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
