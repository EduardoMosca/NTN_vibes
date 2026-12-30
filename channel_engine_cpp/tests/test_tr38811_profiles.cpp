#include "dynamic_leo_dsp.hpp"
#include "ntn_link_budget.hpp"
#include "opencl_leo_dsp.hpp"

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

    // Normalização de potência unitária dos 3 perfis TDL.
    ntn::NtnTdlDFader fader(0x99u);
    std::array<int, 4> d{};
    for (auto prof : {ntn::TdlProfile::NtnTdlD, ntn::TdlProfile::NtnTdlA, ntn::TdlProfile::NtnTdlC}) {
        const auto taps = fader.step_profile(0.01, prof, 8.0, 12000.0, 30.72e6, 250.0, d);
        double pwr = 0.0;
        for (const auto& h : taps) pwr += std::norm(h);
        EXPECT_NEAR(pwr, 1.0, 1e-4);
        EXPECT_LT(d[0], d[1]);
        EXPECT_LT(d[1], d[2]);
        EXPECT_LT(d[2], d[3]);
    }
}

TEST(Tr38811ProfilesTest, CpuVsOpenClParityWideband) {
    if (!ntn::OpenCLLeoDsp::is_available()) {
        GTEST_SKIP() << "OpenCL GPU unavailable in this environment";
    }
    const double srate = 30.72e6; // 20 MHz
    const std::size_t n = 4096;
    const std::size_t max_d = 1024;
    ntn::LeoChannelParams init{128.35, 18500.0, 0.72f, 0.0f};
    ntn::NtnTdlDFader fader(0x42u);
    std::array<int, 4> delays{};
    const auto taps = fader.step_profile(0.001, ntn::TdlProfile::NtnTdlA, -100.0, 18500.0, srate, 250.0, delays);

    ntn::DynamicLeoDsp cpu(srate, max_d, init);
    ntn::OpenCLLeoDsp gpu(srate, max_d, 8192, init, NTN_KERNEL_PATH);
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
}

} // namespace
