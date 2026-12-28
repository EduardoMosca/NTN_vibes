#include "ntn_link_budget.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>

namespace ntn {
namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kTwoPi = 6.28318530717958647692;
constexpr double kEarthRadiusM = 6371000.0;

std::uint32_t xorshift32(std::uint32_t& state) {
    std::uint32_t x = state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    state = x;
    return x;
}
} // namespace

NtnProfile parse_ntn_profile(std::string_view s) {
    if (s == "clean") return NtnProfile::Clean;
    if (s == "rural") return NtnProfile::Rural;
    if (s == "suburban") return NtnProfile::Suburban;
    throw std::invalid_argument("Invalid --ntn-profile: " + std::string(s) + " (expected clean|rural|suburban)");
}

TdlProfile parse_tdl_profile(std::string_view s) {
    if (s == "none") return TdlProfile::None;
    if (s == "ntn-tdl-d") return TdlProfile::NtnTdlD;
    throw std::invalid_argument("Invalid --tdl-profile: " + std::string(s) + " (expected none|ntn-tdl-d)");
}

LinkBudgetEval evaluate_ntn_link_budget(double elevation_deg,
                                        double slant_range_m,
                                        const NtnLinkBudgetConfig& cfg) {
    const double elev = std::clamp(elevation_deg, 5.0, 90.0);
    const double s = std::sin(elev * kPi / 180.0);
    const double u = (1.0 / s) - 1.0;

    const double alt_m = std::max(cfg.altitude_m, 1.0);
    double range_m = slant_range_m;
    if (range_m <= 0.0) {
        const double re_s = kEarthRadiusM * s;
        range_m = std::sqrt(re_s * re_s + 2.0 * kEarthRadiusM * alt_m + alt_m * alt_m) - re_s;
    }
    range_m = std::max(range_m, alt_m);

    LinkBudgetEval eval;
    eval.delta_fspl_db = 20.0 * std::log10(range_m / alt_m);

    switch (cfg.ntn_profile) {
        case NtnProfile::Clean:
            eval.loss_atm_clutter_db = 0.04 / s;
            eval.k_factor_db = std::clamp(4.0 + 7.0 * (elev - 20.0) / 70.0, 4.0, 11.0);
            break;
        case NtnProfile::Rural:
            eval.loss_atm_clutter_db = 0.10 + 2.30 * u;
            eval.k_factor_db = std::clamp(4.0 + 7.0 * (elev - 20.0) / 70.0, 4.0, 11.0);
            break;
        case NtnProfile::Suburban:
            eval.loss_atm_clutter_db = 0.20 + 3.80 * u;
            eval.k_factor_db = std::clamp(3.0 + 7.0 * (elev - 20.0) / 70.0, 3.0, 10.0);
            break;
    }

    eval.excess_loss_db = eval.delta_fspl_db + eval.loss_atm_clutter_db;
    eval.snr_eff_db = std::max(cfg.min_snr_db, cfg.snr_zenith_db - eval.excess_loss_db);
    eval.gain_linear = static_cast<float>(std::pow(10.0, -eval.excess_loss_db / 20.0));
    return eval;
}

ActiveSymbolRmsTracker::ActiveSymbolRmsTracker(std::size_t sym_len)
    : sym_len_(std::max<std::size_t>(sym_len, 1)) {}

void ActiveSymbolRmsTracker::update(const Cf32* samples, std::size_t count) {
    if (!samples || count == 0) {
        return;
    }
    double max_sym_pwr = 0.0;
    for (std::size_t offset = 0; offset < count; offset += sym_len_) {
        const std::size_t win = std::min(sym_len_, count - offset);
        if (win < std::min<std::size_t>(sym_len_, 64)) {
            continue;
        }
        double acc = 0.0;
        for (std::size_t i = 0; i < win; ++i) {
            const float re = samples[offset + i].real();
            const float im = samples[offset + i].imag();
            acc += static_cast<double>(re * re + im * im);
        }
        const double pwr = acc / static_cast<double>(win);
        if (pwr > max_sym_pwr) {
            max_sym_pwr = pwr;
        }
    }

    if (max_sym_pwr <= 1.0e-10) {
        return;
    }
    if (!initialized_) {
        p_ref_ = max_sym_pwr;
        initialized_ = true;
        return;
    }
    const double alpha = (max_sym_pwr > p_ref_) ? 0.25 : 0.002;
    p_ref_ = (1.0 - alpha) * p_ref_ + alpha * max_sym_pwr;
}

float ActiveSymbolRmsTracker::zenith_noise_std(double snr_zenith_db, double occ_factor) const {
    if (!initialized_ || p_ref_ <= 1.0e-12) {
        return 0.0f;
    }
    const double occ = std::max(occ_factor, 1.0e-3);
    const double e_re = p_ref_ / occ;
    const double snr_lin = std::pow(10.0, snr_zenith_db / 10.0);
    const double sigma = std::sqrt(e_re / (2.0 * snr_lin));
    return static_cast<float>(sigma);
}

NtnTdlDFader::NtnTdlDFader(std::uint32_t seed) {
    std::uint32_t st = (seed == 0u) ? 0x51A7u : seed;
    for (std::size_t tap = 0; tap < 4; ++tap) {
        for (std::size_t osc = 0; osc < 4; ++osc) {
            const double u1 = (static_cast<double>(xorshift32(st) & 0x00FFFFFFu) + 0.5) / 16777216.0;
            const double u2 = (static_cast<double>(xorshift32(st) & 0x00FFFFFFu) + 0.5) / 16777216.0;
            phases_[tap][osc] = kTwoPi * u1;
            // Ângulos de chegada espalhados estilo Jakes.
            cos_theta_[tap][osc] = std::cos(kTwoPi * (static_cast<double>(osc) + 0.25 + 0.5 * u2) / 4.0);
        }
    }
}

std::array<Cf32, 4> NtnTdlDFader::step(double dt_s, double k_factor_db, double doppler_hz) {
    static constexpr std::array<double, 4> kNlosPwr = {{0.50, 0.28, 0.14, 0.08}};
    const double dt = std::max(dt_s, 0.0);
    const double f_spread = std::clamp(0.002 * std::fabs(doppler_hz) + 5.0, 5.0, 80.0);
    const double k_lin = std::pow(10.0, k_factor_db / 10.0);
    const double los_amp = std::sqrt(k_lin / (k_lin + 1.0));
    const double nlos_scale = std::sqrt(1.0 / (k_lin + 1.0));

    std::array<Cf32, 4> taps{};
    double total_pwr = 0.0;
    for (std::size_t tap = 0; tap < 4; ++tap) {
        double re = 0.0;
        double im = 0.0;
        const double tap_spread = f_spread * (0.85 + 0.15 * static_cast<double>(tap));
        for (std::size_t osc = 0; osc < 4; ++osc) {
            phases_[tap][osc] += kTwoPi * tap_spread * cos_theta_[tap][osc] * dt;
            if (phases_[tap][osc] > kTwoPi || phases_[tap][osc] < -kTwoPi) {
                phases_[tap][osc] = std::fmod(phases_[tap][osc], kTwoPi);
            }
            re += std::cos(phases_[tap][osc]);
            im += std::sin(phases_[tap][osc]);
        }
        // Soma de 4 senoides unitárias tem variância média = 4 -> normaliza por 0.5.
        const double tap_nlos = nlos_scale * std::sqrt(kNlosPwr[tap]) * 0.5;
        re *= tap_nlos;
        im *= tap_nlos;
        if (tap == 0) {
            re += los_amp;
        }
        taps[tap] = Cf32{static_cast<float>(re), static_cast<float>(im)};
        total_pwr += re * re + im * im;
    }

    if (total_pwr > 1.0e-12) {
        const float inv_norm = static_cast<float>(1.0 / std::sqrt(total_pwr));
        for (auto& h : taps) {
            h *= inv_norm;
        }
    } else {
        taps = {{{1.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}}};
    }
    return taps;
}

} // namespace ntn
