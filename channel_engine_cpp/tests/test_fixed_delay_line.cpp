#include "fixed_delay_line.hpp"

#include <gtest/gtest.h>
#include <vector>

TEST(FixedDelayLineTest, ZeroDelayIsPassthrough) {
    ntn::FixedDelayLine dl(0);
    std::vector<ntn::Cf32> in = {{1.0f, -1.0f}, {2.0f, 3.0f}, {-4.0f, 5.0f}};
    std::vector<ntn::Cf32> out(in.size());

    dl.process(in.data(), out.data(), in.size());

    EXPECT_EQ(dl.delay_samples(), 0u);
    EXPECT_EQ(dl.sample_slip(), 0u);
    EXPECT_EQ(out, in);
}

TEST(FixedDelayLineTest, ExactSampleDelayAcrossMultipleBlocks) {
    constexpr std::size_t kDelay = 19394; // 2.525200 ms @ 7.68 Msps
    constexpr std::size_t kBlock = 7680;  // 1 ms subframe @ 7.68 Msps
    constexpr std::size_t kTotal = 40000;

    ntn::FixedDelayLine dl(kDelay);
    std::vector<ntn::Cf32> input(kTotal);
    for (std::size_t i = 0; i < kTotal; ++i) {
        input[i] = {static_cast<float>(i + 1), static_cast<float>(-(static_cast<long>(i) + 1))};
    }

    std::vector<ntn::Cf32> output(kTotal);
    for (std::size_t offset = 0; offset < kTotal; offset += kBlock) {
        const std::size_t n = std::min(kBlock, kTotal - offset);
        dl.process(input.data() + offset, output.data() + offset, n);
    }

    EXPECT_EQ(dl.delay_samples(), kDelay);
    EXPECT_EQ(dl.sample_slip(), 0u);

    for (std::size_t i = 0; i < kDelay; ++i) {
        EXPECT_FLOAT_EQ(output[i].real(), 0.0f);
        EXPECT_FLOAT_EQ(output[i].imag(), 0.0f);
    }
    for (std::size_t i = kDelay; i < kTotal; ++i) {
        EXPECT_FLOAT_EQ(output[i].real(), input[i - kDelay].real());
        EXPECT_FLOAT_EQ(output[i].imag(), input[i - kDelay].imag());
    }
}
