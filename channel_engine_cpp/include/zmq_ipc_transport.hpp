#pragma once

#include "i_transport.hpp"

#include <atomic>
#include <string>

namespace ntn {

/// Transporte bidirecional lock-step via ZeroMQ REQ/REP sobre ipc:// (sem blocks.throttle).
///   - `in_endpoint`: socket ZMQ_REQ que conecta ao TX (ZMQ_REP) do nó transmissor.
///   - `out_endpoint`: socket ZMQ_REP que faz bind para o RX (ZMQ_REQ) do nó receptor.
class ZmqIpcTransport final : public ITransport {
public:
    ZmqIpcTransport(void* zmq_ctx,
                    std::string in_endpoint,
                    std::string out_endpoint,
                    std::atomic<bool>& running,
                    int poll_timeout_ms = 50);
    ~ZmqIpcTransport() override;

    ZmqIpcTransport(const ZmqIpcTransport&) = delete;
    ZmqIpcTransport& operator=(const ZmqIpcTransport&) = delete;

    bool recv_block(std::vector<Cf32>& out) override;
    bool send_block(const Cf32* data, std::size_t count) override;

private:
    void* zmq_ctx_ = nullptr;
    void* rx_req_ = nullptr;
    void* tx_rep_ = nullptr;
    std::string in_endpoint_;
    std::string out_endpoint_;
    std::atomic<bool>& running_;
    int poll_timeout_ms_;
    bool waiting_for_peer_req_ = false;
};

} // namespace ntn
