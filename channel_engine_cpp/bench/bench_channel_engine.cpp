#include "dual_sat_mixer.hpp"
#include "dynamic_leo_dsp.hpp"
#include "ntn_link_budget.hpp"
#include "opencl_leo_dsp.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace {

struct BenchResult {
    std::string mode;
    std::size_t block_samples = 0;
    double block_ms = 0.0;
    std::string backend;
    int iters = 0;
    float awgn_std = 0.0f;
    double avg_us = 0.0;
    double p99_us = 0.0;
    double avg_us_per_1ms = 0.0;
    double throughput_msps = 0.0;
    double speedup_vs_cpu = 1.0;
    double deadline_us = 1000.0;
    double margin_us = 0.0;
    double margin_pct = 0.0;
};

BenchResult summarize(const std::string& mode,
                      std::size_t block_samples,
                      double srate_hz,
                      const std::string& backend,
                      float awgn_std,
                      std::vector<double>& us_samples) {
    std::sort(us_samples.begin(), us_samples.end());
    double sum = 0.0;
    for (double v : us_samples) sum += v;
    const double avg = sum / static_cast<double>(us_samples.size());
    const std::size_t p99_idx = static_cast<std::size_t>(
        0.99 * static_cast<double>(us_samples.size() - 1));
    const double p99 = us_samples[p99_idx];
    const double block_ms = (static_cast<double>(block_samples) / srate_hz) * 1000.0;
    const double avg_per_1ms = avg / block_ms;
    const double throughput_msps = static_cast<double>(block_samples) / avg; // samples / us == Msps
    constexpr double kDeadlineUs = 1000.0;
    const double margin_us = kDeadlineUs - avg_per_1ms;
    const double margin_pct = (margin_us / kDeadlineUs) * 100.0;

    return {
        mode,
        block_samples,
        block_ms,
        backend,
        static_cast<int>(us_samples.size()),
        awgn_std,
        avg,
        p99,
        avg_per_1ms,
        throughput_msps,
        1.0,
        kDeadlineUs,
        margin_us,
        margin_pct,
    };
}

void print_row(const BenchResult& r) {
    std::cout << std::left << std::setw(10) << r.mode
              << std::right << std::setw(8) << r.block_samples
              << std::setw(8) << std::fixed << std::setprecision(2) << r.block_ms
              << "  " << std::left << std::setw(8) << r.backend
              << std::right << std::setw(10) << std::setprecision(1) << r.avg_us
              << std::setw(10) << r.p99_us
              << std::setw(11) << r.avg_us_per_1ms
              << std::setw(10) << std::setprecision(2) << r.throughput_msps
              << std::setw(9) << r.speedup_vs_cpu << "x"
              << std::setw(10) << std::setprecision(1) << r.margin_us
              << std::setw(8) << r.margin_pct << "%"
              << "\n";
}

} // namespace

int main(int argc, char** argv) {
    using Clock = std::chrono::steady_clock;
    constexpr double kSrate = 7.68e6;
    constexpr std::size_t kMaxDelay = 92160; // 12 ms
    int warmup = 25;
    int iters_override = 0;
    float awgn_std = 0.005f; // Exercita caminho completo Farrow + Doppler + FSPL + AWGN
    std::string tdl_profile = "none";
    std::string csv_path;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << arg << "\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--csv") csv_path = next();
        else if (arg == "--warmup") warmup = std::stoi(next());
        else if (arg == "--iters") iters_override = std::stoi(next());
        else if (arg == "--noise-std") awgn_std = std::stof(next());
        else if (arg == "--tdl-profile") tdl_profile = next();
        else {
            std::cerr << "Usage: " << argv[0] << " [--csv path] [--warmup N] [--iters N] [--noise-std f] [--tdl-profile none|ntn-tdl-d]\n";
            return 2;
        }
    }

    const ntn::TdlProfile tdl_enum = ntn::parse_tdl_profile(tdl_profile);
    const bool tdl_enabled = (tdl_enum == ntn::TdlProfile::NtnTdlD);
    ntn::NtnTdlDFader bench_fader1(0x101u);
    ntn::NtnTdlDFader bench_fader2(0x202u);

    const std::vector<std::size_t> block_sizes = {7680, 30720, 61440, 131072};
    const std::vector<std::string> modes = {"leo", "multi-leo"};
    ntn::LeoChannelParams p1{19394.37, +25000.0, 0.85f, awgn_std};
    ntn::LeoChannelParams p2{24120.62, -18500.0, 0.82f, awgn_std};
    ntn::LeoChannelParams p1_tgt{19450.11, +24650.0, 0.84f, awgn_std};
    ntn::LeoChannelParams p2_tgt{24065.28, -18150.0, 0.83f, awgn_std};
    if (tdl_enabled) {
        p1.tdl_enabled = p2.tdl_enabled = p1_tgt.tdl_enabled = p2_tgt.tdl_enabled = true;
        p1.tdl_taps = p1_tgt.tdl_taps = bench_fader1.step(0.001, 7.0, 25000.0);
        p2.tdl_taps = p2_tgt.tdl_taps = bench_fader2.step(0.001, 6.0, -18500.0);
    }
    const ntn::DualSatWeights mix_w{0.52f, 0.48f};

#ifdef NTN_HAS_OPENCL
    const bool has_gpu = ntn::OpenCLLeoDsp::is_available();
#else
    const bool has_gpu = false;
#endif

    std::cout << "=== ntn5g_channel_engine Synthetic Benchmark ===\n";
    std::cout << "srate_hz=" << kSrate << " awgn_std=" << awgn_std
              << " tdl=" << tdl_profile
              << " opencl=" << (has_gpu ? "available" : "unavailable")
              << " kernel=" << NTN_KERNEL_PATH << "\n\n";
    std::cout << std::left << std::setw(10) << "mode"
              << std::right << std::setw(8) << "samples"
              << std::setw(8) << "blk_ms"
              << "  " << std::left << std::setw(8) << "backend"
              << std::right << std::setw(10) << "avg_us"
              << std::setw(10) << "p99_us"
              << std::setw(11) << "us/1ms_sf"
              << std::setw(10) << "Msps"
              << std::setw(10) << "speedup"
              << std::setw(10) << "margin_us"
              << std::setw(9) << "margin%"
              << "\n"
              << std::string(106, '-') << "\n";

    std::vector<BenchResult> all_results;

    for (const auto& mode : modes) {
        const bool is_multi = (mode == "multi-leo");
        for (const std::size_t blk : block_sizes) {
            const int iters = (iters_override > 0)
                ? iters_override
                : (blk <= 30720 ? 300 : (blk <= 61440 ? 200 : 120));

            std::vector<ntn::Cf32> in1(blk), in2(blk), out1(blk), out2(blk), mixed(blk);
            for (std::size_t i = 0; i < blk; ++i) {
                const float ph = static_cast<float>(i) * 0.0314159f;
                in1[i] = {0.4f * std::cos(ph), 0.4f * std::sin(ph)};
                in2[i] = {0.4f * std::sin(ph * 1.3f), -0.4f * std::cos(ph * 1.3f)};
            }

            // CPU (compilado com -O3 -march=native / AVX2)
            BenchResult cpu_res;
            {
                ntn::DynamicLeoDsp d1(kSrate, kMaxDelay, p1);
                ntn::DynamicLeoDsp d2(kSrate, kMaxDelay, p2);
                d1.set_target_params(p1_tgt, blk * static_cast<std::size_t>(warmup + iters));
                d2.set_target_params(p2_tgt, blk * static_cast<std::size_t>(warmup + iters));

                for (int i = 0; i < warmup; ++i) {
                    d1.process(in1.data(), out1.data(), blk);
                    if (is_multi) {
                        d2.process(in2.data(), out2.data(), blk);
                        ntn::mix_dual_sat_dl(out1.data(), out2.data(), mixed.data(), blk, mix_w);
                    }
                }
                std::vector<double> t_us;
                t_us.reserve(static_cast<std::size_t>(iters));
                for (int i = 0; i < iters; ++i) {
                    const auto t0 = Clock::now();
                    d1.process(in1.data(), out1.data(), blk);
                    if (is_multi) {
                        d2.process(in2.data(), out2.data(), blk);
                        ntn::mix_dual_sat_dl(out1.data(), out2.data(), mixed.data(), blk, mix_w);
                    }
                    const auto t1 = Clock::now();
                    t_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
                }
                cpu_res = summarize(mode, blk, kSrate, "cpu", awgn_std, t_us);
                print_row(cpu_res);
                all_results.push_back(cpu_res);
            }

#ifdef NTN_HAS_OPENCL
            if (has_gpu) {
                ntn::OpenCLLeoDsp g1(kSrate, kMaxDelay, blk, p1, NTN_KERNEL_PATH);
                std::unique_ptr<ntn::OpenCLLeoDsp> g2;
                if (is_multi) {
                    g2 = std::make_unique<ntn::OpenCLLeoDsp>(kSrate, kMaxDelay, blk, p2, NTN_KERNEL_PATH);
                    g2->set_target_params(p2_tgt, blk * static_cast<std::size_t>(warmup + iters));
                }
                if (mode == "leo" && blk == 7680) {
                    std::cout << "[OpenCL device: " << g1.device_name() << "]\n";
                }
                g1.set_target_params(p1_tgt, blk * static_cast<std::size_t>(warmup + iters));

                for (int i = 0; i < warmup; ++i) {
                    g1.process(in1.data(), out1.data(), blk);
                    if (is_multi) {
                        g2->process(in2.data(), out2.data(), blk);
                        ntn::mix_dual_sat_dl(out1.data(), out2.data(), mixed.data(), blk, mix_w);
                    }
                }
                std::vector<double> t_us;
                t_us.reserve(static_cast<std::size_t>(iters));
                for (int i = 0; i < iters; ++i) {
                    const auto t0 = Clock::now();
                    g1.process(in1.data(), out1.data(), blk);
                    if (is_multi) {
                        g2->process(in2.data(), out2.data(), blk);
                        ntn::mix_dual_sat_dl(out1.data(), out2.data(), mixed.data(), blk, mix_w);
                    }
                    const auto t1 = Clock::now();
                    t_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
                }
                BenchResult gpu_res = summarize(mode, blk, kSrate, "opencl", awgn_std, t_us);
                gpu_res.speedup_vs_cpu = cpu_res.avg_us / gpu_res.avg_us;
                print_row(gpu_res);
                all_results.push_back(gpu_res);
            }
#endif
        }
    }

    if (!csv_path.empty()) {
        std::ofstream ofs(csv_path);
        if (!ofs) {
            std::cerr << "ERROR: Failed to open CSV output: " << csv_path << "\n";
            return 1;
        }
        ofs << "mode,block_samples,block_ms,backend,iters,awgn_std,avg_us,p99_us,"
               "avg_us_per_1ms,throughput_msps,speedup_vs_cpu,subframe_deadline_us,"
               "margin_us_per_1ms,margin_pct\n";
        ofs << std::fixed;
        for (const auto& r : all_results) {
            ofs << r.mode << ","
                << r.block_samples << ","
                << std::setprecision(4) << r.block_ms << ","
                << r.backend << ","
                << r.iters << ","
                << std::setprecision(4) << r.awgn_std << ","
                << std::setprecision(2) << r.avg_us << ","
                << r.p99_us << ","
                << r.avg_us_per_1ms << ","
                << std::setprecision(3) << r.throughput_msps << ","
                << r.speedup_vs_cpu << ","
                << std::setprecision(1) << r.deadline_us << ","
                << std::setprecision(2) << r.margin_us << ","
                << r.margin_pct << "\n";
        }
        std::cout << "\nSaved benchmark CSV to " << csv_path << " (" << all_results.size() << " rows).\n";
    }

    return 0;
}
