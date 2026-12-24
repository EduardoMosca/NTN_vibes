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

bool parse_telemetry_json(std::string_view json, TelemetrySample& sample) {
    double v = 0.0;
    if (!extract_number(json, "one_way_delay_us", v)) {
        return false;
    }
    sample.one_way_delay_us = v;
    if (extract_number(json, "seq", v)) sample.seq = static_cast<std::uint64_t>(v);
    if (extract_number(json, "epoch_ms", v)) sample.epoch_ms = static_cast<std::int64_t>(v);
    if (extract_number(json, "elevation_deg", v)) sample.elevation_deg = v;
    if (extract_number(json, "slant_range_m", v)) sample.slant_range_m = v;
    if (extract_number(json, "doppler_shift_dl_hz", v)) sample.doppler_dl_hz = v;
    if (extract_number(json, "doppler_shift_ul_hz", v)) sample.doppler_ul_hz = v;
    if (extract_number(json, "fspl_dl_db", v)) sample.fspl_dl_db = v;
    if (extract_number(json, "atmospheric_loss_db", v)) sample.atmospheric_loss_db = v;

    // Extrai neighbor_satellites[0] se presente (Marco 4 dual-satélite)
    const std::size_t n_pos = json.find("\"neighbor_satellites\"");
    if (n_pos != std::string_view::npos) {
        const std::size_t arr_start = json.find('[', n_pos);
        const std::size_t obj_start = (arr_start != std::string_view::npos) ? json.find('{', arr_start) : std::string_view::npos;
        if (obj_start != std::string_view::npos) {
            const std::string_view sub = json.substr(obj_start);
            if (extract_number(sub, "one_way_delay_us", v)) {
                sample.sat2_one_way_delay_us = v;
                sample.has_sat2 = true;
            }
            if (extract_number(sub, "elevation_deg", v)) sample.sat2_elevation_deg = v;
            if (extract_number(sub, "doppler_shift_dl_hz", v)) sample.sat2_doppler_dl_hz = v;
            if (extract_number(sub, "doppler_shift_ul_hz", v)) sample.sat2_doppler_ul_hz = v;
            if (extract_number(sub, "fspl_dl_db", v)) sample.sat2_fspl_dl_db = v;
        }
    }

    sample.valid = true;
    return true;
}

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
