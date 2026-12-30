#pragma once

#include "i_channel_dsp.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ntn {

struct ExtrapolatedTelemetry {
    double delay_samples = 0.0;
    double doppler_hz = 0.0;
    std::size_t ramp_samples = 0;
};

/// Extrapola telemetria orbital 1 passo à frente para compensar o atraso inerente
/// da rampa linear [t_k, t_k + dt], evitando ta < 0 em órbitas descendentes.
/// Na primeira amostra (!has_prev), dá snap imediato (ramp_samples = 0).
inline ExtrapolatedTelemetry compute_zero_lag_target(double curr_delay_samples,
                                                     double curr_doppler_hz,
                                                     bool has_prev,
                                                     double prev_delay_samples,
                                                     double prev_doppler_hz,
                                                     double max_delay_samples,
                                                     double ta_margin_samples,
                                                     std::size_t nominal_ramp_samples) {
    if (!has_prev) {
        return {
            std::clamp(curr_delay_samples + ta_margin_samples, 0.0, max_delay_samples),
            curr_doppler_hz,
            0,
        };
    }
    const double d_delta = std::clamp(curr_delay_samples - prev_delay_samples, -500.0, 500.0);
    const double f_delta = std::clamp(curr_doppler_hz - prev_doppler_hz, -2000.0, 2000.0);
    return {
        std::clamp(curr_delay_samples + d_delta + ta_margin_samples, 0.0, max_delay_samples),
        curr_doppler_hz + f_delta,
        nominal_ramp_samples,
    };
}

struct LeoChannelParams {
    double delay_samples = 0.0;   // Atraso fracionário em amostras (>= 0)
    double doppler_hz = 0.0;      // Desvio Doppler instantâneo em Hz
    float gain_linear = 1.0f;     // Ganho linear relativo (ex.: FSPL normalizado ao ápice)
    float noise_std = 0.0f;       // Desvio-padrão AWGN por componente I/Q (0 = sem ruído)
    bool tdl_enabled = false;     // Filtro Rician 4-taps NTN-TDL-D (normalizado em potência)
    std::array<Cf32, 4> tdl_taps = {{{1.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}}};
    std::array<int, 4> tdl_delays = {{0, 2, 5, 9}};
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
    void update_fast_params(float noise_std,
                            bool tdl_enabled,
                            const std::array<Cf32, 4>& tdl_taps,
                            const std::array<int, 4>& tdl_delays = {{0, 2, 5, 9}});
    void set_rng_seed(std::uint32_t seed) { rng_state_ = (seed == 0u) ? 0x9E3779B9u : seed; }

    void process(const Cf32* in, Cf32* out, std::size_t count) override;
    void advance_phase_only(std::size_t count);
    std::size_t delay_samples() const override { return static_cast<std::size_t>(current_.delay_samples + 0.5); }
    double delay_samples_exact() const { return current_.delay_samples; }
    double doppler_hz() const { return current_.doppler_hz; }
    double phase_rad() const { return phase_rad_; }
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
