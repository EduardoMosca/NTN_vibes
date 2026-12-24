#pragma once

#include "i_channel_dsp.hpp"

#include <cstddef>
#include <vector>

namespace ntn {

/// Linha de atraso fixa sample-exact baseada em ring buffer circular (cf32).
/// Não descarta amostras e mantém sample_slip == 0.
class FixedDelayLine final : public IChannelDsp {
public:
    explicit FixedDelayLine(std::size_t delay_samples);

    void process(const Cf32* in, Cf32* out, std::size_t count) override;
    std::size_t delay_samples() const override { return delay_; }
    std::size_t sample_slip() const override { return 0; }

private:
    std::size_t delay_;
    std::size_t write_idx_ = 0;
    std::vector<Cf32> ring_;
};

} // namespace ntn
