#pragma once

#include <complex>
#include <cstddef>
#include <vector>

namespace ntn {

using Cf32 = std::complex<float>;

/// Interface abstrata de transporte I/Q (ZMQ ipc:// hoje; POSIX SHM opcional no futuro).
class ITransport {
public:
    virtual ~ITransport() = default;

    /// Recebe um bloco de amostras cf32 do produtor (backpressure REQ/REP).
    /// Retorna false em caso de encerramento solicitado ou erro fatal.
    virtual bool recv_block(std::vector<Cf32>& out) = 0;

    /// Entrega um bloco de amostras cf32 ao consumidor (backpressure REQ/REP).
    /// Retorna false em caso de encerramento solicitado ou erro fatal.
    virtual bool send_block(const Cf32* data, std::size_t count) = 0;
};

} // namespace ntn
