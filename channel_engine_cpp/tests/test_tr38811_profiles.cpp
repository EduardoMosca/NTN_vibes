#include "dynamic_leo_dsp.hpp"
#include "ntn_link_budget.hpp"
#include "opencl_leo_dsp.hpp"

#include <chrono>
#include <cmath>
#include <gtest/gtest.h>
#include <vector>

namespace {

TEST(Tr38811ProfilesTest, NormativeTablesAndInterpolation) {
    // Tabela 6.6.1-1 — P_LOS(theta)
    const auto r10 = ntn::evaluate_tr38811_sband(10.0, ntn::NtnProfile::Rural);
    const auto r90 = ntn::evaluate_tr38811_sband(90.0, ntn::NtnProfile::Rural);
    EXPECT_NEAR(r10.p_los, 0.782, 1e-4);
    EXPECT_NEAR(r90.p_los, 0.998, 1e-4);
    EXPECT_NEAR(r10.clutter_loss_nlos_db, 19.52, 1e-3);
    EXPECT_NEAR(r10.sigma_sf_los_db, 1.79, 1e-3);
    EXPECT_NEAR(r10.sigma_sf_nlos_db, 8.93, 1e-3);

    const auto s50 = ntn::evaluate_tr38811_sband(50.0, ntn::NtnProfile::Suburban);
    EXPECT_NEAR(s50.p_los, 0.935, 1e-4);
    EXPECT_NEAR(s50.clutter_loss_nlos_db, 18.63, 1e-3);

    const auto u10 = ntn::evaluate_tr38811_sband(10.0, ntn::NtnProfile::Urban);
    EXPECT_NEAR(u10.p_los, 0.246, 1e-4);
    EXPECT_NEAR(u10.sigma_sf_los_db, 4.0, 1e-3);
    EXPECT_NEAR(u10.sigma_sf_nlos_db, 6.0, 1e-3);
    EXPECT_NEAR(u10.clutter_loss_nlos_db, 34.3, 1e-3);

    const auto d30 = ntn::evaluate_tr38811_sband(30.0, ntn::NtnProfile::DenseUrban);
    EXPECT_NEAR(d30.p_los, 0.493, 1e-4);
    EXPECT_NEAR(d30.sigma_sf_los_db, 2.9, 1e-3);
    EXPECT_NEAR(d30.sigma_sf_nlos_db, 12.4, 1e-3);
    EXPECT_NEAR(d30.clutter_loss_nlos_db, 29.0, 1e-3);

    // Interpolação linear em 35° entre 30° (49.3%) e 40° (61.3%).
    const auto d35 = ntn::evaluate_tr38811_sband(35.0, ntn::NtnProfile::DenseUrban);
    EXPECT_NEAR(d35.p_los, 0.553, 1e-4);
    EXPECT_NEAR(d35.clutter_loss_nlos_db, 28.35, 1e-3);
}

TEST(Tr38811ProfilesTest, MarkovLosNlosAndTdlSwitching) {
    ntn::Tr38811ChannelState st(0x12345u, 4.0, 2.0, 15.0);
    int los_cnt = 0;
    int transitions = 0;
    ntn::LosState prev = ntn::LosState::Los;
    const int steps = 4000;
    for (int i = 0; i < steps; ++i) {
        st.step(0.1, 30.0, ntn::NtnProfile::DenseUrban, ntn::LosMode::Auto);
        if (st.los_state() == ntn::LosState::Los) {
            ++los_cnt;
        }
        if (i > 0 && st.los_state() != prev) {
            ++transitions;
        }
        prev = st.los_state();
        EXPECT_LE(std::abs(st.shadow_fading_db()), 15.0001);
    }
    const double emp_plos = static_cast<double>(los_cnt) / static_cast<double>(steps);
    // P_LOS(30°, dense-urban) = 0.493; exige proximidade estatística e correlação temporal (poucas transições).
    EXPECT_NEAR(emp_plos, 0.493, 0.12);
    EXPECT_LT(transitions, 600);

    ntn::NtnLinkBudgetConfig cfg;
    cfg.enabled = true;
    cfg.ntn_profile = ntn::NtnProfile::Urban;
    cfg.tdl_profile = ntn::TdlProfile::Auto;
    cfg.nlos_tdl_profile = ntn::TdlProfile::NtnTdlA;
    cfg.apply_shadow_fading = true;

    const auto ev_los = ntn::evaluate_ntn_link_budget(40.0, 0.0, cfg, ntn::LosState::Los, 0.0);
    EXPECT_EQ(ev_los.tdl_active, ntn::TdlProfile::NtnTdlD);
    EXPECT_DOUBLE_EQ(ev_los.clutter_loss_db, 0.0);
    EXPECT_GT(ev_los.k_factor_db, 0.0);

    const auto ev_nlos_a = ntn::evaluate_ntn_link_budget(40.0, 0.0, cfg, ntn::LosState::Nlos, 0.0);
    EXPECT_EQ(ev_nlos_a.tdl_active, ntn::TdlProfile::NtnTdlA);
    EXPECT_NEAR(ev_nlos_a.clutter_loss_db, 27.7, 1e-3);
    EXPECT_LT(ev_nlos_a.k_factor_db, 0.0);

    cfg.nlos_tdl_profile = ntn::TdlProfile::NtnTdlC;
    const auto ev_nlos_c = ntn::evaluate_ntn_link_budget(40.0, 0.0, cfg, ntn::LosState::Nlos, 0.0);
    EXPECT_EQ(ev_nlos_c.tdl_active, ntn::TdlProfile::NtnTdlC);

    // Normalização de potência unitária e segurança de CP normal (< 3.5 us < 4.69 us) em 5/10/20 MHz.
    ntn::NtnTdlDFader fader(0x99u);
    std::array<int, 4> d{};
    for (double srate : {7.68e6, 15.36e6, 30.72e6}) {
        for (auto prof : {ntn::TdlProfile::NtnTdlD, ntn::TdlProfile::NtnTdlA, ntn::TdlProfile::NtnTdlC}) {
            const auto taps = fader.step_profile(0.01, prof, 8.0, 12000.0, srate, 380.0, d);
            double pwr = 0.0;
            for (const auto& h : taps) pwr += std::norm(h);
            EXPECT_NEAR(pwr, 1.0, 1e-4);
            EXPECT_EQ(d[0], 0);
            EXPECT_LT(d[0], d[1]);
            EXPECT_LT(d[1], d[2]);
            EXPECT_LT(d[2], d[3]);
            EXPECT_LE(static_cast<double>(d[3]) / srate, 3.5e-6 + 1e-12);
        }
    }
}

TEST(Tr38811ProfilesTest, WarmupAndPerProfileCorrTime) {
    EXPECT_DOUBLE_EQ(ntn::tr38811_los_corr_time_s(ntn::NtnProfile::Rural), 0.5);
    EXPECT_DOUBLE_EQ(ntn::tr38811_los_corr_time_s(ntn::NtnProfile::Suburban), 1.0);
    EXPECT_DOUBLE_EQ(ntn::tr38811_los_corr_time_s(ntn::NtnProfile::Urban), 2.0);
    EXPECT_DOUBLE_EQ(ntn::tr38811_los_corr_time_s(ntn::NtnProfile::DenseUrban), 3.0);

    // Warmup de 18 s força LOS mesmo em dense-urban a 10° (P_LOS = 24.6%).
    ntn::Tr38811ChannelState st_warm(0x777u, 0.0, 2.0, 15.0, 18.0);
    for (int i = 0; i < 180; ++i) {
        st_warm.step(0.1, 10.0, ntn::NtnProfile::DenseUrban, ntn::LosMode::Auto);
        EXPECT_TRUE(st_warm.in_warmup());
        EXPECT_EQ(st_warm.los_state(), ntn::LosState::Los);
        EXPECT_DOUBLE_EQ(st_warm.clutter_loss_db(), 0.0);
    }
    // Após warmup, transição estocástica começa.
    int nlos_after = 0;
    for (int i = 0; i < 600; ++i) {
        st_warm.step(0.1, 10.0, ntn::NtnProfile::DenseUrban, ntn::LosMode::Auto);
        EXPECT_FALSE(st_warm.in_warmup());
        if (st_warm.los_state() == ntn::LosState::Nlos) ++nlos_after;
    }
    EXPECT_GT(nlos_after, 100);

    // Modo NLOS explícito ignora warmup.
    ntn::Tr38811ChannelState st_nlos(0x888u, 0.0, 2.0, 15.0, 18.0);
    st_nlos.step(0.1, 50.0, ntn::NtnProfile::Rural, ntn::LosMode::Nlos);
    EXPECT_FALSE(st_nlos.in_warmup());
    EXPECT_EQ(st_nlos.los_state(), ntn::LosState::Nlos);

    // Rural 50° (tau=0.5s): P_LOS estacionário ≈ 0.935 com rajadas NLOS curtas.
    ntn::Tr38811ChannelState st_rural(0x20903u, 0.0, 2.0, 15.0, 0.0);
    int los_cnt = 0;
    int nlos_runs = 0;
    int nlos_samples = 0;
    ntn::LosState prev = ntn::LosState::Los;
    constexpr int kSteps = 6000;
    for (int i = 0; i < kSteps; ++i) {
        st_rural.step(0.1, 50.0, ntn::NtnProfile::Rural, ntn::LosMode::Auto);
        if (st_rural.los_state() == ntn::LosState::Los) {
            ++los_cnt;
        } else {
            ++nlos_samples;
            if (i == 0 || prev == ntn::LosState::Los) ++nlos_runs;
        }
        prev = st_rural.los_state();
    }
    const double emp_plos = static_cast<double>(los_cnt) / static_cast<double>(kSteps);
    EXPECT_NEAR(emp_plos, 0.935, 0.04);
    if (nlos_runs > 0) {
        const double mean_burst_s = (static_cast<double>(nlos_samples) * 0.1) / static_cast<double>(nlos_runs);
        EXPECT_LT(mean_burst_s, 1.2);
    }
}

TEST(Tr38811ProfilesTest, CpuVsOpenClParityWideband) {
    if (!ntn::OpenCLLeoDsp::is_available()) {
        GTEST_SKIP() << "OpenCL GPU unavailable in this environment";
    }
    const double srate = 30.72e6; // 20 MHz
    const std::size_t n = 30720; // 1 ms completo a 30.72 Msps (exercita staging pinned)
    const std::size_t max_d = 4096;
    ntn::LeoChannelParams init{128.35, 18500.0, 0.72f, 0.0f};
    ntn::NtnTdlDFader fader(0x42u);
    std::array<int, 4> delays{};
    const auto taps = fader.step_profile(0.001, ntn::TdlProfile::NtnTdlA, -100.0, 18500.0, srate, 250.0, delays);

    ntn::DynamicLeoDsp cpu(srate, max_d, init);
    ntn::OpenCLLeoDsp gpu(srate, max_d, 65536, init, NTN_KERNEL_PATH);
    cpu.update_fast_params(0.0f, true, taps, delays);
    gpu.update_fast_params(0.0f, true, taps, delays);

    std::vector<ntn::Cf32> in(n), out_cpu(n), out_gpu(n);
    for (std::size_t i = 0; i < n; ++i) {
        const float ph = static_cast<float>(i) * 0.07f;
        in[i] = {std::cos(ph), std::sin(ph)};
    }
    cpu.process(in.data(), out_cpu.data(), n);
    gpu.process(in.data(), out_gpu.data(), n);

    double sq_err = 0.0;
    double max_err = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double e = std::abs(out_cpu[i] - out_gpu[i]);
        sq_err += e * e;
        if (e > max_err) max_err = e;
    }
    const double rmse = std::sqrt(sq_err / static_cast<double>(n));
    EXPECT_LT(rmse, 1e-3);
    EXPECT_LT(max_err, 5e-3);

    // Smoke de vazão OpenCL em blocos de 1 ms (30.72 Msps).
    constexpr int kIters = 100;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kIters; ++i) {
        gpu.process(in.data(), out_gpu.data(), n);
    }
    const double dt_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const double eff_msps = (static_cast<double>(kIters) * static_cast<double>(n) / dt_s) * 1.0e-6;
    EXPECT_GT(eff_msps, 30.72);
}

TEST(Tr38811ProfilesTest, Tr38821ConstantEirpDensityAndGainClamp) {
    ntn::NtnLinkBudgetConfig cfg;
    cfg.enabled = true;
    cfg.snr_zenith_db = 18.5;
    cfg.altitude_m = 600000.0;
    cfg.ntn_profile = ntn::NtnProfile::Rural;
    cfg.apply_shadow_fading = true;
    cfg.min_snr_db = -2.0;

    cfg.bandwidth_mhz = 5.0;
    const auto e5 = ntn::evaluate_ntn_link_budget(55.0, 0.0, cfg, ntn::LosState::Los, 0.0);
    cfg.bandwidth_mhz = 10.0;
    const auto e10 = ntn::evaluate_ntn_link_budget(55.0, 0.0, cfg, ntn::LosState::Los, 0.0);
    cfg.bandwidth_mhz = 20.0;
    const auto e20 = ntn::evaluate_ntn_link_budget(55.0, 0.0, cfg, ntn::LosState::Los, 0.0);

    // 3GPP TR 38.821 Table 6.1.1.1-1: EIRP total escala +10*log10(BW/5), compensando kTB.
    EXPECT_NEAR(e5.eirp_bw_offset_db, 0.0, 1e-4);
    EXPECT_NEAR(e10.eirp_bw_offset_db, 3.0103, 1e-3);
    EXPECT_NEAR(e20.eirp_bw_offset_db, 6.0206, 1e-3);
    EXPECT_NEAR(e20.noise_bw_offset_db, 6.0206, 1e-3);

    // C/N por Hz invariante entre 5, 10 e 20 MHz (zero penalidade artificial de -6 dB).
    EXPECT_NEAR(e5.snr_eff_db, e10.snr_eff_db, 1e-4);
    EXPECT_NEAR(e5.snr_eff_db, e20.snr_eff_db, 1e-4);
    EXPECT_NEAR(e5.gain_linear, e20.gain_linear, 1e-5f);
    // Sem dupla contagem de perda atmosférica no modo TR 38.811.
    EXPECT_LT(e20.loss_atm_clutter_db, 0.2);

    // Em NLOS severo, gain_linear acompanha o clamp de min_snr_db (sem queda espúria de -35 dB).
    const auto e_clamp = ntn::evaluate_ntn_link_budget(20.0, 0.0, cfg, ntn::LosState::Nlos, 15.0);
    EXPECT_DOUBLE_EQ(e_clamp.snr_eff_db, -2.0);
    const float expected_gain = static_cast<float>(std::pow(10.0, -(18.5 - (-2.0)) / 20.0));
    EXPECT_NEAR(e_clamp.gain_linear, expected_gain, 1e-5f);
    EXPECT_FLOAT_EQ(e_clamp.noise_scale, 1.0f);

    // Em shadowing negativo favorável (snr_eff_db > snr_zenith_db), gain_linear trava em 1.0
    // (zero saturação da FFT no OAI UE) e noise_scale < 1.0 preserva a SNR física exata.
    const auto e_fav = ntn::evaluate_ntn_link_budget(90.0, 0.0, cfg, ntn::LosState::Los, -5.0);
    EXPECT_GT(e_fav.snr_eff_db, cfg.snr_zenith_db);
    EXPECT_FLOAT_EQ(e_fav.gain_linear, 1.0f);
    EXPECT_LT(e_fav.noise_scale, 1.0f);
    const double eff_loss_fav = cfg.snr_zenith_db - e_fav.snr_eff_db;
    EXPECT_NEAR(e_fav.noise_scale, static_cast<float>(std::pow(10.0, eff_loss_fav / 20.0)), 1e-5f);
}

} // namespace
