#pragma once

#include "i_transport.hpp"

#include <cstddef>

namespace ntn {

/// Interface modular de processamento DSP do canal NTN.
/// No Marco 2: linha de atraso fixa sample-exact (FixedDelayLine).
/// No Marco 3: interpolador fracionário Farrow + rotator Doppler + offload OpenCL.
class IChannelDsp {
public:
    virtual ~IChannelDsp() = default;

    /// Processa `count` amostras in-place ou de `in` para `out` (sem descarte/throttle).
    virtual void process(const Cf32* in, Cf32* out, std::size_t count) = 0;

    /// Atraso configurado em amostras.
    virtual std::size_t delay_samples() const = 0;

    /// Contador acumulado de amostras perdidas/descartadas (invariante: 0).
    virtual std::size_t sample_slip() const = 0;
};

} // namespace ntn
