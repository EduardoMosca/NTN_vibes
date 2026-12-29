#include "dual_sat_mixer.hpp"
#include "dynamic_leo_dsp.hpp"
#include "opencl_leo_dsp.hpp"
#include "telemetry_subscriber.hpp"

#include <gtest/gtest.h>
#include <cmath>
#include <limits>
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

TEST(DualSatMixerTest, ConstellationThreeSatHandoverSequenceAndParity) {
    // 1. Valida parsing JSON com objetos aninhados ephemeris_ecef para sat2 e sat3.
    const std::string json = R"({
      "seq": 42, "epoch_ms": 1700000000000,
      "serving_satellite": {
        "ephemeris_ecef": {"pos_x_m": 4700000, "pos_y_m": -4600000, "pos_z_m": -2100000, "vel_x_mps": 4200, "vel_y_mps": 1800, "vel_z_mps": 5500},
        "link_metrics": {"elevation_deg": 54.0, "slant_range_m": 710000.0, "one_way_delay_us": 2368.3, "doppler_shift_dl_hz": -28000.0, "doppler_shift_ul_hz": -25500.0, "fspl_dl_db": 156.2}
      },
      "neighbor_satellites": [
        {
          "sat_id": "LEO-SAT-02",
          "ephemeris_ecef": {"pos_x_m": 4650000, "pos_y_m": -4650000, "pos_z_m": -2150000, "vel_x_mps": 4300, "vel_y_mps": 1700, "vel_z_mps": 5550},
          "elevation_deg": 62.0, "slant_range_m": 670000.0, "one_way_delay_us": 2234.9, "doppler_shift_dl_hz": -22600.0, "doppler_shift_ul_hz": -20600.0, "fspl_dl_db": 155.7
        },
        {
          "sat_id": "LEO-SAT-03",
          "ephemeris_ecef": {"pos_x_m": 4600000, "pos_y_m": -4700000, "pos_z_m": -2200000, "vel_x_mps": 4400, "vel_y_mps": 1600, "vel_z_mps": 5600},
          "elevation_deg": 70.0, "slant_range_m": 635000.0, "one_way_delay_us": 2118.1, "doppler_shift_dl_hz": -16200.0, "doppler_shift_ul_hz": -14800.0, "fspl_dl_db": 155.2
        }
      ]
    })";
    ntn::TelemetrySample tel;
    ASSERT_TRUE(ntn::parse_telemetry_json(json, tel));
    EXPECT_TRUE(tel.valid);
    EXPECT_TRUE(tel.has_sat2);
    EXPECT_TRUE(tel.has_sat3);
    EXPECT_NEAR(tel.elevation_deg, 54.0, 1e-3);
    EXPECT_NEAR(tel.sat2_elevation_deg, 62.0, 1e-3);
    EXPECT_NEAR(tel.sat3_elevation_deg, 70.0, 1e-3);
    EXPECT_NEAR(tel.sat3_one_way_delay_us, 2118.1, 1e-3);
    EXPECT_NEAR(tel.sat3_doppler_dl_hz, -16200.0, 1e-3);

    // 2. Valida transição sequencial (0.85,0.15,0) -> (0,0.85,0.15) -> (0,0.15,0.85).
    const auto s0 = ntn::compute_constellation_ho_weights(0, 0.0, 0.25);
    EXPECT_NEAR(s0.w1, 0.85f, 1e-5f);
    EXPECT_NEAR(s0.w2, 0.15f, 1e-5f);
    EXPECT_NEAR(s0.w3, 0.00f, 1e-5f);
    EXPECT_LE(s0.w1 + s0.w2 + s0.w3, 1.0f + 1e-6f);

    const auto s1_mid = ntn::compute_constellation_ho_weights(1, 0.125, 0.25);
    EXPECT_NEAR(s1_mid.w1, 0.425f, 1e-5f);
    EXPECT_NEAR(s1_mid.w2, 0.50f, 1e-5f);
    EXPECT_NEAR(s1_mid.w3, 0.075f, 1e-5f);
    EXPECT_LE(s1_mid.w1 + s1_mid.w2 + s1_mid.w3, 1.0f + 1e-6f);

    const auto s1_end = ntn::compute_constellation_ho_weights(1, 0.30, 0.25);
    EXPECT_NEAR(s1_end.w1, 0.00f, 1e-5f);
    EXPECT_NEAR(s1_end.w2, 0.85f, 1e-5f);
    EXPECT_NEAR(s1_end.w3, 0.15f, 1e-5f);

    const auto s2_end = ntn::compute_constellation_ho_weights(2, 0.30, 0.25);
    EXPECT_NEAR(s2_end.w1, 0.00f, 1e-5f);
    EXPECT_NEAR(s2_end.w2, 0.15f, 1e-5f);
    EXPECT_NEAR(s2_end.w3, 0.85f, 1e-5f);
    EXPECT_LE(s2_end.w1 + s2_end.w2 + s2_end.w3, 1.0f + 1e-6f);

    // 2b. Verifica que pesos zero ignoram completamente o buffer inativo (mesmo com NaN).
    {
        const float qnan = std::numeric_limits<float>::quiet_NaN();
        std::vector<ntn::Cf32> a(64, {0.4f, -0.2f});
        std::vector<ntn::Cf32> b(64, {-0.1f, 0.6f});
        std::vector<ntn::Cf32> bad(64, {qnan, qnan});
        std::vector<ntn::Cf32> mix(64);
        ntn::mix_tri_sat_dl(a.data(), b.data(), bad.data(), mix.data(), mix.size(), {0.85f, 0.15f, 0.0f});
        for (const auto& v : mix) {
            ASSERT_TRUE(std::isfinite(v.real()) && std::isfinite(v.imag()));
            EXPECT_NEAR(v.real(), 0.85f * 0.4f + 0.15f * (-0.1f), 1e-6f);
            EXPECT_NEAR(v.imag(), 0.85f * (-0.2f) + 0.15f * 0.6f, 1e-6f);
        }
        ntn::mix_tri_sat_dl(bad.data(), a.data(), b.data(), mix.data(), mix.size(), {0.0f, 0.85f, 0.15f});
        for (const auto& v : mix) {
            ASSERT_TRUE(std::isfinite(v.real()) && std::isfinite(v.imag()));
            EXPECT_NEAR(v.real(), 0.85f * 0.4f + 0.15f * (-0.1f), 1e-6f);
            EXPECT_NEAR(v.imag(), 0.85f * (-0.2f) + 0.15f * 0.6f, 1e-6f);
        }
    }

    // 3. Paridade CPU vs OpenCL (se disponível) em 3 ramos independentes + NTN-TDL-D + mixer 3-sat.
    constexpr double kSrate = 7.68e6;
    constexpr std::size_t kCount = 7680;
    const std::array<ntn::Cf32, 4> taps = {{{0.85f, 0.10f}, {0.30f, -0.15f}, {0.15f, 0.10f}, {0.05f, -0.05f}}};
    const ntn::LeoChannelParams p1{15000.25, -28000.0, 0.90f, 0.0f, true, taps, {{0, 2, 5, 9}}};
    const ntn::LeoChannelParams p2{14000.50, -22600.0, 0.95f, 0.0f, true, taps, {{0, 2, 5, 9}}};
    const ntn::LeoChannelParams p3{13000.75, -16200.0, 1.00f, 0.0f, true, taps, {{0, 2, 5, 9}}};

    std::vector<ntn::Cf32> in1(kCount), in2(kCount), in3(kCount);
    for (std::size_t i = 0; i < kCount; ++i) {
        const float t = static_cast<float>(i);
        in1[i] = {0.3f * std::cos(0.11f * t), 0.3f * std::sin(0.11f * t)};
        in2[i] = {0.3f * std::cos(0.17f * t), 0.3f * std::sin(0.17f * t)};
        in3[i] = {0.3f * std::cos(0.23f * t), 0.3f * std::sin(0.23f * t)};
    }

    ntn::DynamicLeoDsp c1(kSrate, 30000, p1), c2(kSrate, 30000, p2), c3(kSrate, 30000, p3);
    std::vector<ntn::Cf32> co1(kCount), co2(kCount), co3(kCount), cmix(kCount);
    c1.process(in1.data(), co1.data(), kCount);
    c2.process(in2.data(), co2.data(), kCount);
    c3.process(in3.data(), co3.data(), kCount);
    ntn::mix_tri_sat_dl(co1.data(), co2.data(), co3.data(), cmix.data(), kCount, s1_mid);
    EXPECT_EQ(c1.sample_slip() + c2.sample_slip() + c3.sample_slip(), 0u);

#ifdef NTN_HAS_OPENCL
    if (ntn::OpenCLLeoDsp::is_available()) {
        ntn::OpenCLLeoDsp g1(kSrate, 30000, 16384, p1, NTN_KERNEL_PATH);
        ntn::OpenCLLeoDsp g2(kSrate, 30000, 16384, p2, NTN_KERNEL_PATH);
        ntn::OpenCLLeoDsp g3(kSrate, 30000, 16384, p3, NTN_KERNEL_PATH);
        std::vector<ntn::Cf32> go1(kCount), go2(kCount), go3(kCount), gmix(kCount);
        g1.process(in1.data(), go1.data(), kCount);
        g2.process(in2.data(), go2.data(), kCount);
        g3.process(in3.data(), go3.data(), kCount);
        ntn::mix_tri_sat_dl(go1.data(), go2.data(), go3.data(), gmix.data(), kCount, s1_mid);
        EXPECT_EQ(g1.sample_slip() + g2.sample_slip() + g3.sample_slip(), 0u);

        double mse = 0.0;
        for (std::size_t i = 0; i < kCount; ++i) {
            const auto d = cmix[i] - gmix[i];
            mse += static_cast<double>(std::norm(d));
        }
        const double rms = std::sqrt(mse / static_cast<double>(kCount));
        EXPECT_LT(rms, 1e-3);
    }
#endif
}

TEST(DualSatMixerTest, N5ConstellationDynamicMaskingAndSatsArray) {
    // Marco 7: 5 satélites (3 visíveis: 1,2,3 + 2 relays ISL fora de visada: 4,5)
    const std::string json = R"({
      "seq": 7, "epoch_ms": 1700000007000,
      "sats": [
        {"id": "LEO-SAT-01", "index": 1, "pci": 1, "elev_deg": 54.0, "range_km": 710.0, "delay_us": 2368.3, "doppler_dl_hz": -28000.0, "doppler_ul_hz": -25500.0, "fspl_dl_db": 156.2, "visible": true},
        {"id": "LEO-SAT-02", "index": 2, "pci": 2, "elev_deg": 62.0, "range_km": 670.0, "delay_us": 2234.9, "doppler_dl_hz": -22600.0, "doppler_ul_hz": -20600.0, "fspl_dl_db": 155.7, "visible": true},
        {"id": "LEO-SAT-03", "index": 3, "pci": 3, "elev_deg": 70.0, "range_km": 635.0, "delay_us": 2118.1, "doppler_dl_hz": -16200.0, "doppler_ul_hz": -14800.0, "fspl_dl_db": 155.2, "visible": true},
        {"id": "LEO-SAT-04", "index": 4, "pci": 4, "elev_deg": -72.5, "range_km": 11500.0, "delay_us": 38360.0, "doppler_dl_hz": 5000.0, "doppler_ul_hz": 4500.0, "fspl_dl_db": 180.4, "visible": false},
        {"id": "LEO-SAT-05", "index": 5, "pci": 5, "elev_deg": -61.0, "range_km": 10900.0, "delay_us": 36358.0, "doppler_dl_hz": 4200.0, "doppler_ul_hz": 3900.0, "fspl_dl_db": 179.9, "visible": false}
      ]
    })";
    ntn::TelemetrySample tel;
    ASSERT_TRUE(ntn::parse_telemetry_json(json, tel));
    ASSERT_EQ(tel.sats.size(), 5u);
    EXPECT_TRUE(tel.sats[0].visible);
    EXPECT_TRUE(tel.sats[1].visible);
    EXPECT_TRUE(tel.sats[2].visible);
    EXPECT_FALSE(tel.sats[3].visible);
    EXPECT_FALSE(tel.sats[4].visible);
    EXPECT_NEAR(tel.sats[2].range_km, 635.0, 1e-3);
    EXPECT_NEAR(tel.sats[3].elev_deg, -72.5, 1e-3);

    // Pesos automáticos devem zerar estritamente os relays fora de visada e respeitar soma <= 1.0.
    const auto w_auto = ntn::compute_safe_nsat_dl_weights(tel.sats, 10.0);
    ASSERT_EQ(w_auto.size(), 5u);
    EXPECT_GT(w_auto[0], 0.0f);
    EXPECT_GT(w_auto[1], 0.0f);
    EXPECT_GT(w_auto[2], 0.0f);
    EXPECT_FLOAT_EQ(w_auto[3], 0.0f);
    EXPECT_FLOAT_EQ(w_auto[4], 0.0f);
    EXPECT_LE(w_auto[0] + w_auto[1] + w_auto[2] + w_auto[3] + w_auto[4], 1.0f + 1e-6f);

    // Cadeia HO [0,1,2] mantém relays [3,4] em zero em todos os estágios.
    const std::vector<int> chain = {0, 1, 2};
    const auto s0 = ntn::compute_nsat_ho_weights(5, chain, 0, 0.0, 0.25);
    const auto s1 = ntn::compute_nsat_ho_weights(5, chain, 1, 0.30, 0.25);
    const auto s2 = ntn::compute_nsat_ho_weights(5, chain, 2, 0.30, 0.25);
    EXPECT_NEAR(s0[0], 0.85f, 1e-5f);
    EXPECT_NEAR(s0[1], 0.15f, 1e-5f);
    EXPECT_FLOAT_EQ(s0[2], 0.0f);
    EXPECT_FLOAT_EQ(s0[3], 0.0f);
    EXPECT_FLOAT_EQ(s0[4], 0.0f);
    EXPECT_FLOAT_EQ(s1[0], 0.0f);
    EXPECT_NEAR(s1[1], 0.85f, 1e-5f);
    EXPECT_NEAR(s1[2], 0.15f, 1e-5f);
    EXPECT_FLOAT_EQ(s1[3], 0.0f);
    EXPECT_FLOAT_EQ(s1[4], 0.0f);
    EXPECT_FLOAT_EQ(s2[0], 0.0f);
    EXPECT_NEAR(s2[1], 0.15f, 1e-5f);
    EXPECT_NEAR(s2[2], 0.85f, 1e-5f);
    EXPECT_FLOAT_EQ(s2[3], 0.0f);
    EXPECT_FLOAT_EQ(s2[4], 0.0f);

    // Mixer N-sat ignora completamente buffers dos relays (mesmo com NaN) quando peso == 0.
    constexpr std::size_t kN = 128;
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    std::vector<ntn::Cf32> b0(kN, {0.2f, -0.1f});
    std::vector<ntn::Cf32> b1(kN, {-0.3f, 0.4f});
    std::vector<ntn::Cf32> b2(kN, {0.5f, 0.2f});
    std::vector<ntn::Cf32> bad(kN, {qnan, qnan});
    std::vector<ntn::Cf32> out(kN);
    std::vector<const ntn::Cf32*> ptrs = {b0.data(), b1.data(), b2.data(), bad.data(), bad.data()};
    ntn::mix_nsat_dl(ptrs, s2, out.data(), kN);
    for (const auto& v : out) {
        ASSERT_TRUE(std::isfinite(v.real()) && std::isfinite(v.imag()));
        EXPECT_NEAR(v.real(), 0.15f * (-0.3f) + 0.85f * 0.5f, 1e-6f);
        EXPECT_NEAR(v.imag(), 0.15f * 0.4f + 0.85f * 0.2f, 1e-6f);
    }
}

TEST(DualSatMixerTest, FullTopologyPayloadParsingAndN5Parity) {
    // Formato JSON completo emitido por run_topology_mode() com serving_satellite,
    // neighbor_satellites e sats[] contendo pos_ecef/vel_ecef aninhados.
    const std::string json = R"({
      "schema_version": "1.0",
      "seq": 12,
      "timestamp_utc": "2026-12-29T15:00:00.000Z",
      "epoch_ms": 1798556400000,
      "simulation_mode": "LEO-CONSTELLATION",
      "ue_position_lla": {"latitude_deg": -21.1775, "longitude_deg": -47.8103, "altitude_m": 546.0},
      "serving_satellite": {
        "sat_id": "LEO-SAT-01",
        "norad_id": 99001,
        "gnb_ws_endpoint": "ws://10.99.0.11:8001",
        "ephemeris_ecef": {"pos_x_m": 4542269.6, "pos_y_m": -4757085.1, "pos_z_m": -2330734.6, "vel_x_mps": 4484.9, "vel_y_mps": 1596.1, "vel_z_mps": 5482.8},
        "link_metrics": {"slant_range_m": 649000.0, "elevation_deg": 66.99, "radial_velocity_mps": 2574.0, "one_way_delay_us": 2164.0, "doppler_shift_dl_hz": -18749.5, "doppler_shift_ul_hz": -17119.2, "fspl_dl_db": 155.47, "atmospheric_loss_db": 0.043, "channel_profile": "NTN-TDL-D", "isl_delay_ms": 12.5}
      },
      "neighbor_satellites": [
        {"sat_id": "LEO-SAT-02", "gnb_ws_endpoint": "ws://10.99.0.12:8001", "ephemeris_ecef": {"pos_x_m": 4500000.0, "pos_y_m": -4700000.0, "pos_z_m": -2400000.0, "vel_x_mps": 4400.0, "vel_y_mps": 1500.0, "vel_z_mps": 5500.0}, "elevation_deg": 76.15, "slant_range_m": 618000.0, "one_way_delay_us": 2063.0, "doppler_shift_dl_hz": -11414.0, "doppler_shift_ul_hz": -10421.0, "fspl_dl_db": 155.05},
        {"sat_id": "LEO-SAT-03", "gnb_ws_endpoint": "ws://10.99.0.13:8001", "ephemeris_ecef": {"pos_x_m": 4450000.0, "pos_y_m": -4650000.0, "pos_z_m": -2450000.0, "vel_x_mps": 4300.0, "vel_y_mps": 1400.0, "vel_z_mps": 5550.0}, "elevation_deg": 85.92, "slant_range_m": 603500.0, "one_way_delay_us": 2013.0, "doppler_shift_dl_hz": -3230.0, "doppler_shift_ul_hz": -2949.0, "fspl_dl_db": 154.84}
      ],
      "sats": [
        {"id": "LEO-SAT-01", "index": 1, "pci": 1, "elev_deg": 66.99, "range_km": 649.0, "delay_us": 2164.0, "doppler_dl_hz": -18749.5, "doppler_ul_hz": -17119.2, "fspl_dl_db": 155.47, "pos_ecef": [4542269.6, -4757085.1, -2330734.6], "vel_ecef": [4484.9, 1596.1, 5482.8], "visible": true},
        {"id": "LEO-SAT-02", "index": 2, "pci": 2, "elev_deg": 76.15, "range_km": 618.0, "delay_us": 2063.0, "doppler_dl_hz": -11414.0, "doppler_ul_hz": -10421.0, "fspl_dl_db": 155.05, "pos_ecef": [4500000.0, -4700000.0, -2400000.0], "vel_ecef": [4400.0, 1500.0, 5500.0], "visible": true},
        {"id": "LEO-SAT-03", "index": 3, "pci": 3, "elev_deg": 85.92, "range_km": 603.5, "delay_us": 2013.0, "doppler_dl_hz": -3230.0, "doppler_ul_hz": -2949.0, "fspl_dl_db": 154.84, "pos_ecef": [4450000.0, -4650000.0, -2450000.0], "vel_ecef": [4300.0, 1400.0, 5550.0], "visible": true},
        {"id": "LEO-SAT-04", "index": 4, "pci": 4, "elev_deg": -80.59, "range_km": 13100.0, "delay_us": 43697.0, "doppler_dl_hz": 1200.0, "doppler_ul_hz": 1095.0, "fspl_dl_db": 181.55, "pos_ecef": [-4200000.0, 4800000.0, 2600000.0], "vel_ecef": [-3900.0, -1400.0, -5600.0], "visible": false},
        {"id": "LEO-SAT-05", "index": 5, "pci": 5, "elev_deg": -76.24, "range_km": 13094.1, "delay_us": 43677.0, "doppler_dl_hz": 980.0, "doppler_ul_hz": 895.0, "fspl_dl_db": 181.54, "pos_ecef": [-4100000.0, 4700000.0, 2700000.0], "vel_ecef": [-3800.0, -1350.0, -5650.0], "visible": false}
      ]
    })";
    ntn::TelemetrySample tel;
    ASSERT_TRUE(ntn::parse_telemetry_json(json, tel));
    EXPECT_EQ(tel.seq, 12u);
    ASSERT_EQ(tel.sats.size(), 5u);
    EXPECT_NEAR(tel.sats[0].doppler_dl_hz, -18749.5, 1e-3);
    EXPECT_NEAR(tel.sats[1].delay_us, 2063.0, 1e-3);
    EXPECT_NEAR(tel.sats[2].doppler_ul_hz, -2949.0, 1e-3);
    EXPECT_FALSE(tel.sats[3].visible);
    EXPECT_FALSE(tel.sats[4].visible);

    // Paridade numérica exata (<= 1e-6) entre mix_tri_sat_dl (3 sats) e mix_nsat_dl (5 sats c/ 2 relays mascarados).
    constexpr std::size_t kN = 256;
    std::vector<ntn::Cf32> s1(kN), s2(kN), s3(kN), r4(kN, {99.0f, -99.0f}), r5(kN, {-77.0f, 77.0f});
    for (std::size_t i = 0; i < kN; ++i) {
        const float f = static_cast<float>(i) * 0.01f;
        s1[i] = {std::cos(f), std::sin(f)};
        s2[i] = {0.5f * std::cos(2.0f * f), -0.5f * std::sin(2.0f * f)};
        s3[i] = {-0.3f * std::sin(3.0f * f), 0.7f * std::cos(3.0f * f)};
    }
    const std::vector<int> chain = {0, 1, 2};
    const auto wn = ntn::compute_nsat_ho_weights(5, chain, 1, 0.10, 0.25);
    std::vector<ntn::Cf32> out3(kN), out5(kN);
    ntn::mix_tri_sat_dl(s1.data(), s2.data(), s3.data(), out3.data(), kN, {wn[0], wn[1], wn[2]});
    std::vector<const ntn::Cf32*> ptrs = {s1.data(), s2.data(), s3.data(), r4.data(), r5.data()};
    ntn::mix_nsat_dl(ptrs, wn, out5.data(), kN);
    for (std::size_t i = 0; i < kN; ++i) {
        EXPECT_NEAR(out5[i].real(), out3[i].real(), 1e-6f);
        EXPECT_NEAR(out5[i].imag(), out3[i].imag(), 1e-6f);
    }
}

TEST(DualSatMixerTest, N5MixWithNullRelayPointersAndNonContiguousRfSats) {
    // Valida mix_nsat_dl com ponteiros nullptr para relays desacoplados (--rf-sats),
    // tanto contíguos {0,1,2} quanto não-contíguos {0,2,4}.
    constexpr std::size_t kN = 128;
    std::vector<ntn::Cf32> b0(kN, {0.4f, -0.2f});
    std::vector<ntn::Cf32> b2(kN, {-0.1f, 0.5f});
    std::vector<ntn::Cf32> b4(kN, {0.6f, 0.3f});
    std::vector<ntn::Cf32> out(kN);

    const std::vector<const ntn::Cf32*> ptrs_contig = {b0.data(), b2.data(), b4.data(), nullptr, nullptr};
    const std::vector<float> w_contig = {0.85f, 0.15f, 0.0f, 0.0f, 0.0f};
    ntn::mix_nsat_dl(ptrs_contig, w_contig, out.data(), kN);
    for (const auto& v : out) {
        ASSERT_TRUE(std::isfinite(v.real()) && std::isfinite(v.imag()));
        EXPECT_NEAR(v.real(), 0.85f * 0.4f + 0.15f * (-0.1f), 1e-6f);
        EXPECT_NEAR(v.imag(), 0.85f * (-0.2f) + 0.15f * 0.5f, 1e-6f);
    }

    const std::vector<int> chain_nc = {0, 2, 4};
    const auto w_nc = ntn::compute_nsat_ho_weights(5, chain_nc, 1, 0.30, 0.25);
    const std::vector<const ntn::Cf32*> ptrs_nc = {b0.data(), nullptr, b2.data(), nullptr, b4.data()};
    EXPECT_FLOAT_EQ(w_nc[0], 0.0f);
    EXPECT_FLOAT_EQ(w_nc[1], 0.0f);
    EXPECT_NEAR(w_nc[2], 0.85f, 1e-5f);
    EXPECT_FLOAT_EQ(w_nc[3], 0.0f);
    EXPECT_NEAR(w_nc[4], 0.15f, 1e-5f);
    ntn::mix_nsat_dl(ptrs_nc, w_nc, out.data(), kN);
    for (const auto& v : out) {
        ASSERT_TRUE(std::isfinite(v.real()) && std::isfinite(v.imag()));
        EXPECT_NEAR(v.real(), 0.85f * (-0.1f) + 0.15f * 0.6f, 1e-6f);
        EXPECT_NEAR(v.imag(), 0.85f * 0.5f + 0.15f * 0.3f, 1e-6f);
    }
}
