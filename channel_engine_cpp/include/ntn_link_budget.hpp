#pragma once

#include "i_transport.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace ntn {

enum class NtnProfile {
    Clean,
    Rural,
    Suburban,
};

enum class TdlProfile {
    None,
    NtnTdlD,
};

NtnProfile parse_ntn_profile(std::string_view s);
TdlProfile parse_tdl_profile(std::string_view s);

struct NtnLinkBudgetConfig {
    bool enabled = false;
    double snr_zenith_db = 15.0;
    double altitude_m = 600000.0;
    NtnProfile ntn_profile = NtnProfile::Clean;
    TdlProfile tdl_profile = TdlProfile::None;
    double min_snr_db = -2.0;
};

struct LinkBudgetEval {
    double delta_fspl_db = 0.0;
    double loss_atm_clutter_db = 0.0;
    double excess_loss_db = 0.0;
    double snr_eff_db = 15.0;
    float gain_linear = 1.0f;
    double k_factor_db = 11.0;
};

/// Avalia orçamento de enlace NTN dependente da elevação (3GPP TR 38.821 / TR 38.811).
LinkBudgetEval evaluate_ntn_link_budget(double elevation_deg,
                                        double slant_range_m,
                                        const NtnLinkBudgetConfig& cfg);

/// Rastreador de potência RMS de símbolo OFDM ativo (pré-atenuação).
/// Usa ataque rápido e decaimento lento ignorando janelas silenciosas.
class ActiveSymbolRmsTracker {
public:
    explicit ActiveSymbolRmsTracker(std::size_t sym_len = 548);

    void update(const Cf32* samples, std::size_t count);
    double ref_power() const { return p_ref_; }
    bool initialized() const { return initialized_; }

    /// Calcula sigma AWGN por componente I/Q para o SNR de referência no zênite.
    /// occ_factor: fração média de ocupação espectral ativa (ex.: 0.50 DL, 0.20 UL).
    float zenith_noise_std(double snr_zenith_db, double occ_factor) const;

private:
    std::size_t sym_len_;
    double p_ref_ = 0.0;
    bool initialized_ = false;
};

/// Gerador leve de desvanecimento Rician 4-taps (NTN-TDL-D normalizado em potência total = 1).
class NtnTdlDFader {
public:
    static constexpr std::array<int, 4> kDefaultDelays = {{0, 2, 5, 9}};

    explicit NtnTdlDFader(std::uint32_t seed = 0x51A7u);

    std::array<Cf32, 4> step(double dt_s, double k_factor_db, double doppler_hz);

private:
    std::array<std::array<double, 4>, 4> phases_{};
    std::array<std::array<double, 4>, 4> cos_theta_{};
};

} // namespace ntn
