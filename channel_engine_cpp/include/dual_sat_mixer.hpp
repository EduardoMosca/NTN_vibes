#pragma once

#include "i_transport.hpp"

#include <cstddef>
#include <utility>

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

} // namespace ntn
