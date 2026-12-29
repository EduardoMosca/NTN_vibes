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

std::vector<float> compute_safe_nsat_dl_weights(const std::vector<SatTelemetry>& sats,
                                                double min_elev_deg) {
    const std::size_t n = sats.size();
    std::vector<float> w(n, 0.0f);
    if (n == 0) {
        return w;
    }
    double min_f = 1e9;
    bool any_vis = false;
    for (std::size_t i = 0; i < n; ++i) {
        if (sats[i].visible && sats[i].elev_deg >= min_elev_deg) {
            min_f = std::min(min_f, sats[i].fspl_dl_db);
            any_vis = true;
        }
    }
    if (!any_vis) {
        return w;
    }
    double sum = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        if (sats[i].visible && sats[i].elev_deg >= min_elev_deg) {
            const double amp = std::pow(10.0, -(sats[i].fspl_dl_db - min_f) / 20.0);
            w[i] = static_cast<float>(amp);
            sum += amp;
        }
    }
    if (sum > 1.0) {
        const float inv = static_cast<float>(1.0 / sum);
        for (float& x : w) x *= inv;
    }
    return w;
}

std::vector<float> compute_nsat_ho_weights(int n_sats,
                                           const std::vector<int>& ho_chain_0idx,
                                           int stage,
                                           double stage_elapsed_s,
                                           double ramp_s,
                                           float high_w,
                                           float low_w) {
    std::vector<float> w(static_cast<std::size_t>(std::max(n_sats, 0)), 0.0f);
    if (n_sats <= 0) {
        return w;
    }
    if (ho_chain_0idx.empty()) {
        w[0] = 1.0f;
        return w;
    }
    float hi = std::max(0.0f, high_w);
    float lo = std::max(0.0f, low_w);
    if (hi + lo > 1.0f) {
        const float inv = 1.0f / (hi + lo);
        hi *= inv;
        lo *= inv;
    }
    auto safe_add = [&](int idx, float val) {
        if (idx >= 0 && idx < n_sats) {
            w[static_cast<std::size_t>(idx)] += val;
        }
    };
    if (ho_chain_0idx.size() == 1) {
        safe_add(ho_chain_0idx[0], 1.0f);
        return w;
    }

    auto interp_alpha = [&](double t_s) -> double {
        if (t_s <= 0.0) return 0.0;
        if (ramp_s <= 0.0 || t_s >= ramp_s) return 1.0;
        constexpr double kPi = 3.14159265358979323846;
        return 0.5 * (1.0 - std::cos(kPi * (t_s / ramp_s)));
    };

    const int max_stage = static_cast<int>(ho_chain_0idx.size()) - 1;
    if (stage <= 0) {
        safe_add(ho_chain_0idx[0], hi);
        safe_add(ho_chain_0idx[1], lo);
    } else {
        const int st = std::min(stage, max_stage);
        const double a = interp_alpha(stage_elapsed_s);
        const int prev_s = ho_chain_0idx[static_cast<std::size_t>(st - 1)];
        const int curr_s = ho_chain_0idx[static_cast<std::size_t>(st)];
        if (st < max_stage) {
            // Ex.: (0.85, 0.15, 0.00) -> (0.00, 0.85, 0.15)
            const int next_s = ho_chain_0idx[static_cast<std::size_t>(st + 1)];
            safe_add(prev_s, static_cast<float>((1.0 - a) * hi));
            safe_add(curr_s, static_cast<float>((1.0 - a) * lo + a * hi));
            safe_add(next_s, static_cast<float>(a * lo));
        } else {
            // Último salto: (0.85, 0.15) -> (0.15, 0.85)
            safe_add(prev_s, static_cast<float>((1.0 - a) * hi + a * lo));
            safe_add(curr_s, static_cast<float>((1.0 - a) * lo + a * hi));
        }
    }

    float sum = 0.0f;
    for (float x : w) sum += x;
    if (sum > 1.0f) {
        const float inv = 1.0f / sum;
        for (float& x : w) x *= inv;
    }
    return w;
}

void mix_nsat_dl(const std::vector<const Cf32*>& sat_bufs,
                 const std::vector<float>& weights,
                 Cf32* out,
                 std::size_t count) {
    const std::size_t n = std::min(sat_bufs.size(), weights.size());
    std::vector<std::pair<const Cf32*, float>> active;
    active.reserve(n);
    float sum = 0.0f;
    for (std::size_t s = 0; s < n; ++s) {
        if (sat_bufs[s] != nullptr && weights[s] > 0.0f) {
            active.emplace_back(sat_bufs[s], weights[s]);
            sum += weights[s];
        }
    }
    if (active.empty()) {
        std::fill_n(out, count, Cf32{0.0f, 0.0f});
        return;
    }
    if (sum > 1.0f) {
        const float inv = 1.0f / sum;
        for (auto& kv : active) kv.second *= inv;
    }
    if (active.size() == 1) {
        const Cf32* p0 = active[0].first;
        const float w0 = active[0].second;
        for (std::size_t i = 0; i < count; ++i) out[i] = w0 * p0[i];
    } else if (active.size() == 2) {
        const Cf32* p0 = active[0].first;
        const Cf32* p1 = active[1].first;
        const float w0 = active[0].second;
        const float w1 = active[1].second;
        for (std::size_t i = 0; i < count; ++i) out[i] = w0 * p0[i] + w1 * p1[i];
    } else {
        for (std::size_t i = 0; i < count; ++i) {
            Cf32 acc{0.0f, 0.0f};
            for (const auto& kv : active) {
                acc += kv.second * kv.first[i];
            }
            out[i] = acc;
        }
    }
}

} // namespace ntn
