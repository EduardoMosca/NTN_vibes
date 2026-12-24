#include "fixed_delay_line.hpp"

#include <cstring>

namespace ntn {

FixedDelayLine::FixedDelayLine(std::size_t delay_samples)
    : delay_(delay_samples), ring_(delay_samples, Cf32{0.0f, 0.0f}) {}

void FixedDelayLine::process(const Cf32* in, Cf32* out, std::size_t count) {
    if (count == 0) {
        return;
    }
    if (delay_ == 0) {
        if (in != out) {
            std::memcpy(out, in, count * sizeof(Cf32));
        }
        return;
    }

    for (std::size_t i = 0; i < count; ++i) {
        const Cf32 incoming = in[i];
        out[i] = ring_[write_idx_];
        ring_[write_idx_] = incoming;
        ++write_idx_;
        if (write_idx_ == delay_) {
            write_idx_ = 0;
        }
    }
}

} // namespace ntn
