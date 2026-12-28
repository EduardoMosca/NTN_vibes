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

TriSatWeights compute_safe_tri_dl_weights(double e1, double f1,
                                          double e2, double f2,
                                          double e3, double f3,
                                          double min_elev_deg) {
    const bool v[3] = {e1 >= min_elev_deg, e2 >= min_elev_deg, e3 >= min_elev_deg};
    const double f[3] = {f1, f2, f3};
    if (!v[0] && !v[1] && !v[2]) {
        return {0.0f, 0.0f, 0.0f};
    }
    double min_f = 1e9;
    for (int i = 0; i < 3; ++i) {
        if (v[i] && f[i] < min_f) min_f = f[i];
    }
    double a[3] = {0.0, 0.0, 0.0};
    double sum = 0.0;
    for (int i = 0; i < 3; ++i) {
        if (v[i]) {
            a[i] = std::pow(10.0, -(f[i] - min_f) / 20.0);
            sum += a[i];
        }
    }
    if (sum > 1.0) {
        for (int i = 0; i < 3; ++i) a[i] /= sum;
    }
    return {static_cast<float>(a[0]), static_cast<float>(a[1]), static_cast<float>(a[2])};
}

TriSatWeights compute_constellation_ho_weights(int stage,
                                               double stage_elapsed_s,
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
    auto interp_alpha = [&](double t_s) -> double {
        if (t_s <= 0.0) return 0.0;
        if (ramp_s <= 0.0 || t_s >= ramp_s) return 1.0;
        constexpr double kPi = 3.14159265358979323846;
        return 0.5 * (1.0 - std::cos(kPi * (t_s / ramp_s)));
    };

    float w1 = hi, w2 = lo, w3 = 0.0f;
    if (stage <= 0) {
        w1 = hi; w2 = lo; w3 = 0.0f;
    } else if (stage == 1) {
        const double a = interp_alpha(stage_elapsed_s);
        w1 = static_cast<float>((1.0 - a) * hi);
        w2 = static_cast<float>((1.0 - a) * lo + a * hi);
        w3 = static_cast<float>(a * lo);
    } else {
        const double a = interp_alpha(stage_elapsed_s);
        w1 = 0.0f;
        w2 = static_cast<float>((1.0 - a) * hi + a * lo);
        w3 = static_cast<float>((1.0 - a) * lo + a * hi);
    }
    const float sum = w1 + w2 + w3;
    if (sum > 1.0f) {
        return {w1 / sum, w2 / sum, w3 / sum};
    }
    return {w1, w2, w3};
}

void mix_tri_sat_dl(const Cf32* sat1,
                    const Cf32* sat2,
                    const Cf32* sat3,
                    Cf32* out,
                    std::size_t count,
                    const TriSatWeights& weights) {
    float w1 = std::max(0.0f, weights.w1);
    float w2 = std::max(0.0f, weights.w2);
    float w3 = std::max(0.0f, weights.w3);
    const float sum = w1 + w2 + w3;
    if (sum > 1.0f) {
        w1 /= sum;
        w2 /= sum;
        w3 /= sum;
    }
    if (w1 > 0.0f && w2 > 0.0f && w3 > 0.0f) {
        for (std::size_t i = 0; i < count; ++i) {
            out[i] = w1 * sat1[i] + w2 * sat2[i] + w3 * sat3[i];
        }
    } else if (w1 > 0.0f && w2 > 0.0f) {
        for (std::size_t i = 0; i < count; ++i) {
            out[i] = w1 * sat1[i] + w2 * sat2[i];
        }
    } else if (w1 > 0.0f && w3 > 0.0f) {
        for (std::size_t i = 0; i < count; ++i) {
            out[i] = w1 * sat1[i] + w3 * sat3[i];
        }
    } else if (w2 > 0.0f && w3 > 0.0f) {
        for (std::size_t i = 0; i < count; ++i) {
            out[i] = w2 * sat2[i] + w3 * sat3[i];
        }
    } else if (w1 > 0.0f) {
        for (std::size_t i = 0; i < count; ++i) {
            out[i] = w1 * sat1[i];
        }
    } else if (w2 > 0.0f) {
        for (std::size_t i = 0; i < count; ++i) {
            out[i] = w2 * sat2[i];
        }
    } else if (w3 > 0.0f) {
        for (std::size_t i = 0; i < count; ++i) {
            out[i] = w3 * sat3[i];
        }
    } else {
        std::fill_n(out, count, Cf32{0.0f, 0.0f});
    }
}

} // namespace ntn
