#include "telemetry_subscriber.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <zmq.h>

namespace ntn {
namespace {

/// Extrator JSON numérico minimalista (sem dependências externas).
bool extract_number(std::string_view json, std::string_view key, double& out) {
    const std::string needle = "\"" + std::string(key) + "\"";
    std::size_t pos = json.find(needle);
    if (pos == std::string_view::npos) {
        return false;
    }
    pos = json.find(':', pos + needle.size());
    if (pos == std::string_view::npos) {
        return false;
    }
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\n' || json[pos] == '\r')) {
        ++pos;
    }
    if (pos >= json.size()) {
        return false;
    }
    const std::string tmp(json.substr(pos, 64));
    char* end_ptr = nullptr;
    const double val = std::strtod(tmp.c_str(), &end_ptr);
    if (end_ptr == tmp.c_str()) {
        return false;
    }
    out = val;
    return true;
}

bool extract_bool(std::string_view json, std::string_view key, bool& out) {
    const std::string needle = "\"" + std::string(key) + "\"";
    std::size_t pos = json.find(needle);
    if (pos == std::string_view::npos) {
        return false;
    }
    pos = json.find(':', pos + needle.size());
    if (pos == std::string_view::npos) {
        return false;
    }
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\n' || json[pos] == '\r')) {
        ++pos;
    }
    if (json.substr(pos, 4) == "true") {
        out = true;
        return true;
    }
    if (json.substr(pos, 5) == "false") {
        out = false;
        return true;
    }
    return false;
}

/// Encontra a chave '}' correspondente a uma '{' respeitando objetos aninhados (ex.: ephemeris_ecef).
std::size_t find_matching_brace(std::string_view json, std::size_t open_pos) {
    if (open_pos >= json.size() || json[open_pos] != '{') {
        return std::string_view::npos;
    }
    int depth = 0;
    bool in_str = false;
    bool escape = false;
    for (std::size_t i = open_pos; i < json.size(); ++i) {
        const char ch = json[i];
        if (in_str) {
            if (escape) {
                escape = false;
            } else if (ch == '\\') {
                escape = true;
            } else if (ch == '"') {
                in_str = false;
            }
            continue;
        }
        if (ch == '"') {
            in_str = true;
        } else if (ch == '{') {
            ++depth;
        } else if (ch == '}') {
            --depth;
            if (depth == 0) {
                return i;
            }
        }
    }
    return std::string_view::npos;
}

/// Extrai o N-ésimo objeto JSON (0-indexed) dentro de um array a partir de `arr_start` ('[').
std::string_view extract_array_object(std::string_view json, std::size_t arr_start, std::size_t index) {
    if (arr_start == std::string_view::npos || arr_start >= json.size() || json[arr_start] != '[') {
        return {};
    }
    std::size_t pos = arr_start + 1;
    std::size_t cur_idx = 0;
    while (pos < json.size()) {
        while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\n' || json[pos] == '\r' || json[pos] == ',')) {
            ++pos;
        }
        if (pos >= json.size() || json[pos] == ']') {
            break;
        }
        if (json[pos] == '{') {
            const std::size_t close_pos = find_matching_brace(json, pos);
            if (close_pos == std::string_view::npos) {
                break;
            }
            if (cur_idx == index) {
                return json.substr(pos, close_pos - pos + 1);
            }
            ++cur_idx;
            pos = close_pos + 1;
        } else {
            break;
        }
    }
    return {};
}

/// Localiza uma chave no nível raiz (depth == 1) do objeto JSON, evitando colisão
/// com chaves aninhadas homônimas (ex.: `"sats"` top-level vs `"ues[].sats"`).
std::size_t find_top_level_key(std::string_view json, std::string_view key) {
    const std::string needle = "\"" + std::string(key) + "\"";
    int brace_depth = 0;
    int bracket_depth = 0;
    bool in_str = false;
    bool escape = false;
    for (std::size_t i = 0; i < json.size(); ++i) {
        const char ch = json[i];
        if (in_str) {
            if (escape) {
                escape = false;
            } else if (ch == '\\') {
                escape = true;
            } else if (ch == '"') {
                in_str = false;
            }
            continue;
        }
        if (ch == '"') {
            if (brace_depth == 1 && bracket_depth == 0 &&
                i + needle.size() <= json.size() &&
                json.substr(i, needle.size()) == needle) {
                std::size_t after = i + needle.size();
                while (after < json.size() &&
                       (json[after] == ' ' || json[after] == '\t' || json[after] == '\n' || json[after] == '\r')) {
                    ++after;
                }
                if (after < json.size() && json[after] == ':') {
                    return i;
                }
            }
            in_str = true;
        } else if (ch == '{') {
            ++brace_depth;
        } else if (ch == '}') {
            --brace_depth;
        } else if (ch == '[') {
            ++bracket_depth;
        } else if (ch == ']') {
            --bracket_depth;
        }
    }
    return std::string_view::npos;
}

void parse_sats_array(std::string_view json, std::size_t arr_start, std::vector<SatTelemetry>& out) {
    out.clear();
    if (arr_start == std::string_view::npos) {
        return;
    }
    double v = 0.0;
    for (std::size_t idx = 0;; ++idx) {
        const std::string_view obj = extract_array_object(json, arr_start, idx);
        if (obj.empty()) break;
        SatTelemetry st;
        st.index = static_cast<int>(idx + 1);
        if (extract_number(obj, "index", v)) st.index = static_cast<int>(v);
        if (extract_number(obj, "pci", v)) st.pci = static_cast<int>(v);
        if (extract_number(obj, "elev_deg", v)) st.elev_deg = v;
        if (extract_number(obj, "range_km", v)) st.range_km = v;
        if (extract_number(obj, "delay_us", v)) st.delay_us = v;
        if (extract_number(obj, "doppler_dl_hz", v)) st.doppler_dl_hz = v;
        if (extract_number(obj, "doppler_ul_hz", v)) st.doppler_ul_hz = v;
        if (extract_number(obj, "fspl_dl_db", v)) st.fspl_dl_db = v;
        bool vis = false;
        if (extract_bool(obj, "visible", vis)) {
            st.visible = vis;
        } else {
            st.visible = (st.elev_deg >= 10.0);
        }
        out.push_back(st);
    }
}

} // namespace

bool parse_telemetry_json(std::string_view json, TelemetrySample& sample) {
    double v = 0.0;
    sample.sats.clear();
    sample.ues.clear();

    // Parseia array genérico `sats[]` no nível raiz (Marco 7) quando presente.
    const std::size_t s_pos = find_top_level_key(json, "sats");
    if (s_pos != std::string_view::npos) {
        const std::size_t arr_start = json.find('[', s_pos);
        parse_sats_array(json, arr_start, sample.sats);
    }

    // Parseia array Multi-UE 3D `ues[]` no nível raiz (Marco 8) quando presente.
    const std::size_t u_pos = find_top_level_key(json, "ues");
    if (u_pos != std::string_view::npos) {
        const std::size_t arr_start = json.find('[', u_pos);
        if (arr_start != std::string_view::npos) {
            for (std::size_t idx = 0;; ++idx) {
                const std::string_view obj = extract_array_object(json, arr_start, idx);
                if (obj.empty()) break;
                UeTelemetry ut;
                ut.ue_idx = static_cast<int>(idx + 1);
                if (extract_number(obj, "ue_idx", v)) ut.ue_idx = static_cast<int>(v);
                const std::size_t us_pos = find_top_level_key(obj, "sats");
                if (us_pos != std::string_view::npos) {
                    const std::size_t us_arr = obj.find('[', us_pos);
                    parse_sats_array(obj, us_arr, ut.sats);
                }
                if (!ut.sats.empty()) {
                    sample.ues.push_back(std::move(ut));
                }
            }
        }
    }

    const bool has_legacy_delay = extract_number(json, "one_way_delay_us", v);
    if (!has_legacy_delay && sample.sats.empty() && sample.ues.empty()) {
        return false;
    }
    if (sample.sats.empty() && !sample.ues.empty()) {
        sample.sats = sample.ues[0].sats;
    }
    if (has_legacy_delay) {
        sample.one_way_delay_us = v;
    } else if (!sample.sats.empty()) {
        sample.one_way_delay_us = sample.sats[0].delay_us;
        sample.elevation_deg = sample.sats[0].elev_deg;
        sample.slant_range_m = sample.sats[0].range_km * 1000.0;
        sample.doppler_dl_hz = sample.sats[0].doppler_dl_hz;
        sample.doppler_ul_hz = sample.sats[0].doppler_ul_hz;
        sample.fspl_dl_db = sample.sats[0].fspl_dl_db;
    }
    if (extract_number(json, "seq", v)) sample.seq = static_cast<std::uint64_t>(v);
    if (extract_number(json, "epoch_ms", v)) sample.epoch_ms = static_cast<std::int64_t>(v);
    if (extract_number(json, "elevation_deg", v)) sample.elevation_deg = v;
    if (extract_number(json, "slant_range_m", v)) sample.slant_range_m = v;
    if (extract_number(json, "doppler_shift_dl_hz", v)) sample.doppler_dl_hz = v;
    if (extract_number(json, "doppler_shift_ul_hz", v)) sample.doppler_ul_hz = v;
    if (extract_number(json, "fspl_dl_db", v)) sample.fspl_dl_db = v;
    if (extract_number(json, "atmospheric_loss_db", v)) sample.atmospheric_loss_db = v;

    // Extrai neighbor_satellites[0] (sat2) e neighbor_satellites[1] (sat3) respeitando objetos aninhados.
    const std::size_t n_pos = json.find("\"neighbor_satellites\"");
    if (n_pos != std::string_view::npos) {
        const std::size_t arr_start = json.find('[', n_pos);
        if (arr_start != std::string_view::npos) {
            const std::string_view obj2 = extract_array_object(json, arr_start, 0);
            if (!obj2.empty()) {
                if (extract_number(obj2, "one_way_delay_us", v)) {
                    sample.sat2_one_way_delay_us = v;
                    sample.has_sat2 = true;
                }
                if (extract_number(obj2, "elevation_deg", v)) sample.sat2_elevation_deg = v;
                if (extract_number(obj2, "slant_range_m", v)) sample.sat2_slant_range_m = v;
                if (extract_number(obj2, "doppler_shift_dl_hz", v)) sample.sat2_doppler_dl_hz = v;
                if (extract_number(obj2, "doppler_shift_ul_hz", v)) sample.sat2_doppler_ul_hz = v;
                if (extract_number(obj2, "fspl_dl_db", v)) sample.sat2_fspl_dl_db = v;
            }
            const std::string_view obj3 = extract_array_object(json, arr_start, 1);
            if (!obj3.empty()) {
                if (extract_number(obj3, "one_way_delay_us", v)) {
                    sample.sat3_one_way_delay_us = v;
                    sample.has_sat3 = true;
                }
                if (extract_number(obj3, "elevation_deg", v)) sample.sat3_elevation_deg = v;
                if (extract_number(obj3, "slant_range_m", v)) sample.sat3_slant_range_m = v;
                if (extract_number(obj3, "doppler_shift_dl_hz", v)) sample.sat3_doppler_dl_hz = v;
                if (extract_number(obj3, "doppler_shift_ul_hz", v)) sample.sat3_doppler_ul_hz = v;
                if (extract_number(obj3, "fspl_dl_db", v)) sample.sat3_fspl_dl_db = v;
            }
        }
    }

    // Se `sats[]` não veio mas os campos legados existem, espelha em `sats[]` para consumo uniforme.
    if (sample.sats.empty() && has_legacy_delay) {
        sample.sats.push_back({1, 1, sample.elevation_deg, sample.slant_range_m / 1000.0,
                               sample.one_way_delay_us, sample.doppler_dl_hz, sample.doppler_ul_hz,
                               sample.fspl_dl_db, sample.elevation_deg >= 10.0});
        if (sample.has_sat2) {
            sample.sats.push_back({2, 2, sample.sat2_elevation_deg, sample.sat2_slant_range_m / 1000.0,
                                   sample.sat2_one_way_delay_us, sample.sat2_doppler_dl_hz, sample.sat2_doppler_ul_hz,
                                   sample.sat2_fspl_dl_db, sample.sat2_elevation_deg >= 10.0});
        }
        if (sample.has_sat3) {
            sample.sats.push_back({3, 3, sample.sat3_elevation_deg, sample.sat3_slant_range_m / 1000.0,
                                   sample.sat3_one_way_delay_us, sample.sat3_doppler_dl_hz, sample.sat3_doppler_ul_hz,
                                   sample.sat3_fspl_dl_db, sample.sat3_elevation_deg >= 10.0});
        }
    }

    sample.valid = true;
    return true;
}

namespace {

} // namespace

TelemetrySubscriber::TelemetrySubscriber(void* zmq_ctx, std::string endpoint, std::atomic<bool>& running)
    : zmq_ctx_(zmq_ctx), endpoint_(std::move(endpoint)), running_(running) {
    thread_ = std::thread(&TelemetrySubscriber::run_loop, this);
}

TelemetrySubscriber::~TelemetrySubscriber() {
    if (thread_.joinable()) {
        thread_.join();
    }
}

TelemetrySample TelemetrySubscriber::latest() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return latest_;
}

void TelemetrySubscriber::run_loop() {
    void* sub = zmq_socket(zmq_ctx_, ZMQ_SUB);
    if (!sub) {
        return;
    }
    const int linger = 0;
    zmq_setsockopt(sub, ZMQ_LINGER, &linger, sizeof(linger));
    constexpr const char* kTopic = "ntn.telemetry.v1";
    zmq_setsockopt(sub, ZMQ_SUBSCRIBE, kTopic, std::strlen(kTopic));
    if (zmq_connect(sub, endpoint_.c_str()) != 0) {
        zmq_close(sub);
        return;
    }

    zmq_pollitem_t item{sub, 0, ZMQ_POLLIN, 0};
    while (running_.load(std::memory_order_relaxed)) {
        const int rc = zmq_poll(&item, 1, 50);
        if (rc <= 0) {
            if (rc < 0 && errno != EINTR) break;
            continue;
        }
        zmq_msg_t topic_msg;
        zmq_msg_t body_msg;
        zmq_msg_init(&topic_msg);
        zmq_msg_init(&body_msg);
        const int n1 = zmq_msg_recv(&topic_msg, sub, 0);
        int more = 0;
        std::size_t more_sz = sizeof(more);
        zmq_getsockopt(sub, ZMQ_RCVMORE, &more, &more_sz);
        if (n1 >= 0 && more) {
            const int n2 = zmq_msg_recv(&body_msg, sub, 0);
            if (n2 > 0) {
                std::string_view json(static_cast<const char*>(zmq_msg_data(&body_msg)),
                                      static_cast<std::size_t>(n2));
                TelemetrySample parsed;
                if (parse_telemetry_json(json, parsed)) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    latest_ = parsed;
                }
            }
        }
        zmq_msg_close(&topic_msg);
        zmq_msg_close(&body_msg);
    }
    zmq_close(sub);
}

} // namespace ntn
