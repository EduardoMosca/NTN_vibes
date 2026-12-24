#include "dual_sat_mixer.hpp"

#include <algorithm>
#include <cmath>

namespace ntn {

DualSatWeights compute_safe_dl_weights(double sat1_elev_deg,
                                       double sat1_fspl_db,
                                       double sat2_elev_deg,
                                       double sat2_fspl_db,
                                       double min_elev_deg) {
    const bool v1 = sat1_elev_deg >= min_elev_deg;
    const bool v2 = sat2_elev_deg >= min_elev_deg;
    if (!v1 && !v2) {
        return {0.0f, 0.0f};
    }
    if (v1 && !v2) {
        return {1.0f, 0.0f};
    }
    if (!v1 && v2) {
        return {0.0f, 1.0f};
    }

    // Potência relativa em amplitude baseada na diferença de FSPL.
    const double min_fspl = std::min(sat1_fspl_db, sat2_fspl_db);
    double a1 = std::pow(10.0, -(sat1_fspl_db - min_fspl) / 20.0);
    double a2 = std::pow(10.0, -(sat2_fspl_db - min_fspl) / 20.0);

    // Garante invariante estrita w1 + w2 <= 1.0 (proteção contra saturação da FFT do OAI UE).
    const double sum = a1 + a2;
    if (sum > 1.0) {
        a1 /= sum;
        a2 /= sum;
    }
    return {static_cast<float>(a1), static_cast<float>(a2)};
}

DualSatWeights compute_ho_profile_weights(double elapsed_s,
                                          double hold_s,
                                          double ramp_s,
                                          float high_w,
                                          float low_w) {
    float hi = std::max(0.0f, high_w);
    float lo = std::max(0.0f, low_w);
    if (hi + lo > 1.0f) {
        const float inv = 1.0f / (hi + lo);
        hi *= inv;
        lo *= inv;
    }
    double alpha = 0.0;
    if (elapsed_s <= hold_s) {
        alpha = 0.0;
    } else if (ramp_s <= 0.0 || elapsed_s >= hold_s + ramp_s) {
        alpha = 1.0;
    } else {
        constexpr double kPi = 3.14159265358979323846;
        const double u = (elapsed_s - hold_s) / ramp_s;
        alpha = 0.5 * (1.0 - std::cos(kPi * u));
    }
    const float w1 = static_cast<float>((1.0 - alpha) * hi + alpha * lo);
    const float w2 = static_cast<float>((1.0 - alpha) * lo + alpha * hi);
    const float sum = w1 + w2;
    if (sum > 1.0f) {
        return {w1 / sum, w2 / sum};
    }
    return {w1, w2};
}

void mix_dual_sat_dl(const Cf32* sat1,
                     const Cf32* sat2,
                     Cf32* out,
                     std::size_t count,
                     const DualSatWeights& weights) {
    float w1 = std::max(0.0f, weights.w1);
    float w2 = std::max(0.0f, weights.w2);
    const float sum = w1 + w2;
    if (sum > 1.0f) {
        w1 /= sum;
        w2 /= sum;
    }
    for (std::size_t i = 0; i < count; ++i) {
        out[i] = w1 * sat1[i] + w2 * sat2[i];
    }
}

} // namespace ntn
