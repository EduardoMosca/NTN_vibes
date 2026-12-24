#pragma once

#include "i_channel_dsp.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace ntn {

struct LeoChannelParams {
    double delay_samples = 0.0;   // Atraso fracionário em amostras (>= 0)
    double doppler_hz = 0.0;      // Desvio Doppler instantâneo em Hz
    float gain_linear = 1.0f;     // Ganho linear relativo (ex.: FSPL normalizado ao ápice)
    float noise_std = 0.0f;       // Desvio-padrão AWGN por componente I/Q (0 = sem ruído)
};

/// Motor DSP LEO dinâmico (referência CPU):
///   - Ring buffer circular com interpolação fracionária cúbica de Farrow (4 taps)
///     sem descartar ou duplicar amostras (sample_slip == 0).
///   - Rampa linear interna de delay/Doppler/ganho entre amostras de telemetria.
///   - Rotator de fase Doppler contínuo com acumulador em double.
///   - Ganho relativo (FSPL) e AWGN opcional (xorshift32 + Box-Muller).
class DynamicLeoDsp final : public IChannelDsp {
public:
    DynamicLeoDsp(double srate_hz,
                  std::size_t max_delay_samples,
                  const LeoChannelParams& initial_params);

    void set_target_params(const LeoChannelParams& target, std::size_t ramp_samples = 76800);

    void process(const Cf32* in, Cf32* out, std::size_t count) override;
    std::size_t delay_samples() const override { return static_cast<std::size_t>(current_.delay_samples + 0.5); }
    double delay_samples_exact() const { return current_.delay_samples; }
    double doppler_hz() const { return current_.doppler_hz; }
    std::size_t sample_slip() const override { return 0; }

private:
    float next_gaussian();

    double srate_hz_;
    std::size_t ring_size_;
    std::size_t write_idx_ = 0;
    std::vector<Cf32> ring_;
    std::vector<Cf32> tmp_in_;

    LeoChannelParams current_;
    LeoChannelParams target_;
    double delay_step_ = 0.0;
    double doppler_step_ = 0.0;
    float gain_step_ = 0.0f;
    std::size_t ramp_remaining_ = 0;

    double phase_rad_ = 0.0;
    std::uint32_t rng_state_ = 0x9E3779B9u;
};

} // namespace ntn
