#include "dual_sat_mixer.hpp"
#include "dynamic_leo_dsp.hpp"
#include "ntn_link_budget.hpp"
#include "opencl_leo_dsp.hpp"
#include "telemetry_subscriber.hpp"

#include <gtest/gtest.h>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

TEST(MultiUe3dTest, ParsesMultiUeTelemetryWithDistinct3dKinematics) {
    const std::string json = R"({
      "schema_version": "1.0",
      "seq": 9,
      "epoch_ms": 1798556400900,
      "simulation_mode": "LEO-CONSTELLATION",
      "serving_satellite": {
        "sat_id": "LEO-SAT-01",
        "ephemeris_ecef": {"pos_x_m": 4542269.6, "pos_y_m": -4757085.1, "pos_z_m": -2330734.6},
        "link_metrics": {"elevation_deg": 66.99, "slant_range_m": 649000.0, "one_way_delay_us": 2164.830, "doppler_shift_dl_hz": -18749.5, "doppler_shift_ul_hz": -17119.2, "fspl_dl_db": 155.47}
      },
      "sats": [
        {"id": "LEO-SAT-01", "index": 1, "pci": 1, "elev_deg": 66.99, "range_km": 649.000, "delay_us": 2164.830, "doppler_dl_hz": -18749.5, "doppler_ul_hz": -17119.2, "fspl_dl_db": 155.47, "visible": true},
        {"id": "LEO-SAT-02", "index": 2, "pci": 2, "elev_deg": 76.15, "range_km": 618.000, "delay_us": 2061.425, "doppler_dl_hz": -11414.0, "doppler_ul_hz": -10421.0, "fspl_dl_db": 155.05, "visible": true}
      ],
      "ues": [
        {
          "ue_idx": 1,
          "lat": -21.1700, "lon": -47.8250, "alt_m": 547.5,
          "sats": [
            {"id": "LEO-SAT-01", "index": 1, "pci": 1, "elev_deg": 66.99, "range_km": 649.000, "delay_us": 2164.830, "doppler_dl_hz": -18749.5, "doppler_ul_hz": -17119.2, "fspl_dl_db": 155.47, "visible": true},
            {"id": "LEO-SAT-02", "index": 2, "pci": 2, "elev_deg": 76.15, "range_km": 618.000, "delay_us": 2061.425, "doppler_dl_hz": -11414.0, "doppler_ul_hz": -10421.0, "fspl_dl_db": 155.05, "visible": true}
          ]
        },
        {
          "ue_idx": 2,
          "lat": -21.2150, "lon": -47.7600, "alt_m": 585.5,
          "sats": [
            {"id": "LEO-SAT-01", "index": 1, "pci": 1, "elev_deg": 66.21, "range_km": 654.320, "delay_us": 2182.576, "doppler_dl_hz": -19105.2, "doppler_ul_hz": -17443.9, "fspl_dl_db": 155.54, "visible": true},
            {"id": "LEO-SAT-02", "index": 2, "pci": 2, "elev_deg": 75.40, "range_km": 621.840, "delay_us": 2074.234, "doppler_dl_hz": -11801.4, "doppler_ul_hz": -10774.8, "fspl_dl_db": 155.10, "visible": true}
          ]
        }
      ]
    })";

    ntn::TelemetrySample tel;
    ASSERT_TRUE(ntn::parse_telemetry_json(json, tel));
    ASSERT_EQ(tel.sats.size(), 2u);
    ASSERT_EQ(tel.ues.size(), 2u);
    EXPECT_EQ(tel.ues[0].ue_idx, 1);
    EXPECT_EQ(tel.ues[1].ue_idx, 2);

    // Verifica que top-level `sats` não colidiu com `ues[].sats`.
    EXPECT_NEAR(tel.sats[0].range_km, 649.000, 1e-4);
    EXPECT_NEAR(tel.sats[0].doppler_dl_hz, -18749.5, 1e-2);

    // Verifica que UE1 e UE2 têm slant range, delay, Doppler e elevação distintos para o mesmo LEO-SAT-01.
    const auto& u1s1 = tel.ues[0].sats[0];
    const auto& u2s1 = tel.ues[1].sats[0];
    EXPECT_GT(std::abs(u2s1.range_km - u1s1.range_km), 5.0);
    EXPECT_GT(std::abs(u2s1.delay_us - u1s1.delay_us), 15.0);
    EXPECT_GT(std::abs(u2s1.doppler_dl_hz - u1s1.doppler_dl_hz), 300.0);
    EXPECT_GT(std::abs(u2s1.doppler_ul_hz - u1s1.doppler_ul_hz), 300.0);
    EXPECT_GT(std::abs(u2s1.elev_deg - u1s1.elev_deg), 0.5);
}

TEST(MultiUe3dTest, TwoUesProduceDistinctDspOutputsAndZeroSlip) {
    constexpr double kSrate = 7.68e6;
    constexpr std::size_t kCount = 7680;
    constexpr std::size_t kMaxDelay = 30000;

    // Mesma portadora emitida por LEO-SAT-01 em direção a UE1 e UE2 em posições 3D distintas.
    std::vector<ntn::Cf32> tx(kCount);
    for (std::size_t i = 0; i < kCount; ++i) {
        const float ph = 0.09f * static_cast<float>(i);
        tx[i] = {0.4f * std::cos(ph), 0.4f * std::sin(ph)};
    }

    // UE1: delay 16625.9 amostras (~2164.83 us), Doppler -18749.5 Hz
    // UE2: delay 16762.2 amostras (~2182.58 us), Doppler -19105.2 Hz
    const ntn::LeoChannelParams p_ue1{16625.9, -18749.5, 0.95f, 0.0f};
    const ntn::LeoChannelParams p_ue2{16762.2, -19105.2, 0.92f, 0.0f};

    ntn::DynamicLeoDsp d1(kSrate, kMaxDelay, p_ue1);
    ntn::DynamicLeoDsp d2(kSrate, kMaxDelay, p_ue2);

    std::vector<ntn::Cf32> rx1(kCount), rx2(kCount), warmup(kCount);
    // Preenche ring buffers (3 blocos) para ambos os atrasos estarem em regime permanente.
    for (int b = 0; b < 3; ++b) {
        d1.process(tx.data(), rx1.data(), kCount);
        d2.process(tx.data(), rx2.data(), kCount);
    }
    EXPECT_EQ(d1.sample_slip(), 0u);
    EXPECT_EQ(d2.sample_slip(), 0u);

    double diff_energy = 0.0;
    for (std::size_t i = 0; i < kCount; ++i) {
        ASSERT_TRUE(std::isfinite(rx1[i].real()) && std::isfinite(rx1[i].imag()));
        ASSERT_TRUE(std::isfinite(rx2[i].real()) && std::isfinite(rx2[i].imag()));
        diff_energy += static_cast<double>(std::norm(rx1[i] - rx2[i]));
    }
    const double rms_diff = std::sqrt(diff_energy / static_cast<double>(kCount));
    EXPECT_GT(rms_diff, 0.05);

#ifdef NTN_HAS_OPENCL
    if (ntn::OpenCLLeoDsp::is_available()) {
        ntn::OpenCLLeoDsp g1(kSrate, kMaxDelay, 16384, p_ue1, NTN_KERNEL_PATH);
        ntn::OpenCLLeoDsp g2(kSrate, kMaxDelay, 16384, p_ue2, NTN_KERNEL_PATH);
        std::vector<ntn::Cf32> gx1(kCount), gx2(kCount);
        for (int b = 0; b < 3; ++b) {
            g1.process(tx.data(), gx1.data(), kCount);
            g2.process(tx.data(), gx2.data(), kCount);
        }
        EXPECT_EQ(g1.sample_slip(), 0u);
        EXPECT_EQ(g2.sample_slip(), 0u);
        double mse1 = 0.0, mse2 = 0.0;
        for (std::size_t i = 0; i < kCount; ++i) {
            mse1 += static_cast<double>(std::norm(rx1[i] - gx1[i]));
            mse2 += static_cast<double>(std::norm(rx2[i] - gx2[i]));
        }
        EXPECT_LT(std::sqrt(mse1 / static_cast<double>(kCount)), 1e-3);
        EXPECT_LT(std::sqrt(mse2 / static_cast<double>(kCount)), 1e-3);
    }
#endif

    // Verifica superposição UL de 2 UEs no mesmo satélite sem saturação/NaN.
    std::vector<ntn::Cf32> ul_sum(kCount);
    for (std::size_t i = 0; i < kCount; ++i) {
        ul_sum[i] = rx1[i] + rx2[i];
        ASSERT_TRUE(std::isfinite(ul_sum[i].real()) && std::isfinite(ul_sum[i].imag()));
        EXPECT_LT(std::abs(ul_sum[i]), 1.0f);
    }
}

TEST(MultiUe3dTest, IndependentPerUeHandoverWeightsPreserveSafeSum) {
    const std::vector<int> chain = {0, 1, 2};
    // UE1 já completou HO #1 (stage=1), UE2 ainda está em PCI=1 (stage=0), UE3 em HO #2 (stage=2).
    const auto w_u1 = ntn::compute_nsat_ho_weights(5, chain, 1, 0.30, 0.25);
    const auto w_u2 = ntn::compute_nsat_ho_weights(5, chain, 0, 0.0, 0.25);
    const auto w_u3 = ntn::compute_nsat_ho_weights(5, chain, 2, 0.30, 0.25);

    auto sum_vec = [](const std::vector<float>& w) {
        float s = 0.0f;
        for (float v : w) s += v;
        return s;
    };
    EXPECT_LE(sum_vec(w_u1), 1.0f + 1e-6f);
    EXPECT_LE(sum_vec(w_u2), 1.0f + 1e-6f);
    EXPECT_LE(sum_vec(w_u3), 1.0f + 1e-6f);

    EXPECT_NEAR(w_u1[1], 0.85f, 1e-5f);
    EXPECT_NEAR(w_u2[0], 0.85f, 1e-5f);
    EXPECT_NEAR(w_u3[2], 0.85f, 1e-5f);
}

TEST(MultiUe3dTest, Ue1AmplitudeAndSnrParityM3VsM1) {
    constexpr double kSrate = 7.68e6;
    constexpr std::size_t kCount = 7680;
    constexpr std::size_t kMaxDelay = 30000;
    constexpr int kNumSats = 3;
    constexpr int kNumUes = 3;

    // Mesmo sinal DL dos 3 satélites (PCI=1,2,3) com NTN-TDL-D e link budget rural 14.5 dB.
    std::array<std::vector<ntn::Cf32>, kNumSats> raw;
    for (int s = 0; s < kNumSats; ++s) {
        raw[s].resize(kCount);
        const float freq = 0.07f + 0.03f * static_cast<float>(s);
        for (std::size_t i = 0; i < kCount; ++i) {
            raw[s][i] = {0.35f * std::cos(freq * static_cast<float>(i)),
                         0.35f * std::sin(freq * static_cast<float>(i))};
        }
    }

    ntn::NtnLinkBudgetConfig lb;
    lb.enabled = true;
    lb.snr_zenith_db = 14.5;
    lb.altitude_m = 600000.0;
    lb.ntn_profile = ntn::NtnProfile::Rural;
    lb.tdl_profile = ntn::TdlProfile::NtnTdlD;

    const std::array<double, kNumSats> elev = {{66.8, 75.5, 85.0}};
    const std::array<double, kNumSats> range = {{649400.0, 619000.0, 603500.0}};
    const std::array<double, kNumSats> delay_s = {{16636.0, 15857.0, 15460.0}};
    const std::array<double, kNumSats> dop = {{-18864.9, -11414.0, -3230.0}};
    const std::vector<float> w = {0.85f, 0.15f, 0.00f};

    // --- Referência M=1 ---
    ntn::ActiveSymbolRmsTracker rms_m1;
    std::vector<std::unique_ptr<ntn::DynamicLeoDsp>> dsp_m1(kNumSats);
    std::vector<ntn::NtnTdlDFader> fader_m1;
    std::vector<std::vector<ntn::Cf32>> out_m1(kNumSats, std::vector<ntn::Cf32>(kCount));
    std::vector<ntn::Cf32> mix_m1(kCount);
    for (int s = 0; s < kNumSats; ++s) {
        const auto ev = ntn::evaluate_ntn_link_budget(elev[s], range[s], lb);
        dsp_m1[s] = std::make_unique<ntn::DynamicLeoDsp>(
            kSrate, kMaxDelay, ntn::LeoChannelParams{delay_s[s], dop[s], ev.gain_linear, 0.0f});
        dsp_m1[s]->set_rng_seed(0x10102020u + static_cast<std::uint32_t>(s) * 0x20202020u);
        fader_m1.emplace_back(0x101u + static_cast<std::uint32_t>(s) * 0x101u);
    }

    // --- Matriz M=3 x rf_sats=3 ---
    std::array<ntn::ActiveSymbolRmsTracker, kNumUes> rms_m3;
    std::array<std::vector<std::unique_ptr<ntn::DynamicLeoDsp>>, kNumUes> dsp_m3;
    std::array<std::vector<ntn::NtnTdlDFader>, kNumUes> fader_m3;
    std::array<std::array<std::vector<ntn::Cf32>, kNumSats>, kNumUes> out_m3;
    std::array<std::vector<ntn::Cf32>, kNumUes> mix_m3;
    for (int u = 0; u < kNumUes; ++u) {
        dsp_m3[u].resize(kNumSats);
        mix_m3[u].resize(kCount);
        for (int s = 0; s < kNumSats; ++s) {
            out_m3[u][s].resize(kCount);
            const auto ev = ntn::evaluate_ntn_link_budget(elev[s], range[s], lb);
            dsp_m3[u][s] = std::make_unique<ntn::DynamicLeoDsp>(
                kSrate, kMaxDelay, ntn::LeoChannelParams{delay_s[s] + u * 12.0, dop[s] - u * 45.0, ev.gain_linear, 0.0f});
            dsp_m3[u][s]->set_rng_seed(0x10102020u + static_cast<std::uint32_t>(s) * 0x20202020u +
                                       static_cast<std::uint32_t>(u) * 0x01010303u);
            fader_m3[u].emplace_back(0x101u + static_cast<std::uint32_t>(s) * 0x101u +
                                     static_cast<std::uint32_t>(u) * 0x1111u);
        }
    }

    const double dt_s = static_cast<double>(kCount) / kSrate;
    for (int blk = 0; blk < 4; ++blk) {
        // M=1
        float wsq1 = 0.0f;
        for (int s = 0; s < kNumSats; ++s) {
            if (w[s] > 1e-6f) { rms_m1.update(raw[s].data(), kCount); wsq1 += w[s] * w[s]; }
        }
        const float sig1 = (0.85f * rms_m1.zenith_noise_std(lb.snr_zenith_db, 0.50)) / std::max(std::sqrt(wsq1), 0.15f);
        std::vector<const ntn::Cf32*> p1(kNumSats, nullptr);
        for (int s = 0; s < kNumSats; ++s) {
            if (w[s] > 1e-6f) {
                const auto ev = ntn::evaluate_ntn_link_budget(elev[s], range[s], lb);
                dsp_m1[s]->update_fast_params(sig1, true, fader_m1[s].step(dt_s, ev.k_factor_db, dop[s]));
                dsp_m1[s]->process(raw[s].data(), out_m1[s].data(), kCount);
                p1[s] = out_m1[s].data();
            } else {
                dsp_m1[s]->advance_phase_only(kCount);
            }
        }
        ntn::mix_nsat_dl(p1, w, mix_m1.data(), kCount);

        // M=3
        for (int u = 0; u < kNumUes; ++u) {
            float wsqu = 0.0f;
            for (int s = 0; s < kNumSats; ++s) {
                if (w[s] > 1e-6f) { rms_m3[u].update(raw[s].data(), kCount); wsqu += w[s] * w[s]; }
            }
            const float sigu = (0.85f * rms_m3[u].zenith_noise_std(lb.snr_zenith_db, 0.50)) / std::max(std::sqrt(wsqu), 0.15f);
            std::vector<const ntn::Cf32*> pu(kNumSats, nullptr);
            for (int s = 0; s < kNumSats; ++s) {
                if (w[s] > 1e-6f) {
                    const auto ev = ntn::evaluate_ntn_link_budget(elev[s], range[s], lb);
                    dsp_m3[u][s]->update_fast_params(sigu, true, fader_m3[u][s].step(dt_s, ev.k_factor_db, dop[s] - u * 45.0));
                    dsp_m3[u][s]->process(raw[s].data(), out_m3[u][s].data(), kCount);
                    pu[s] = out_m3[u][s].data();
                } else {
                    dsp_m3[u][s]->advance_phase_only(kCount);
                }
            }
            ntn::mix_nsat_dl(pu, w, mix_m3[u].data(), kCount);
        }
    }

    // UE1 em M=3 deve ter paridade numérica exata (< 1e-5 RMS) frente a M=1 puro.
    double mse = 0.0, pwr_m1 = 0.0, pwr_m3_u1 = 0.0;
    for (std::size_t i = 0; i < kCount; ++i) {
        ASSERT_TRUE(std::isfinite(mix_m3[0][i].real()) && std::isfinite(mix_m3[0][i].imag()));
        EXPECT_LT(std::abs(mix_m3[0][i]), 1.0f);
        mse += static_cast<double>(std::norm(mix_m1[i] - mix_m3[0][i]));
        pwr_m1 += static_cast<double>(std::norm(mix_m1[i]));
        pwr_m3_u1 += static_cast<double>(std::norm(mix_m3[0][i]));
    }
    EXPECT_LT(std::sqrt(mse / static_cast<double>(kCount)), 1e-5);
    EXPECT_NEAR(pwr_m3_u1, pwr_m1, 1e-6);
}

TEST(MultiUe3dTest, CompleteSignalAndPhaseIsolationAcrossThreeUes) {
    constexpr double kSrate = 7.68e6;
    constexpr std::size_t kCount = 7680;
    constexpr std::size_t kMaxDelay = 30000;

    std::vector<ntn::Cf32> tx(kCount);
    for (std::size_t i = 0; i < kCount; ++i) {
        const float ph = 0.13f * static_cast<float>(i);
        tx[i] = {0.35f * std::cos(ph), 0.35f * std::sin(ph)};
    }

    // Confirma que advance_phase_only mantém exatamente a mesma fase acumulada que process().
    ntn::DynamicLeoDsp ref_sat3(kSrate, kMaxDelay, {15460.0, -3230.0, 1.0f, 0.0f});
    ntn::DynamicLeoDsp skip_sat3(kSrate, kMaxDelay, {15460.0, -3230.0, 1.0f, 0.0f});
    std::vector<ntn::Cf32> scratch(kCount);
    ref_sat3.process(tx.data(), scratch.data(), kCount);
    skip_sat3.advance_phase_only(kCount);
    EXPECT_NEAR(std::sin(ref_sat3.phase_rad()), std::sin(skip_sat3.phase_rad()), 1e-6);
    EXPECT_NEAR(std::cos(ref_sat3.phase_rad()), std::cos(skip_sat3.phase_rad()), 1e-6);

    // 3 UEs distintos no mesmo LEO-SAT-01 (delays e Dopplers diferentes).
    const std::array<ntn::LeoChannelParams, 3> params = {{
        {16636.0, -18864.9, 0.95f, 0.0f},
        {16644.0, -18924.9, 0.94f, 0.0f},
        {16626.0, -18780.8, 0.96f, 0.0f},
    }};
    std::array<std::unique_ptr<ntn::DynamicLeoDsp>, 3> cpus;
    std::array<std::vector<ntn::Cf32>, 3> outs;
    for (int u = 0; u < 3; ++u) {
        cpus[u] = std::make_unique<ntn::DynamicLeoDsp>(kSrate, kMaxDelay, params[u]);
        outs[u].resize(kCount);
        for (int b = 0; b < 3; ++b) cpus[u]->process(tx.data(), outs[u].data(), kCount);
        EXPECT_EQ(cpus[u]->sample_slip(), 0u);
    }

    auto rms_diff = [&](const std::vector<ntn::Cf32>& a, const std::vector<ntn::Cf32>& b) {
        double acc = 0.0;
        for (std::size_t i = 0; i < kCount; ++i) acc += static_cast<double>(std::norm(a[i] - b[i]));
        return std::sqrt(acc / static_cast<double>(kCount));
    };
    EXPECT_GT(rms_diff(outs[0], outs[1]), 0.05);
    EXPECT_GT(rms_diff(outs[0], outs[2]), 0.05);
    EXPECT_GT(rms_diff(outs[1], outs[2]), 0.05);

#ifdef NTN_HAS_OPENCL
    if (ntn::OpenCLLeoDsp::is_available()) {
        std::array<std::unique_ptr<ntn::OpenCLLeoDsp>, 3> gpus;
        std::array<std::vector<ntn::Cf32>, 3> gouts;
        for (int u = 0; u < 3; ++u) {
            gpus[u] = std::make_unique<ntn::OpenCLLeoDsp>(kSrate, kMaxDelay, 16384, params[u], NTN_KERNEL_PATH);
            gouts[u].resize(kCount);
        }
        // Dispatch assíncrono em 2 fases usando OpenCLSharedRuntime.
        for (int b = 0; b < 3; ++b) {
            for (int u = 0; u < 3; ++u) gpus[u]->enqueue_process(tx.data(), gouts[u].data(), kCount);
            for (int u = 0; u < 3; ++u) gpus[u]->wait_process();
        }
        for (int u = 0; u < 3; ++u) {
            EXPECT_EQ(gpus[u]->sample_slip(), 0u);
            EXPECT_LT(rms_diff(outs[u], gouts[u]), 1e-3);
        }
        // Valida advance_phase_only também no OpenCLLeoDsp.
        ntn::OpenCLLeoDsp g_skip(kSrate, kMaxDelay, 16384, {15460.0, -3230.0, 1.0f, 0.0f}, NTN_KERNEL_PATH);
        g_skip.advance_phase_only(kCount);
        EXPECT_NEAR(std::sin(g_skip.phase_rad()), std::sin(skip_sat3.phase_rad()), 1e-6);
        EXPECT_NEAR(std::cos(g_skip.phase_rad()), std::cos(skip_sat3.phase_rad()), 1e-6);
    }
#endif
}

TEST(MultiUe3dTest, ThroughputExceedsRealtime768MspsForM3Rf3) {
    constexpr double kSrate = 7.68e6;
    constexpr std::size_t kCount = 7680;
    constexpr std::size_t kMaxDelay = 30000;
    constexpr int kNumUes = 3;
    constexpr int kRfSats = 3;
    constexpr int kIters = 100; // 100 ms de tempo de rádio (768k amostras)

    std::vector<ntn::Cf32> raw(kCount, {0.3f, -0.2f});
    std::array<std::array<std::vector<ntn::Cf32>, kRfSats>, kNumUes> outs;
    std::array<std::vector<ntn::Cf32>, kNumUes> mixed;
    const std::vector<float> w = {0.85f, 0.15f, 0.00f}; // SAT3 pulado (w=0)
    const std::array<ntn::Cf32, 4> taps = {{{0.9f, 0.0f}, {0.2f, 0.1f}, {0.1f, -0.1f}, {0.05f, 0.0f}}};
    for (int u = 0; u < kNumUes; ++u) {
        mixed[u].resize(kCount);
        for (int s = 0; s < kRfSats; ++s) outs[u][s].resize(kCount);
    }

    // 1) CPU paralelo (pool persistente de 3 threads, espelhando ParallelTaskPool de main.cpp)
    {
        std::array<std::array<std::unique_ptr<ntn::DynamicLeoDsp>, kRfSats>, kNumUes> dsps;
        for (int u = 0; u < kNumUes; ++u) {
            for (int s = 0; s < kRfSats; ++s) {
                dsps[u][s] = std::make_unique<ntn::DynamicLeoDsp>(
                    kSrate, kMaxDelay, ntn::LeoChannelParams{15000.0 + s * 300.0 + u * 20.0, -18000.0, 0.9f, 0.01f, true, taps, {{0, 2, 5, 9}}});
            }
        }
        std::vector<std::thread> ths;
        ths.reserve(kNumUes);
        const auto t0 = std::chrono::steady_clock::now();
        for (int u = 0; u < kNumUes; ++u) {
            ths.emplace_back([&, u]() {
                for (int it = 0; it < kIters; ++it) {
                    for (int s = 0; s < kRfSats; ++s) {
                        if (w[s] > 1e-6f) dsps[u][s]->process(raw.data(), outs[u][s].data(), kCount);
                        else dsps[u][s]->advance_phase_only(kCount);
                    }
                    ntn::mix_dual_sat_dl(outs[u][0].data(), outs[u][1].data(), mixed[u].data(), kCount, {w[0], w[1]});
                }
            });
        }
        for (auto& t : ths) t.join();
        const double elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        const double cpu_msps = (static_cast<double>(kIters) * static_cast<double>(kCount) / elapsed_s) * 1e-6;
        std::printf("  [BENCH M8] CPU-parallel (3 persistent) M=3 x rf_sats=3 (2 active + 1 skip): %.2f Msps\n", cpu_msps);
        EXPECT_GE(cpu_msps, 7.68);
    }

#ifdef NTN_HAS_OPENCL
    // 2) OpenCL 2-fases com OpenCLSharedRuntime (zero troca de contexto)
    if (ntn::OpenCLLeoDsp::is_available()) {
        std::array<std::array<std::unique_ptr<ntn::OpenCLLeoDsp>, kRfSats>, kNumUes> gdsps;
        for (int u = 0; u < kNumUes; ++u) {
            for (int s = 0; s < kRfSats; ++s) {
                gdsps[u][s] = std::make_unique<ntn::OpenCLLeoDsp>(
                    kSrate, kMaxDelay, 16384,
                    ntn::LeoChannelParams{15000.0 + s * 300.0 + u * 20.0, -18000.0, 0.9f, 0.01f, true, taps, {{0, 2, 5, 9}}},
                    NTN_KERNEL_PATH);
            }
        }
        // Warmup de 5 blocos
        for (int it = 0; it < 5; ++it) {
            for (int u = 0; u < kNumUes; ++u) {
                for (int s = 0; s < kRfSats; ++s) {
                    if (w[s] > 1e-6f) gdsps[u][s]->enqueue_process(raw.data(), outs[u][s].data(), kCount);
                }
            }
            for (int u = 0; u < kNumUes; ++u) {
                for (int s = 0; s < kRfSats; ++s) {
                    if (w[s] > 1e-6f) gdsps[u][s]->wait_process();
                }
            }
        }
        const auto t0 = std::chrono::steady_clock::now();
        for (int it = 0; it < kIters; ++it) {
            for (int u = 0; u < kNumUes; ++u) {
                for (int s = 0; s < kRfSats; ++s) {
                    if (w[s] > 1e-6f) gdsps[u][s]->enqueue_process(raw.data(), outs[u][s].data(), kCount);
                    else gdsps[u][s]->advance_phase_only(kCount);
                }
            }
            for (int u = 0; u < kNumUes; ++u) {
                for (int s = 0; s < kRfSats; ++s) {
                    if (w[s] > 1e-6f) gdsps[u][s]->wait_process();
                }
                ntn::mix_dual_sat_dl(outs[u][0].data(), outs[u][1].data(), mixed[u].data(), kCount, {w[0], w[1]});
            }
        }
        const double elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        const double ocl_msps = (static_cast<double>(kIters) * static_cast<double>(kCount) / elapsed_s) * 1e-6;
        std::printf("  [BENCH M8] OpenCL-2phase M=3 x rf_sats=3 (2 active + 1 skip): %.2f Msps\n", ocl_msps);
        EXPECT_GE(ocl_msps, 7.68);
    }
#endif
}

