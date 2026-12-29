#include "dual_sat_mixer.hpp"
#include "dynamic_leo_dsp.hpp"
#include "opencl_leo_dsp.hpp"
#include "telemetry_subscriber.hpp"

#include <gtest/gtest.h>
#include <cmath>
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
