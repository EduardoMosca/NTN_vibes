#include "dynamic_leo_dsp.hpp"
#include "opencl_leo_dsp.hpp"

#include <gtest/gtest.h>
#include <cmath>
#include <vector>

TEST(DynamicLeoDspTest, FractionalDelayImpulseAndZeroSlip) {
    constexpr double kSrate = 7.68e6;
    constexpr std::size_t kTotal = 200;
    constexpr double kDelay = 25.5;

    ntn::LeoChannelParams p{kDelay, 0.0, 1.0f, 0.0f};
    ntn::DynamicLeoDsp dsp(kSrate, 100, p);

    std::vector<ntn::Cf32> in(kTotal, {0.0f, 0.0f});
    std::vector<ntn::Cf32> out(kTotal, {0.0f, 0.0f});
    in[10] = {1.0f, 0.0f};

    dsp.process(in.data(), out.data(), in.size());

    EXPECT_EQ(dsp.sample_slip(), 0u);
    // Com atraso 25.5 e impulso em 10, o pico interpolado se divide entre 35 e 36.
    EXPECT_GT(out[35].real(), 0.45f);
    EXPECT_GT(out[36].real(), 0.45f);
}

TEST(DynamicLeoDspTest, ContinuousDopplerPhaseAcrossBlocks) {
    constexpr double kSrate = 7.68e6;
    constexpr double kDoppler = 25000.0;
    constexpr std::size_t kBlock = 7680;
    constexpr std::size_t kBlocks = 4;
    constexpr std::size_t kTotal = kBlock * kBlocks;

    ntn::LeoChannelParams p{10.0, kDoppler, 1.0f, 0.0f};
    ntn::DynamicLeoDsp dsp(kSrate, 100, p);

    std::vector<ntn::Cf32> in(kTotal, {1.0f, 0.0f});
    std::vector<ntn::Cf32> out(kTotal, {0.0f, 0.0f});

    for (std::size_t b = 0; b < kBlocks; ++b) {
        dsp.process(in.data() + b * kBlock, out.data() + b * kBlock, kBlock);
    }

    EXPECT_EQ(dsp.sample_slip(), 0u);
    const double expected_dphase = 2.0 * M_PI * kDoppler / kSrate;
    // Verifica continuidade de fase exatamente na fronteira entre blocos (sem salto).
    for (std::size_t b = 1; b < kBlocks; ++b) {
        const std::size_t idx = b * kBlock;
        const ntn::Cf32 prod = out[idx] * std::conj(out[idx - 1]);
        const double measured_dphase = std::atan2(prod.imag(), prod.real());
        EXPECT_NEAR(measured_dphase, expected_dphase, 1e-4);
    }
}

#ifdef NTN_HAS_OPENCL
TEST(DynamicLeoDspTest, CpuVsOpenClParity) {
    if (!ntn::OpenCLLeoDsp::is_available()) {
        GTEST_SKIP() << "OpenCL GPU device not available in this environment";
    }
    constexpr double kSrate = 7.68e6;
    constexpr std::size_t kBlock = 7680;
    constexpr std::size_t kMaxDelay = 30000;
    ntn::LeoChannelParams p{19394.37, 22876.4, 0.85f, 0.0f};

    ntn::DynamicLeoDsp cpu(kSrate, kMaxDelay, p);
    ntn::OpenCLLeoDsp gpu(kSrate, kMaxDelay, kBlock, p, NTN_KERNEL_PATH);

    std::vector<ntn::Cf32> in(kBlock);
    for (std::size_t i = 0; i < kBlock; ++i) {
        in[i] = {std::sin(0.05f * static_cast<float>(i)), std::cos(0.03f * static_cast<float>(i))};
    }

    std::vector<ntn::Cf32> out_cpu(kBlock), out_gpu(kBlock);
    for (int iter = 0; iter < 5; ++iter) {
        cpu.process(in.data(), out_cpu.data(), kBlock);
        gpu.process(in.data(), out_gpu.data(), kBlock);
    }

    double err_sq = 0.0;
    for (std::size_t i = 0; i < kBlock; ++i) {
        const auto d = out_cpu[i] - out_gpu[i];
        err_sq += static_cast<double>(std::norm(d));
    }
    const double rms = std::sqrt(err_sq / static_cast<double>(kBlock));
    EXPECT_LT(rms, 1e-3);
}

TEST(DynamicLeoDspTest, OpenClHandlesOversizedBlocksViaChunking) {
    if (!ntn::OpenCLLeoDsp::is_available()) {
        GTEST_SKIP() << "OpenCL GPU device not available in this environment";
    }
    constexpr double kSrate = 7.68e6;
    constexpr std::size_t kMaxBlock = 4096;
    constexpr std::size_t kOversized = 18000; // > 4x max_block_samples
    constexpr std::size_t kMaxDelay = 30000;
    ntn::LeoChannelParams p{1000.25, 19500.0, 0.9f, 0.0f};

    ntn::DynamicLeoDsp cpu(kSrate, kMaxDelay, p);
    ntn::OpenCLLeoDsp gpu(kSrate, kMaxDelay, kMaxBlock, p, NTN_KERNEL_PATH);

    std::vector<ntn::Cf32> in(kOversized);
    for (std::size_t i = 0; i < kOversized; ++i) {
        in[i] = {std::sin(0.04f * static_cast<float>(i)), std::cos(0.02f * static_cast<float>(i))};
    }

    std::vector<ntn::Cf32> out_cpu(kOversized), out_gpu(kOversized);
    ASSERT_NO_THROW(gpu.process(in.data(), out_gpu.data(), kOversized));
    cpu.process(in.data(), out_cpu.data(), kOversized);

    double err_sq = 0.0;
    for (std::size_t i = 0; i < kOversized; ++i) {
        err_sq += static_cast<double>(std::norm(out_cpu[i] - out_gpu[i]));
    }
    EXPECT_LT(std::sqrt(err_sq / static_cast<double>(kOversized)), 1e-3);
    EXPECT_EQ(gpu.sample_slip(), 0u);
}

TEST(DynamicLeoDspTest, CpuVsOpenClTdlDParity) {
    if (!ntn::OpenCLLeoDsp::is_available()) {
        GTEST_SKIP() << "OpenCL GPU device not available in this environment";
    }
    constexpr double kSrate = 7.68e6;
    constexpr std::size_t kBlock = 7680;
    constexpr std::size_t kMaxDelay = 30000;
    ntn::LeoChannelParams p{19394.37, 22876.4, 0.85f, 0.0f};
    p.tdl_enabled = true;
    p.tdl_delays = {{0, 2, 5, 9}};
    p.tdl_taps = {{{0.85f, 0.12f}, {-0.25f, 0.20f}, {0.18f, -0.15f}, {-0.10f, 0.11f}}};

    ntn::DynamicLeoDsp cpu(kSrate, kMaxDelay, p);
    ntn::OpenCLLeoDsp gpu(kSrate, kMaxDelay, kBlock, p, NTN_KERNEL_PATH);

    std::vector<ntn::Cf32> in(kBlock);
    for (std::size_t i = 0; i < kBlock; ++i) {
        in[i] = {std::sin(0.05f * static_cast<float>(i)), std::cos(0.03f * static_cast<float>(i))};
    }

    std::vector<ntn::Cf32> out_cpu(kBlock), out_gpu(kBlock);
    for (int iter = 0; iter < 5; ++iter) {
        cpu.process(in.data(), out_cpu.data(), kBlock);
        gpu.process(in.data(), out_gpu.data(), kBlock);
    }

    double err_sq = 0.0;
    for (std::size_t i = 0; i < kBlock; ++i) {
        err_sq += static_cast<double>(std::norm(out_cpu[i] - out_gpu[i]));
    }
    const double rms = std::sqrt(err_sq / static_cast<double>(kBlock));
    EXPECT_LT(rms, 1e-3);
    EXPECT_EQ(gpu.sample_slip(), 0u);
}
#endif
