#include "dual_sat_mixer.hpp"
#include "dynamic_leo_dsp.hpp"

#include <gtest/gtest.h>
#include <cmath>
#include <vector>

TEST(DualSatMixerTest, WeightsAlwaysRespectSafeSumInvariant) {
    // Ambos visíveis no cruzamento (FSPL idêntico -> w1=0.5, w2=0.5)
    auto w_eq = ntn::compute_safe_dl_weights(45.0, 158.0, 45.0, 158.0);
    EXPECT_LE(w_eq.w1 + w_eq.w2, 1.0f + 1e-6f);
    EXPECT_NEAR(w_eq.w1, 0.5f, 1e-4f);
    EXPECT_NEAR(w_eq.w2, 0.5f, 1e-4f);

    // Sat1 mais próximo/forte que Sat2
    auto w_s1 = ntn::compute_safe_dl_weights(70.0, 155.0, 25.0, 161.0);
    EXPECT_LE(w_s1.w1 + w_s1.w2, 1.0f + 1e-6f);
    EXPECT_GT(w_s1.w1, w_s1.w2);

    // Apenas Sat2 visível
    auto w_s2 = ntn::compute_safe_dl_weights(10.0, 165.0, 50.0, 157.0);
    EXPECT_FLOAT_EQ(w_s2.w1, 0.0f);
    EXPECT_FLOAT_EQ(w_s2.w2, 1.0f);

    // Nenhum visível
    auto w_none = ntn::compute_safe_dl_weights(5.0, 170.0, 8.0, 168.0);
    EXPECT_FLOAT_EQ(w_none.w1, 0.0f);
    EXPECT_FLOAT_EQ(w_none.w2, 0.0f);
}

TEST(DualSatMixerTest, MixesTwoCarriersWithoutClipping) {
    constexpr std::size_t kCount = 7680;
    std::vector<ntn::Cf32> s1(kCount, {1.0f, 0.0f});
    std::vector<ntn::Cf32> s2(kCount, {0.0f, 1.0f});
    std::vector<ntn::Cf32> out(kCount);

    // Mesmo se pesos de entrada somarem > 1.0, o mixer normaliza para não saturar a FFT.
    ntn::mix_dual_sat_dl(s1.data(), s2.data(), out.data(), kCount, {0.8f, 0.8f});
    for (const auto& sample : out) {
        EXPECT_NEAR(sample.real(), 0.5f, 1e-5f);
        EXPECT_NEAR(sample.imag(), 0.5f, 1e-5f);
        EXPECT_LE(std::abs(sample), 1.0f + 1e-6f);
    }
}

TEST(DualSatMixerTest, IndependentDspBranchesAndZeroSlip) {
    constexpr double kSrate = 7.68e6;
    constexpr std::size_t kCount = 7680;
    ntn::DynamicLeoDsp dsp1(kSrate, 30000, {15000.25, +15000.0, 1.0f, 0.0f});
    ntn::DynamicLeoDsp dsp2(kSrate, 30000, {22000.75, -15000.0, 1.0f, 0.0f});

    std::vector<ntn::Cf32> ul_in(kCount, {0.5f, -0.5f});
    std::vector<ntn::Cf32> ul_out1(kCount), ul_out2(kCount);
    dsp1.process(ul_in.data(), ul_out1.data(), kCount);
    dsp2.process(ul_in.data(), ul_out2.data(), kCount);

    EXPECT_EQ(dsp1.sample_slip(), 0u);
    EXPECT_EQ(dsp2.sample_slip(), 0u);
}

TEST(DualSatMixerTest, HandoverGainProfileCrossesThresholdSafely) {
    const auto w_start = ntn::compute_ho_profile_weights(0.0, 12.0, 16.0);
    EXPECT_NEAR(w_start.w1, 0.85f, 1e-5f);
    EXPECT_NEAR(w_start.w2, 0.15f, 1e-5f);
    EXPECT_LE(w_start.w1 + w_start.w2, 1.0f + 1e-6f);

    const auto w_mid = ntn::compute_ho_profile_weights(20.0, 12.0, 16.0);
    EXPECT_NEAR(w_mid.w1, 0.50f, 1e-5f);
    EXPECT_NEAR(w_mid.w2, 0.50f, 1e-5f);
    EXPECT_LE(w_mid.w1 + w_mid.w2, 1.0f + 1e-6f);

    const auto w_end = ntn::compute_ho_profile_weights(30.0, 12.0, 16.0);
    EXPECT_NEAR(w_end.w1, 0.15f, 1e-5f);
    EXPECT_NEAR(w_end.w2, 0.85f, 1e-5f);
    EXPECT_LE(w_end.w1 + w_end.w2, 1.0f + 1e-6f);

    // Verifica diferença >= 15 dB em favor do satélite alvo pós-rampa (supera Event A3 = 3 dB).
    const double delta_db = 20.0 * std::log10(static_cast<double>(w_end.w2) / static_cast<double>(w_end.w1));
    EXPECT_GT(delta_db, 14.0);
}
