#include "dynamic_leo_dsp.hpp"
#include "ntn_link_budget.hpp"

#include <gtest/gtest.h>
#include <cmath>
#include <vector>

TEST(NtnLinkBudgetTest, ProfileLossMonotonicityAndValues) {
    ntn::NtnLinkBudgetConfig cfg;
    cfg.enabled = true;
    cfg.snr_zenith_db = 15.0;
    cfg.altitude_m = 600000.0;

    cfg.ntn_profile = ntn::NtnProfile::Clean;
    const auto c90 = ntn::evaluate_ntn_link_budget(90.0, 0.0, cfg);
    const auto c20 = ntn::evaluate_ntn_link_budget(20.0, 0.0, cfg);
    EXPECT_NEAR(c90.loss_atm_clutter_db, 0.04, 1e-3);
    EXPECT_NEAR(c90.delta_fspl_db, 0.0, 1e-3);
    EXPECT_GT(c20.excess_loss_db, c90.excess_loss_db);
    EXPECT_LT(c20.snr_eff_db, c90.snr_eff_db);

    cfg.ntn_profile = ntn::NtnProfile::Rural;
    const auto r90 = ntn::evaluate_ntn_link_budget(90.0, 0.0, cfg);
    const auto r20 = ntn::evaluate_ntn_link_budget(20.0, 0.0, cfg);
    EXPECT_NEAR(r90.loss_atm_clutter_db, 0.10, 1e-3);
    EXPECT_GT(r20.loss_atm_clutter_db, 4.0);
    EXPECT_LT(r20.loss_atm_clutter_db, 5.2);
    EXPECT_NEAR(r90.k_factor_db, 11.0, 1e-3);
    EXPECT_NEAR(r20.k_factor_db, 4.0, 1e-3);

    cfg.ntn_profile = ntn::NtnProfile::Suburban;
    const auto s90 = ntn::evaluate_ntn_link_budget(90.0, 0.0, cfg);
    const auto s20 = ntn::evaluate_ntn_link_budget(20.0, 0.0, cfg);
    EXPECT_NEAR(s90.loss_atm_clutter_db, 0.20, 1e-3);
    EXPECT_GT(s20.loss_atm_clutter_db, 7.0);
    EXPECT_LT(s20.loss_atm_clutter_db, 8.2);
    EXPECT_GT(s20.excess_loss_db, r20.excess_loss_db);
    EXPECT_GT(r20.excess_loss_db, c20.excess_loss_db);
    EXPECT_LT(s20.gain_linear, r20.gain_linear);
    EXPECT_LT(r20.gain_linear, c20.gain_linear);
}

TEST(NtnLinkBudgetTest, ActiveSymbolRmsIgnoresSilenceAndMatchesSnr) {
    ntn::ActiveSymbolRmsTracker tracker(548);
    std::vector<ntn::Cf32> silence(7680, {0.0f, 0.0f});
    tracker.update(silence.data(), silence.size());
    EXPECT_FALSE(tracker.initialized());
    EXPECT_EQ(tracker.zenith_noise_std(15.0, 0.5), 0.0f);

    // 1 símbolo ativo de amplitude A=0.2 (potência média 0.04) em meio ao silêncio.
    std::vector<ntn::Cf32> block(7680, {0.0f, 0.0f});
    for (std::size_t i = 548; i < 1096; ++i) {
        const float ph = static_cast<float>(i) * 0.2f;
        block[i] = {0.2f * std::cos(ph), 0.2f * std::sin(ph)};
    }
    tracker.update(block.data(), block.size());
    ASSERT_TRUE(tracker.initialized());
    EXPECT_NEAR(tracker.ref_power(), 0.04, 1e-4);

    // Com occ_factor = 0.5 -> e_re = 0.08. Para SNR = 10 dB (10x), var_total = 0.008 -> sigma_iq = sqrt(0.004).
    const float sigma = tracker.zenith_noise_std(10.0, 0.5);
    EXPECT_NEAR(sigma, std::sqrt(0.004f), 1e-4f);

    // Silêncio subsequente não derruba a referência.
    tracker.update(silence.data(), silence.size());
    EXPECT_NEAR(tracker.ref_power(), 0.04, 1e-4);
}

TEST(NtnLinkBudgetTest, TdlDFaderUnitPowerAndElevationDependentK) {
    ntn::NtnTdlDFader fader(42u);
    for (int step = 0; step < 50; ++step) {
        const auto h_high = fader.step(0.001, 11.0, 5000.0);
        double pwr = 0.0;
        for (const auto& c : h_high) {
            pwr += static_cast<double>(std::norm(c));
        }
        EXPECT_NEAR(pwr, 1.0, 1e-5);
    }

    // Fator K alto (11 dB) deve concentrar muito mais potência no tap 0 (LOS) do que K baixo (4 dB).
    ntn::NtnTdlDFader f_hi(99u);
    ntn::NtnTdlDFader f_lo(99u);
    double p0_hi = 0.0;
    double p0_lo = 0.0;
    for (int i = 0; i < 40; ++i) {
        p0_hi += std::norm(f_hi.step(0.01, 11.0, 20000.0)[0]);
        p0_lo += std::norm(f_lo.step(0.01, 4.0, 20000.0)[0]);
    }
    EXPECT_GT(p0_hi, p0_lo);
}

TEST(NtnLinkBudgetTest, ZeroLagTelemetryExtrapolation) {
    constexpr double kMaxDelay = 92160.0;
    constexpr std::size_t kNominalRamp = 768000;
    constexpr double kMargin = 23.04; // 3.0 us @ 7.68 Msps

    // 1. Primeira amostra: snap imediato (ramp_samples == 0) + margem TA.
    const auto first = ntn::compute_zero_lag_target(
        20000.0, -24000.0, false, 0.0, 0.0, kMaxDelay, kMargin, kNominalRamp);
    EXPECT_EQ(first.ramp_samples, 0u);
    EXPECT_NEAR(first.delay_samples, 20000.0 + kMargin, 1e-6);
    EXPECT_NEAR(first.doppler_hz, -24000.0, 1e-6);

    // 2. Órbita descendente (delay subindo): extrapola 1 passo para frente + margem.
    const auto desc = ntn::compute_zero_lag_target(
        20120.0, -24150.0, true, 20000.0, -24000.0, kMaxDelay, kMargin, kNominalRamp);
    EXPECT_EQ(desc.ramp_samples, kNominalRamp);
    EXPECT_NEAR(desc.delay_samples, 20240.0 + kMargin, 1e-6);
    EXPECT_NEAR(desc.doppler_hz, -24300.0, 1e-6);
    // Ponto médio da rampa [curr, target] nunca fica abaixo da efeméride (curr + 0.5*delta).
    const double mid = 0.5 * (20000.0 + kMargin + desc.delay_samples);
    EXPECT_GE(mid, 20120.0 + kMargin - 1e-6);

    // 3. Clamping seguro em [0, max_delay_samples] e limitação de deltas anômalos.
    const auto clamped_hi = ntn::compute_zero_lag_target(
        kMaxDelay - 10.0, -30000.0, true, kMaxDelay - 2000.0, -20000.0, kMaxDelay, kMargin, kNominalRamp);
    EXPECT_DOUBLE_EQ(clamped_hi.delay_samples, kMaxDelay);
    EXPECT_NEAR(clamped_hi.doppler_hz, -32000.0, 1e-6);

    const auto clamped_lo = ntn::compute_zero_lag_target(
        5.0, 10000.0, true, 2000.0, 0.0, kMaxDelay, 0.0, kNominalRamp);
    EXPECT_DOUBLE_EQ(clamped_lo.delay_samples, 0.0);
    EXPECT_NEAR(clamped_lo.doppler_hz, 12000.0, 1e-6);
}
