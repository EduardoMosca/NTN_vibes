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

// Grade de elevação normativa 3GPP TR 38.811 (10°..90° em passos de 10°).
constexpr std::array<double, 9> kElevGrid = {{10.0, 20.0, 30.0, 40.0, 50.0, 60.0, 70.0, 80.0, 90.0}};

// Tabela 6.6.1-1 — Probabilidade de LOS P_LOS(theta) [%]
constexpr std::array<double, 9> kPLosDenseUrban = {{24.6, 38.6, 49.3, 61.3, 72.6, 80.5, 91.9, 96.8, 99.2}};
constexpr std::array<double, 9> kPLosSubRural   = {{78.2, 86.9, 91.9, 92.9, 93.5, 94.0, 94.9, 95.2, 99.8}};

// Tabela 6.6.2-1 — Dense Urban (banda S, ~2 GHz)
constexpr std::array<double, 9> kSfLosDenseUrban  = {{3.5, 3.4, 2.9, 3.0, 3.1, 2.7, 2.5, 2.3, 1.2}};
constexpr std::array<double, 9> kSfNlosDenseUrban = {{15.5, 13.9, 12.4, 11.7, 10.6, 10.5, 10.1, 9.2, 9.2}};
constexpr std::array<double, 9> kClNlosDenseUrban = {{34.3, 30.9, 29.0, 27.7, 26.8, 26.2, 25.8, 25.5, 25.5}};

// Tabela 6.6.2-2 — Urban (banda S, ~2 GHz)
constexpr std::array<double, 9> kSfLosUrban  = {{4.0, 4.0, 4.0, 4.0, 4.0, 4.0, 4.0, 4.0, 4.0}};
constexpr std::array<double, 9> kSfNlosUrban = {{6.0, 6.0, 6.0, 6.0, 6.0, 6.0, 6.0, 6.0, 6.0}};
constexpr std::array<double, 9> kClNlosUrban = {{34.3, 30.9, 29.0, 27.7, 26.8, 26.2, 25.8, 25.5, 25.5}};

// Tabela 6.6.2-3 — Suburban & Rural (banda S, ~2 GHz)
constexpr std::array<double, 9> kSfLosSubRural  = {{1.79, 1.14, 1.14, 0.92, 1.42, 1.56, 0.85, 0.72, 0.72}};
constexpr std::array<double, 9> kSfNlosSubRural = {{8.93, 9.08, 8.78, 10.25, 10.56, 10.74, 10.17, 11.52, 11.52}};
constexpr std::array<double, 9> kClNlosSubRural = {{19.52, 18.17, 18.42, 18.28, 18.63, 20.48, 21.02, 21.02, 21.02}};

double interp_tr38811(double elev_deg, const std::array<double, 9>& tbl) {
    const double e = std::clamp(elev_deg, 10.0, 90.0);
    if (e <= kElevGrid.front()) return tbl.front();
    if (e >= kElevGrid.back()) return tbl.back();
    const double idx_f = (e - 10.0) / 10.0;
    const auto i0 = static_cast<std::size_t>(std::floor(idx_f));
    const std::size_t i1 = std::min<std::size_t>(i0 + 1, kElevGrid.size() - 1);
    const double alpha = idx_f - static_cast<double>(i0);
    return tbl[i0] + alpha * (tbl[i1] - tbl[i0]);
}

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
    if (s == "urban") return NtnProfile::Urban;
    if (s == "dense-urban" || s == "dense_urban") return NtnProfile::DenseUrban;
    throw std::invalid_argument("Invalid profile: " + std::string(s) +
                                " (expected clean|rural|suburban|urban|dense-urban)");
}

const char* ntn_profile_name(NtnProfile p) {
    switch (p) {
        case NtnProfile::Clean: return "clean";
        case NtnProfile::Rural: return "rural";
        case NtnProfile::Suburban: return "suburban";
        case NtnProfile::Urban: return "urban";
        case NtnProfile::DenseUrban: return "dense-urban";
    }
    return "unknown";
}

double tr38811_los_corr_time_s(NtnProfile profile) {
    // Tempos de correlação Markov calibrados por ambiente preservando P_LOS(theta) estacionário da Tab. 6.6.1-1.
    switch (profile) {
        case NtnProfile::Rural: return 0.5;
        case NtnProfile::Suburban: return 1.0;
        case NtnProfile::Urban: return 2.0;
        case NtnProfile::DenseUrban: return 3.0;
        case NtnProfile::Clean: return 1.0;
    }
    return 1.0;
}

TdlProfile parse_tdl_profile(std::string_view s) {
    if (s == "none") return TdlProfile::None;
    if (s == "ntn-tdl-d") return TdlProfile::NtnTdlD;
    if (s == "ntn-tdl-a") return TdlProfile::NtnTdlA;
    if (s == "ntn-tdl-c") return TdlProfile::NtnTdlC;
    if (s == "auto") return TdlProfile::Auto;
    throw std::invalid_argument("Invalid --tdl-profile: " + std::string(s) +
                                " (expected none|ntn-tdl-d|ntn-tdl-a|ntn-tdl-c|auto)");
}

const char* tdl_profile_name(TdlProfile p) {
    switch (p) {
        case TdlProfile::None: return "none";
        case TdlProfile::NtnTdlD: return "NTN-TDL-D";
        case TdlProfile::NtnTdlA: return "NTN-TDL-A";
        case TdlProfile::NtnTdlC: return "NTN-TDL-C";
        case TdlProfile::Auto: return "auto";
    }
    return "none";
}

LosMode parse_los_mode(std::string_view s) {
    if (s == "auto") return LosMode::Auto;
    if (s == "los") return LosMode::Los;
    if (s == "nlos") return LosMode::Nlos;
    throw std::invalid_argument("Invalid --los-mode: " + std::string(s) + " (expected auto|los|nlos)");
}

const char* los_mode_name(LosMode m) {
    switch (m) {
        case LosMode::Auto: return "auto";
        case LosMode::Los: return "los";
        case LosMode::Nlos: return "nlos";
    }
    return "auto";
}

const char* los_state_name(LosState st) {
    return (st == LosState::Los) ? "LOS" : "NLOS";
}

Tr38811Params evaluate_tr38811_sband(double elevation_deg, NtnProfile profile) {
    const double elev = std::clamp(elevation_deg, 10.0, 90.0);
    Tr38811Params out;
    out.elevation_deg = elev;

    switch (profile) {
        case NtnProfile::Clean:
            out.p_los = 1.0;
            out.sigma_sf_los_db = 0.0;
            out.sigma_sf_nlos_db = 0.0;
            out.clutter_loss_nlos_db = 0.0;
            out.k_factor_los_db = std::clamp(4.0 + 7.0 * (elev - 20.0) / 70.0, 4.0, 11.0);
            out.ds_los_ns = 25.0;
            out.ds_nlos_ns = 80.0;
            break;
        case NtnProfile::Rural:
            out.p_los = interp_tr38811(elev, kPLosSubRural) * 0.01;
            out.sigma_sf_los_db = interp_tr38811(elev, kSfLosSubRural);
            out.sigma_sf_nlos_db = interp_tr38811(elev, kSfNlosSubRural);
            out.clutter_loss_nlos_db = interp_tr38811(elev, kClNlosSubRural);
            out.k_factor_los_db = std::clamp(4.0 + 7.0 * (elev - 20.0) / 70.0, 4.0, 11.0);
            out.ds_los_ns = 30.0;
            out.ds_nlos_ns = 100.0;
            break;
        case NtnProfile::Suburban:
            out.p_los = interp_tr38811(elev, kPLosSubRural) * 0.01;
            out.sigma_sf_los_db = interp_tr38811(elev, kSfLosSubRural);
            out.sigma_sf_nlos_db = interp_tr38811(elev, kSfNlosSubRural);
            out.clutter_loss_nlos_db = interp_tr38811(elev, kClNlosSubRural);
            out.k_factor_los_db = std::clamp(3.0 + 7.0 * (elev - 20.0) / 70.0, 3.0, 10.0);
            out.ds_los_ns = 45.0;
            out.ds_nlos_ns = 150.0;
            break;
        case NtnProfile::Urban:
            out.p_los = interp_tr38811(elev, kPLosDenseUrban) * 0.01;
            out.sigma_sf_los_db = interp_tr38811(elev, kSfLosUrban);
            out.sigma_sf_nlos_db = interp_tr38811(elev, kSfNlosUrban);
            out.clutter_loss_nlos_db = interp_tr38811(elev, kClNlosUrban);
            out.k_factor_los_db = std::clamp(2.5 + 6.5 * (elev - 20.0) / 70.0, 2.5, 9.0);
            out.ds_los_ns = 65.0;
            out.ds_nlos_ns = 250.0;
            break;
        case NtnProfile::DenseUrban:
            out.p_los = interp_tr38811(elev, kPLosDenseUrban) * 0.01;
            out.sigma_sf_los_db = interp_tr38811(elev, kSfLosDenseUrban);
            out.sigma_sf_nlos_db = interp_tr38811(elev, kSfNlosDenseUrban);
            out.clutter_loss_nlos_db = interp_tr38811(elev, kClNlosDenseUrban);
            out.k_factor_los_db = std::clamp(1.5 + 5.5 * (elev - 20.0) / 70.0, 1.5, 7.0);
            out.ds_los_ns = 95.0;
            out.ds_nlos_ns = 380.0;
            break;
    }
    return out;
}

LinkBudgetEval evaluate_ntn_link_budget(double elevation_deg,
                                        double slant_range_m,
                                        const NtnLinkBudgetConfig& cfg,
                                        LosState los_state,
                                        double shadow_fading_db) {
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

    const Tr38811Params tr = evaluate_tr38811_sband(elev, cfg.ntn_profile);

    LinkBudgetEval eval;
    // 3GPP TR 38.821 Table 6.1.1.1-1 (Set-1 LEO-600 S-band): densidade de EIRP constante (dBW/MHz).
    // O ganho de EIRP total +10*log10(BW/5) compensa exatamente o aumento do ruído térmico kTB,
    // mantendo C/N por Hz invariante entre 5, 10 e 20 MHz.
    const double bw_ratio = std::max(cfg.bandwidth_mhz, 1.0) / 5.0;
    eval.eirp_bw_offset_db = 10.0 * std::log10(bw_ratio);
    eval.noise_bw_offset_db = 10.0 * std::log10(bw_ratio);

    eval.delta_fspl_db = 20.0 * std::log10(range_m / alt_m);
    eval.p_los = tr.p_los;
    eval.los_state = (cfg.los_mode == LosMode::Los) ? LosState::Los
                   : (cfg.los_mode == LosMode::Nlos) ? LosState::Nlos
                   : los_state;
    eval.shadow_fading_db = cfg.apply_shadow_fading ? shadow_fading_db : 0.0;

    double base_atm_db = 0.04 / s;
    if (cfg.apply_shadow_fading && cfg.ntn_profile != NtnProfile::Clean) {
        // TR 38.811 §6.6.4: perda atmosférica gasosa real em banda S (~2 GHz), evitando dupla
        // contagem com as perdas de clutter normativas das Tabelas 6.6.2-1/2/3.
        base_atm_db = 0.05 / s;
    } else {
        switch (cfg.ntn_profile) {
            case NtnProfile::Clean:
                base_atm_db = 0.04 / s;
                break;
            case NtnProfile::Rural:
                base_atm_db = 0.10 + 2.30 * u;
                break;
            case NtnProfile::Suburban:
                base_atm_db = 0.20 + 3.80 * u;
                break;
            case NtnProfile::Urban:
                base_atm_db = 0.35 + 4.80 * u;
                break;
            case NtnProfile::DenseUrban:
                base_atm_db = 0.50 + 6.00 * u;
                break;
        }
    }

    eval.clutter_loss_db = (eval.los_state == LosState::Nlos && cfg.ntn_profile != NtnProfile::Clean)
        ? tr.clutter_loss_nlos_db
        : 0.0;
    eval.loss_atm_clutter_db = base_atm_db + eval.clutter_loss_db;
    eval.k_factor_db = (eval.los_state == LosState::Los) ? tr.k_factor_los_db : -100.0;

    if (cfg.tdl_profile == TdlProfile::None) {
        eval.tdl_active = TdlProfile::None;
    } else if (cfg.tdl_profile == TdlProfile::Auto) {
        eval.tdl_active = (eval.los_state == LosState::Los) ? TdlProfile::NtnTdlD : cfg.nlos_tdl_profile;
    } else {
        eval.tdl_active = cfg.tdl_profile;
    }

    const double net_bw_penalty_db = eval.noise_bw_offset_db - eval.eirp_bw_offset_db; // 0.0 dB
    eval.excess_loss_db = eval.delta_fspl_db + eval.loss_atm_clutter_db + eval.shadow_fading_db + net_bw_penalty_db;
    eval.snr_eff_db = std::max(cfg.min_snr_db, cfg.snr_zenith_db - eval.excess_loss_db);
    // Mantém ganho linear <= 1.0 (evita saturação da FFT de ponto fixo no OAI UE sob shadowing negativo)
    // e escala o ruído térmico para preservar snr_eff_db exato em ambos os regimes.
    const double eff_loss_db = cfg.snr_zenith_db - eval.snr_eff_db;
    if (eff_loss_db < 0.0) {
        eval.gain_linear = 1.0f;
        eval.noise_scale = static_cast<float>(std::pow(10.0, eff_loss_db / 20.0));
    } else {
        eval.gain_linear = static_cast<float>(std::pow(10.0, -eff_loss_db / 20.0));
        eval.noise_scale = 1.0f;
    }
    return eval;
}

Tr38811ChannelState::Tr38811ChannelState(std::uint32_t seed,
                                         double los_corr_time_s,
                                         double sf_corr_time_s,
                                         double sf_clamp_db,
                                         double los_warmup_s)
    : rng_state_(seed == 0u ? 0x51A7u : seed),
      los_corr_time_s_(los_corr_time_s > 0.0 ? los_corr_time_s : 0.0),
      sf_corr_time_s_(std::max(sf_corr_time_s, 1.0e-3)),
      sf_clamp_db_(std::max(sf_clamp_db, 1.0)),
      los_warmup_s_(std::max(los_warmup_s, 0.0)) {}

void Tr38811ChannelState::reset(std::uint32_t seed) {
    rng_state_ = (seed == 0u) ? 0x51A7u : seed;
    elapsed_s_ = 0.0;
    in_warmup_ = false;
    initialized_ = false;
    state_ = LosState::Los;
    shadow_fading_db_ = 0.0;
    last_p_los_ = 1.0;
    last_clutter_loss_db_ = 0.0;
    last_k_factor_db_ = 11.0;
}

float Tr38811ChannelState::next_uniform() {
    return (static_cast<float>(xorshift32(rng_state_) & 0x00FFFFFFu) + 0.5f) / 16777216.0f;
}

float Tr38811ChannelState::next_gaussian() {
    const float u1 = std::max(next_uniform(), 1.0e-7f);
    const float u2 = next_uniform();
    return std::sqrt(-2.0f * std::log(u1)) * std::cos(static_cast<float>(kTwoPi) * u2);
}

void Tr38811ChannelState::step(double dt_s,
                               double elevation_deg,
                               NtnProfile profile,
                               LosMode mode) {
    const double dt = std::max(dt_s, 0.0);
    const Tr38811Params tr = evaluate_tr38811_sband(elevation_deg, profile);
    last_p_los_ = tr.p_los;

    const bool warmup_active = (los_warmup_s_ > 0.0 && (elapsed_s_ + 1.0e-9) < los_warmup_s_ && mode != LosMode::Nlos);
    in_warmup_ = warmup_active;
    elapsed_s_ += dt;

    if (mode == LosMode::Los || warmup_active) {
        state_ = LosState::Los;
    } else if (mode == LosMode::Nlos) {
        state_ = LosState::Nlos;
    } else if (!initialized_) {
        state_ = (static_cast<double>(next_uniform()) < tr.p_los) ? LosState::Los : LosState::Nlos;
    } else {
        const double tau_los = (los_corr_time_s_ > 0.0) ? los_corr_time_s_ : tr38811_los_corr_time_s(profile);
        const double p_stay = std::exp(-dt / std::max(tau_los, 1.0e-3));
        if (state_ == LosState::Los) {
            const double p_to_nlos = (1.0 - tr.p_los) * (1.0 - p_stay);
            if (static_cast<double>(next_uniform()) < p_to_nlos) {
                state_ = LosState::Nlos;
            }
        } else {
            const double p_to_los = tr.p_los * (1.0 - p_stay);
            if (static_cast<double>(next_uniform()) < p_to_los) {
                state_ = LosState::Los;
            }
        }
    }

    const double sigma_sf = (state_ == LosState::Los) ? tr.sigma_sf_los_db : tr.sigma_sf_nlos_db;
    const double z = static_cast<double>(next_gaussian());
    if (!initialized_) {
        shadow_fading_db_ = sigma_sf * z;
        initialized_ = true;
    } else {
        const double rho = std::exp(-dt / sf_corr_time_s_);
        const double innov = std::sqrt(std::max(0.0, 1.0 - rho * rho));
        shadow_fading_db_ = rho * shadow_fading_db_ + innov * sigma_sf * z;
    }
    shadow_fading_db_ = std::clamp(shadow_fading_db_, -sf_clamp_db_, sf_clamp_db_);
    last_clutter_loss_db_ = (state_ == LosState::Nlos && profile != NtnProfile::Clean) ? tr.clutter_loss_nlos_db : 0.0;
    last_k_factor_db_ = (state_ == LosState::Los) ? tr.k_factor_los_db : -100.0;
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
        const std::size_t stride = (win >= 1024) ? 4u : 1u;
        std::size_t counted = 0;
        for (std::size_t i = 0; i < win; i += stride) {
            const float re = samples[offset + i].real();
            const float im = samples[offset + i].imag();
            acc += static_cast<double>(re * re + im * im);
            ++counted;
        }
        const double pwr = acc / static_cast<double>(std::max<std::size_t>(counted, 1u));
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
            cos_theta_[tap][osc] = std::cos(kTwoPi * (static_cast<double>(osc) + 0.25 + 0.5 * u2) / 4.0);
        }
    }
}

std::array<Cf32, 4> NtnTdlDFader::step(double dt_s, double k_factor_db, double doppler_hz) {
    std::array<int, 4> dummy_delays = kDefaultDelays;
    return step_profile(dt_s, TdlProfile::NtnTdlD, k_factor_db, doppler_hz, 7.68e6, 0.0, dummy_delays);
}

std::array<Cf32, 4> NtnTdlDFader::step_profile(double dt_s,
                                               TdlProfile profile,
                                               double k_factor_db,
                                               double doppler_hz,
                                               double srate_hz,
                                               double delay_spread_ns,
                                               std::array<int, 4>& out_delays) {
    static constexpr std::array<double, 4> kPwrD = {{0.50, 0.28, 0.14, 0.08}};
    static constexpr std::array<double, 4> kPwrA = {{0.38, 0.29, 0.20, 0.13}};
    static constexpr std::array<double, 4> kPwrC = {{0.28, 0.30, 0.24, 0.18}};
    static constexpr std::array<double, 4> kNormDelaysD = {{0.0, 0.25, 0.55, 1.00}};
    static constexpr std::array<double, 4> kNormDelaysA = {{0.0, 0.22, 0.58, 1.00}};
    static constexpr std::array<double, 4> kNormDelaysC = {{0.0, 0.30, 0.65, 1.00}};

    if (profile == TdlProfile::None) {
        out_delays = {{0, 0, 0, 0}};
        return {{{1.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}, {0.0f, 0.0f}}};
    }

    const bool is_rician = (profile == TdlProfile::NtnTdlD);
    const auto& pwr_prof = (profile == TdlProfile::NtnTdlA) ? kPwrA
                         : (profile == TdlProfile::NtnTdlC) ? kPwrC
                         : kPwrD;
    const auto& norm_del = (profile == TdlProfile::NtnTdlA) ? kNormDelaysA
                         : (profile == TdlProfile::NtnTdlC) ? kNormDelaysC
                         : kNormDelaysD;

    if (delay_spread_ns <= 0.0) {
        out_delays = kDefaultDelays;
    } else {
        // Escala atrasos pelo delay spread de banda S (TR 38.811 §6.7.2) mantendo taps estritamente
        // crescentes e dentro do CP normal (< 3.5 us < 4.69 us) em 5, 10 e 20 MHz.
        const int max_cp_samples = std::max(4, static_cast<int>(std::floor(3.5e-6 * srate_hz)));
        const double max_span_samples = std::max(9.0, delay_spread_ns * 1.0e-9 * srate_hz * 4.0);
        out_delays[0] = 0;
        for (std::size_t k = 1; k < 4; ++k) {
            const int min_allowed = out_delays[k - 1] + 1;
            const int max_allowed = max_cp_samples - static_cast<int>(3 - k);
            const int d = static_cast<int>(std::llround(norm_del[k] * max_span_samples));
            out_delays[k] = std::clamp(d, min_allowed, std::max(min_allowed, max_allowed));
        }
    }

    const double dt = std::max(dt_s, 0.0);
    const double f_spread = std::clamp(0.002 * std::fabs(doppler_hz) + 5.0, 5.0, 80.0);
    const double k_lin = is_rician ? std::pow(10.0, std::max(k_factor_db, -40.0) / 10.0) : 0.0;
    const double los_amp = is_rician ? std::sqrt(k_lin / (k_lin + 1.0)) : 0.0;
    const double nlos_scale = is_rician ? std::sqrt(1.0 / (k_lin + 1.0)) : 1.0;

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
        const double tap_nlos = nlos_scale * std::sqrt(pwr_prof[tap]) * 0.5;
        re *= tap_nlos;
        im *= tap_nlos;
        if (is_rician && tap == 0) {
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
