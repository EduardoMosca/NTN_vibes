#pragma once

#include "i_transport.hpp"
#include "telemetry_subscriber.hpp"

#include <cstddef>
#include <utility>
#include <vector>

namespace ntn {

/// Calcula pesos normalizados (w1, w2) para soma DL dual-satélite com invariante w1 + w2 <= 1.0,
/// garantindo que a FFT de ponto fixo do OAI UE nunca sature no cruzamento entre satélites.
struct DualSatWeights {
    float w1 = 1.0f;
    float w2 = 0.0f;
};

DualSatWeights compute_safe_dl_weights(double sat1_elev_deg,
                                       double sat1_fspl_db,
                                       double sat2_elev_deg,
                                       double sat2_fspl_db,
                                       double min_elev_deg = 20.0);

/// Perfil determinístico de ganho/feixe para validação de Handover XnAP (Event A3, Marco 5):
///   - t < hold_s:                     w1=0.85, w2=0.15 (+15.1 dB para attach limpo em PCI=1)
///   - hold_s <= t <= hold_s+ramp_s:   rampa cosseno suave de (0.85,0.15) até (0.15,0.85)
///   - t > hold_s + ramp_s:            w1=0.15, w2=0.85 (+15.1 dB estável pós-HO em PCI=2)
/// Garante estritamente w1 + w2 <= 1.0 em todo o intervalo.
DualSatWeights compute_ho_profile_weights(double elapsed_s,
                                          double hold_s = 12.0,
                                          double ramp_s = 16.0,
                                          float high_w = 0.85f,
                                          float low_w = 0.15f);

/// Soma ponderada segura DL: out[i] = w1 * sat1[i] + w2 * sat2[i] (garantido w1 + w2 <= 1.0).
void mix_dual_sat_dl(const Cf32* sat1,
                     const Cf32* sat2,
                     Cf32* out,
                     std::size_t count,
                     const DualSatWeights& weights);

/// Pesos normalizados (w1, w2, w3) para soma DL de constelação com 3 satélites (Marco 6),
/// mantendo estritamente w1 + w2 + w3 <= 1.0 para evitar saturação da FFT do OAI UE.
struct TriSatWeights {
    float w1 = 1.0f;
    float w2 = 0.0f;
    float w3 = 0.0f;
};

TriSatWeights compute_safe_tri_dl_weights(double e1, double f1,
                                          double e2, double f2,
                                          double e3, double f3,
                                          double min_elev_deg = 20.0);

/// Perfil sequencial determinístico de ganho/feixe para dual handover XnAP (PCI=1 -> 2 -> 3):
///   - stage <= 0: (0.85, 0.15, 0.00)
///   - stage == 1: rampa cosseno de (0.85, 0.15, 0.00) -> (0.00, 0.85, 0.15) em ramp_s
///   - stage >= 2: rampa cosseno de (0.00, 0.85, 0.15) -> (0.00, 0.15, 0.85) em ramp_s
TriSatWeights compute_constellation_ho_weights(int stage,
                                               double stage_elapsed_s,
                                               double ramp_s,
                                               float high_w = 0.85f,
                                               float low_w = 0.15f);

void mix_tri_sat_dl(const Cf32* sat1,
                    const Cf32* sat2,
                    const Cf32* sat3,
                    Cf32* out,
                    std::size_t count,
                    const TriSatWeights& weights);

/// Funções genéricas N-satélite (Marco 7): mascaram estritamente satélites com `!visible` (peso 0.0)
/// e preservam a invariante `sum(weights) <= 1.0` para proteção contra saturação de FFT.
std::vector<float> compute_safe_nsat_dl_weights(const std::vector<SatTelemetry>& sats,
                                                double min_elev_deg = 10.0);

std::vector<float> compute_nsat_ho_weights(int n_sats,
                                           const std::vector<int>& ho_chain_0idx,
                                           int stage,
                                           double stage_elapsed_s,
                                           double ramp_s,
                                           float high_w = 0.85f,
                                           float low_w = 0.15f);

void mix_nsat_dl(const std::vector<const Cf32*>& sat_bufs,
                 const std::vector<float>& weights,
                 Cf32* out,
                 std::size_t count);

} // namespace ntn
