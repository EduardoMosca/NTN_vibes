#include "zmq_ipc_transport.hpp"

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <utility>
#include <zmq.h>

namespace ntn {

ZmqIpcTransport::ZmqIpcTransport(void* zmq_ctx,
                                 std::string in_endpoint,
                                 std::string out_endpoint,
                                 std::atomic<bool>& running,
                                 int poll_timeout_ms)
    : zmq_ctx_(zmq_ctx),
      in_endpoint_(std::move(in_endpoint)),
      out_endpoint_(std::move(out_endpoint)),
      running_(running),
      poll_timeout_ms_(poll_timeout_ms) {
    rx_req_ = zmq_socket(zmq_ctx_, ZMQ_REQ);
    if (!rx_req_) {
        throw std::runtime_error(std::string("zmq_socket(ZMQ_REQ) failed: ") + zmq_strerror(errno));
    }
    tx_rep_ = zmq_socket(zmq_ctx_, ZMQ_REP);
    if (!tx_rep_) {
        zmq_close(rx_req_);
        rx_req_ = nullptr;
        throw std::runtime_error(std::string("zmq_socket(ZMQ_REP) failed: ") + zmq_strerror(errno));
    }

    const int linger = 0;
    const int rcvhwm = 4;
    const int sndhwm = 4;
    zmq_setsockopt(rx_req_, ZMQ_LINGER, &linger, sizeof(linger));
    zmq_setsockopt(tx_rep_, ZMQ_LINGER, &linger, sizeof(linger));
    zmq_setsockopt(rx_req_, ZMQ_RCVHWM, &rcvhwm, sizeof(rcvhwm));
    zmq_setsockopt(tx_rep_, ZMQ_SNDHWM, &sndhwm, sizeof(sndhwm));

    if (zmq_bind(tx_rep_, out_endpoint_.c_str()) != 0) {
        const std::string err = zmq_strerror(errno);
        zmq_close(rx_req_);
        zmq_close(tx_rep_);
        rx_req_ = nullptr;
        tx_rep_ = nullptr;
        throw std::runtime_error("zmq_bind(" + out_endpoint_ + ") failed: " + err);
    }

    if (zmq_connect(rx_req_, in_endpoint_.c_str()) != 0) {
        const std::string err = zmq_strerror(errno);
        zmq_close(rx_req_);
        zmq_close(tx_rep_);
        rx_req_ = nullptr;
        tx_rep_ = nullptr;
        throw std::runtime_error("zmq_connect(" + in_endpoint_ + ") failed: " + err);
    }
}

ZmqIpcTransport::~ZmqIpcTransport() {
    if (rx_req_) {
        zmq_close(rx_req_);
    }
    if (tx_rep_) {
        zmq_close(tx_rep_);
    }
}

bool ZmqIpcTransport::recv_block(std::vector<Cf32>& out) {
    // 1) Primeiro aguarda o pedido (REQ vazio) do consumidor em tx_rep_.
    //    Isso garante backpressure natural sem blocks.throttle.
    if (!waiting_for_peer_req_) {
        zmq_pollitem_t item{tx_rep_, 0, ZMQ_POLLIN, 0};
        while (running_.load(std::memory_order_relaxed)) {
            const int rc = zmq_poll(&item, 1, poll_timeout_ms_);
            if (rc < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (rc == 0) continue;
            zmq_msg_t req_msg;
            zmq_msg_init(&req_msg);
            const int recv_rc = zmq_msg_recv(&req_msg, tx_rep_, 0);
            zmq_msg_close(&req_msg);
            if (recv_rc < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            waiting_for_peer_req_ = true;
            break;
        }
        if (!waiting_for_peer_req_) {
            return false;
        }
    }

    // 2) Solicita o próximo bloco I/Q ao produtor (REQ vazio em rx_req_).
    unsigned char dummy = 0;
    if (zmq_send(rx_req_, &dummy, sizeof(dummy), 0) < 0) {
        return false;
    }

    // 3) Recebe as amostras cf32 do produtor.
    zmq_pollitem_t item{rx_req_, 0, ZMQ_POLLIN, 0};
    while (running_.load(std::memory_order_relaxed)) {
        const int rc = zmq_poll(&item, 1, poll_timeout_ms_);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (rc == 0) continue;

        zmq_msg_t msg;
        zmq_msg_init(&msg);
        const int bytes = zmq_msg_recv(&msg, rx_req_, 0);
        if (bytes < 0) {
            zmq_msg_close(&msg);
            if (errno == EINTR) continue;
            return false;
        }
        const std::size_t sample_count = static_cast<std::size_t>(bytes) / sizeof(Cf32);
        out.resize(sample_count);
        if (sample_count > 0) {
            std::memcpy(out.data(), zmq_msg_data(&msg), sample_count * sizeof(Cf32));
        }
        zmq_msg_close(&msg);
        return true;
    }
    return false;
}

bool ZmqIpcTransport::send_block(const Cf32* data, std::size_t count) {
    zmq_msg_t msg;
    const std::size_t bytes = count * sizeof(Cf32);
    if (zmq_msg_init_size(&msg, bytes) != 0) {
        return false;
    }
    if (bytes > 0) {
        std::memcpy(zmq_msg_data(&msg), data, bytes);
    }
    const int rc = zmq_msg_send(&msg, tx_rep_, 0);
    zmq_msg_close(&msg);
    if (rc < 0) {
        return false;
    }
    waiting_for_peer_req_ = false;
    return true;
}

} // namespace ntn
