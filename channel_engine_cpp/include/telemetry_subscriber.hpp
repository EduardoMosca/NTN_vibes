#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace ntn {

/// Telemetria genérica por satélite (Marco 7: array `sats[]` de tamanho N dinâmico).
struct SatTelemetry {
    int index = 0;
    int pci = 0;
    double elev_deg = -90.0;
    double range_km = 0.0;
    double delay_us = 2001.384;
    double doppler_dl_hz = 0.0;
    double doppler_ul_hz = 0.0;
    double fspl_dl_db = 165.0;
    bool visible = false;
};

/// Telemetria por UE em matriz N_sat x M_UE (Marco 8: array `ues[]` em ntn.telemetry.v1).
struct UeTelemetry {
    int ue_idx = 1;
    std::vector<SatTelemetry> sats;
};

/// Snapshot de telemetria orbital consumido pelo motor de canal (ntn.telemetry.v1).
struct TelemetrySample {
    std::uint64_t seq = 0;
    std::int64_t epoch_ms = 0;
    double elevation_deg = 90.0;
    double slant_range_m = 600000.0;
    double one_way_delay_us = 2001.384;
    double doppler_dl_hz = 0.0;
    double doppler_ul_hz = 0.0;
    double fspl_dl_db = 154.8;
    double atmospheric_loss_db = 0.04;
    // Satélite vizinho opcional (Marco 4/5/6: neighbor_satellites[0])
    bool has_sat2 = false;
    double sat2_elevation_deg = 0.0;
    double sat2_slant_range_m = 600000.0;
    double sat2_one_way_delay_us = 2001.384;
    double sat2_doppler_dl_hz = 0.0;
    double sat2_doppler_ul_hz = 0.0;
    double sat2_fspl_dl_db = 165.0;
    // Terceiro satélite opcional (Marco 6: neighbor_satellites[1])
    bool has_sat3 = false;
    double sat3_elevation_deg = 0.0;
    double sat3_slant_range_m = 600000.0;
    double sat3_one_way_delay_us = 2001.384;
    double sat3_doppler_dl_hz = 0.0;
    double sat3_doppler_ul_hz = 0.0;
    double sat3_fspl_dl_db = 165.0;
    // Array dinâmico N-satélite (Marco 7: campo `sats[]` em ntn.telemetry.v1)
    std::vector<SatTelemetry> sats;
    // Array dinâmico Multi-UE 3D (Marco 8: campo `ues[]` em ntn.telemetry.v1)
    std::vector<UeTelemetry> ues;
    bool valid = false;
};

/// Parser JSON `ntn.telemetry.v1` (exposto para testes unitários).
bool parse_telemetry_json(std::string_view json, TelemetrySample& sample);

/// Assinante ZMQ SUB em thread dedicada (não bloqueia o loop I/Q).
class TelemetrySubscriber {
public:
    TelemetrySubscriber(void* zmq_ctx, std::string endpoint, std::atomic<bool>& running);
    ~TelemetrySubscriber();

    TelemetrySubscriber(const TelemetrySubscriber&) = delete;
    TelemetrySubscriber& operator=(const TelemetrySubscriber&) = delete;

    TelemetrySample latest() const;

private:
    void run_loop();

    void* zmq_ctx_ = nullptr;
    std::string endpoint_;
    std::atomic<bool>& running_;
    mutable std::mutex mutex_;
    TelemetrySample latest_;
    std::thread thread_;
};

} // namespace ntn
