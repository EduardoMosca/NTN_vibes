#include "dynamic_leo_dsp.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ntn {
namespace {
constexpr double kTwoPi = 6.28318530717958647692;
} // namespace

DynamicLeoDsp::DynamicLeoDsp(double srate_hz,
                             std::size_t max_delay_samples,
                             const LeoChannelParams& initial_params)
    : srate_hz_(srate_hz),
      ring_size_(max_delay_samples + 32),
      ring_(ring_size_, Cf32{0.0f, 0.0f}),
      current_(initial_params),
      target_(initial_params) {
    if (current_.delay_samples < 0.0) {
        current_.delay_samples = 0.0;
    }
}

void DynamicLeoDsp::set_target_params(const LeoChannelParams& target, std::size_t ramp_samples) {
    target_ = target;
    target_.delay_samples = std::clamp(target_.delay_samples, 0.0, static_cast<double>(ring_size_ - 16));
    current_.noise_std = target_.noise_std;
    current_.tdl_enabled = target_.tdl_enabled;
    current_.tdl_taps = target_.tdl_taps;
    current_.tdl_delays = target_.tdl_delays;
    if (ramp_samples == 0) {
        current_ = target_;
        delay_step_ = 0.0;
        doppler_step_ = 0.0;
        gain_step_ = 0.0f;
        ramp_remaining_ = 0;
        return;
    }
    const double inv = 1.0 / static_cast<double>(ramp_samples);
    delay_step_ = (target_.delay_samples - current_.delay_samples) * inv;
    doppler_step_ = (target_.doppler_hz - current_.doppler_hz) * inv;
    gain_step_ = (target_.gain_linear - current_.gain_linear) * static_cast<float>(inv);
    ramp_remaining_ = ramp_samples;
}

void DynamicLeoDsp::update_fast_params(float noise_std,
                                       bool tdl_enabled,
                                       const std::array<Cf32, 4>& tdl_taps,
                                       const std::array<int, 4>& tdl_delays) {
    current_.noise_std = noise_std;
    target_.noise_std = noise_std;
    current_.tdl_enabled = tdl_enabled;
    target_.tdl_enabled = tdl_enabled;
    current_.tdl_taps = tdl_taps;
    target_.tdl_taps = tdl_taps;
    current_.tdl_delays = tdl_delays;
    target_.tdl_delays = tdl_delays;
}

float DynamicLeoDsp::next_gaussian() {
    auto next_u = [this]() -> float {
        std::uint32_t x = rng_state_;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        rng_state_ = x;
        return (static_cast<float>(x & 0x00FFFFFFu) + 0.5f) * (1.0f / 16777216.0f);
    };
    const float u1 = std::max(next_u(), 1.0e-7f);
    const float u2 = next_u();
    return std::sqrt(-2.0f * std::log(u1)) * std::cos(static_cast<float>(kTwoPi) * u2);
}

void DynamicLeoDsp::process(const Cf32* in, Cf32* out, std::size_t count) {
    if (count == 0) {
        return;
    }
    const Cf32* src = in;
    if (in == out) {
        tmp_in_.resize(count);
        std::memcpy(tmp_in_.data(), in, count * sizeof(Cf32));
        src = tmp_in_.data();
    }

    const double inv_srate = 1.0 / srate_hz_;
    const std::ptrdiff_t rs = static_cast<std::ptrdiff_t>(ring_size_);

    for (std::size_t i = 0; i < count; ++i) {
        ring_[write_idx_] = src[i];

        const double delay = std::clamp(current_.delay_samples, 0.0, static_cast<double>(ring_size_ - 16));
        const double d_floor = std::floor(delay);
        const float mu = static_cast<float>(delay - d_floor);
        const std::ptrdiff_t d_int = static_cast<std::ptrdiff_t>(d_floor);

        // Índice de leitura fracionário cúbico (Farrow 4 taps) sem sample slip.
        // Quando delay == D (inteiro), mu == 0 e retorna exatamente ring_[write_idx_ - D].
        const std::ptrdiff_t r0 = static_cast<std::ptrdiff_t>(write_idx_) - d_int;
        auto wrap = [rs](std::ptrdiff_t idx) -> std::size_t {
            idx %= rs;
            if (idx < 0) idx += rs;
            return static_cast<std::size_t>(idx);
        };

        const Cf32 xm1 = ring_[wrap(r0 + 1)];
        const Cf32 x0  = ring_[wrap(r0)];
        const Cf32 x1  = ring_[wrap(r0 - 1)];
        const Cf32 x2  = ring_[wrap(r0 - 2)];

        // Polinômio de Lagrange 4-taps (forma de Horner / estrutura de Farrow).
        const Cf32 c0 = x0;
        const Cf32 c1 = (-1.0f / 3.0f) * xm1 - 0.5f * x0 + x1 - (1.0f / 6.0f) * x2;
        const Cf32 c2 = 0.5f * xm1 - x0 + 0.5f * x1;
        const Cf32 c3 = (-1.0f / 6.0f) * xm1 + 0.5f * x0 - 0.5f * x1 + (1.0f / 6.0f) * x2;
        Cf32 sample = ((c3 * mu + c2) * mu + c1) * mu + c0;

        if (current_.tdl_enabled) {
            Cf32 acc = sample * current_.tdl_taps[0];
            for (std::size_t k = 1; k < 4; ++k) {
                const std::ptrdiff_t rk = r0 - current_.tdl_delays[k];
                const Cf32 tk = (1.0f - mu) * ring_[wrap(rk)] + mu * ring_[wrap(rk - 1)];
                acc += tk * current_.tdl_taps[k];
            }
            sample = acc;
        }

        // Rotator de fase Doppler contínuo em double.
        const Cf32 rot{static_cast<float>(std::cos(phase_rad_)),
                       static_cast<float>(std::sin(phase_rad_))};
        sample *= rot;
        sample *= current_.gain_linear;

        if (current_.noise_std > 0.0f) {
            sample += Cf32{current_.noise_std * next_gaussian(),
                           current_.noise_std * next_gaussian()};
        }

        out[i] = sample;

        phase_rad_ += kTwoPi * current_.doppler_hz * inv_srate;
        if (phase_rad_ > kTwoPi) {
            phase_rad_ -= kTwoPi;
        } else if (phase_rad_ < -kTwoPi) {
            phase_rad_ += kTwoPi;
        }

        ++write_idx_;
        if (write_idx_ == ring_size_) {
            write_idx_ = 0;
        }

        if (ramp_remaining_ > 0) {
            current_.delay_samples += delay_step_;
            current_.doppler_hz += doppler_step_;
            current_.gain_linear += gain_step_;
            --ramp_remaining_;
            if (ramp_remaining_ == 0) {
                current_.delay_samples = target_.delay_samples;
                current_.doppler_hz = target_.doppler_hz;
                current_.gain_linear = target_.gain_linear;
            }
        }
    }
}

void DynamicLeoDsp::advance_phase_only(std::size_t count) {
    if (count == 0) {
        return;
    }
    const double dc = static_cast<double>(count);
    const double inv_srate = 1.0 / srate_hz_;
    const double f_step = (ramp_remaining_ > 0) ? doppler_step_ : 0.0;
    phase_rad_ += kTwoPi * inv_srate * (current_.doppler_hz * dc + 0.5 * f_step * dc * (dc - 1.0));
    phase_rad_ = std::fmod(phase_rad_, kTwoPi);

    if (ramp_remaining_ > count) {
        current_.delay_samples += delay_step_ * dc;
        current_.doppler_hz += doppler_step_ * dc;
        current_.gain_linear += gain_step_ * static_cast<float>(count);
        ramp_remaining_ -= count;
    } else if (ramp_remaining_ > 0) {
        current_.delay_samples = target_.delay_samples;
        current_.doppler_hz = target_.doppler_hz;
        current_.gain_linear = target_.gain_linear;
        ramp_remaining_ = 0;
    }
}

} // namespace ntn
