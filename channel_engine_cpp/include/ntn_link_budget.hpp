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
    Urban,
    DenseUrban,
};

enum class TdlProfile {
    None,
    NtnTdlD,
    NtnTdlA,
    NtnTdlC,
    Auto, // LOS -> NTN-TDL-D, NLOS -> nlos_tdl (A ou C)
};

enum class LosMode {
    Auto,
    Los,
    Nlos,
};

enum class LosState {
    Los,
    Nlos,
};

NtnProfile parse_ntn_profile(std::string_view s);
const char* ntn_profile_name(NtnProfile p);
double tr38811_los_corr_time_s(NtnProfile profile);
TdlProfile parse_tdl_profile(std::string_view s);
const char* tdl_profile_name(TdlProfile p);
LosMode parse_los_mode(std::string_view s);
const char* los_mode_name(LosMode m);
const char* los_state_name(LosState st);

/// Parâmetros normativos 3GPP TR 38.811 (banda S, ~2 GHz) interpolados para elevação theta.
struct Tr38811Params {
    double elevation_deg = 90.0;
    double p_los = 1.0;              // Tabela 6.6.1-1 [0..1]
    double sigma_sf_los_db = 0.0;    // Tabelas 6.6.2-1/2/3 [dB]
    double sigma_sf_nlos_db = 0.0;   // Tabelas 6.6.2-1/2/3 [dB]
    double clutter_loss_nlos_db = 0.0; // Tabelas 6.6.2-1/2/3 [dB]
    double k_factor_los_db = 11.0;   // Fator Rician K (LOS) [dB]
    double ds_los_ns = 30.0;         // Delay spread RMS em LOS [ns]
    double ds_nlos_ns = 100.0;       // Delay spread RMS em NLOS [ns]
};

/// Avalia tabelas normativas 3GPP TR 38.811 (banda S, ~2 GHz) com interpolação linear em [10°, 90°].
Tr38811Params evaluate_tr38811_sband(double elevation_deg, NtnProfile profile);

struct NtnLinkBudgetConfig {
    bool enabled = false;
    double snr_zenith_db = 15.0;
    double altitude_m = 600000.0;
    NtnProfile ntn_profile = NtnProfile::Clean;
    TdlProfile tdl_profile = TdlProfile::None;
    TdlProfile nlos_tdl_profile = TdlProfile::NtnTdlA;
    LosMode los_mode = LosMode::Auto;
    std::uint32_t channel_seed = 0x51A7u;
    double min_snr_db = -2.0;
    bool apply_shadow_fading = false; // Habilitado via --channel-profile; mantém M5–M9 inalterados
    double sf_clamp_db = 15.0;
    double los_warmup_s = 18.0; // Janela inicial em LOS para attach reproduzível (--los-warmup-s)
    double bandwidth_mhz = 5.0; // 3GPP TR 38.821 Table 6.1.1.1-1: densidade de EIRP constante (dBW/MHz)
};

struct LinkBudgetEval {
    double delta_fspl_db = 0.0;
    double eirp_bw_offset_db = 0.0;  // +10*log10(BW/5 MHz) (TR 38.821 EIRP density constante)
    double noise_bw_offset_db = 0.0; // +10*log10(BW/5 MHz) (ruído térmico kTB)
    double loss_atm_clutter_db = 0.0;
    double clutter_loss_db = 0.0;
    double shadow_fading_db = 0.0;
    double excess_loss_db = 0.0;
    double p_los = 1.0;
    LosState los_state = LosState::Los;
    TdlProfile tdl_active = TdlProfile::None;
    double snr_eff_db = 15.0;
    float gain_linear = 1.0f;
    float noise_scale = 1.0f; // < 1.0 quando shadowing favorável (evita gain_linear > 1.0 / saturação FFT)
    double k_factor_db = 11.0;
};

/// Avalia orçamento de enlace NTN dependente da elevação (3GPP TR 38.821 / TR 38.811).
/// Retrocompatível com M5–M9 quando `los_state == Los` e `shadow_fading_db == 0.0`.
LinkBudgetEval evaluate_ntn_link_budget(double elevation_deg,
                                        double slant_range_m,
                                        const NtnLinkBudgetConfig& cfg,
                                        LosState los_state = LosState::Los,
                                        double shadow_fading_db = 0.0);

/// Cadeia de Markov 2 estados correlacionada no tempo (LOS <-> NLOS) + Shadow Fading AR(1).
/// Distribuição estacionária exatamente igual a P_LOS(theta) de TR 38.811 Tabela 6.6.1-1.
class Tr38811ChannelState {
public:
    explicit Tr38811ChannelState(std::uint32_t seed = 0x51A7u,
                                 double los_corr_time_s = 0.0,
                                 double sf_corr_time_s = 2.0,
                                 double sf_clamp_db = 15.0,
                                 double los_warmup_s = 0.0);

    void reset(std::uint32_t seed);
    void set_los_warmup_s(double warmup_s) { los_warmup_s_ = std::max(warmup_s, 0.0); }
    bool in_warmup() const { return in_warmup_; }
    void step(double dt_s,
              double elevation_deg,
              NtnProfile profile,
              LosMode mode);

    LosState los_state() const { return state_; }
    double p_los() const { return last_p_los_; }
    double shadow_fading_db() const { return shadow_fading_db_; }
    double clutter_loss_db() const { return last_clutter_loss_db_; }
    double k_factor_db() const { return last_k_factor_db_; }

private:
    float next_uniform();
    float next_gaussian();

    std::uint32_t rng_state_;
    double los_corr_time_s_;
    double sf_corr_time_s_;
    double sf_clamp_db_;
    double los_warmup_s_ = 0.0;
    double elapsed_s_ = 0.0;
    bool in_warmup_ = false;
    bool initialized_ = false;
    LosState state_ = LosState::Los;
    double shadow_fading_db_ = 0.0;
    double last_p_los_ = 1.0;
    double last_clutter_loss_db_ = 0.0;
    double last_k_factor_db_ = 11.0;
};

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

/// Gerador leve de desvanecimento multi-tap 4-taps (normalizado em potência total = 1):
///   - LOS:  NTN-TDL-D (Rician, fator K dependente da elevação/ambiente)
///   - NLOS: NTN-TDL-A ou NTN-TDL-C (Rayleigh, delay spread de banda S TR 38.811)
class NtnTdlDFader {
public:
    static constexpr std::array<int, 4> kDefaultDelays = {{0, 2, 5, 9}};

    explicit NtnTdlDFader(std::uint32_t seed = 0x51A7u);

    std::array<Cf32, 4> step(double dt_s, double k_factor_db, double doppler_hz);
    std::array<Cf32, 4> step_profile(double dt_s,
                                     TdlProfile profile,
                                     double k_factor_db,
                                     double doppler_hz,
                                     double srate_hz,
                                     double delay_spread_ns,
                                     std::array<int, 4>& out_delays);

private:
    std::array<std::array<double, 4>, 4> phases_{};
    std::array<std::array<double, 4>, 4> cos_theta_{};
};

} // namespace ntn
