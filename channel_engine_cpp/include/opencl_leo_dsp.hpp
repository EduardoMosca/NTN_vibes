#pragma once

#include "dynamic_leo_dsp.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

#ifdef NTN_HAS_OPENCL
#define CL_TARGET_OPENCL_VERSION 300
#include <CL/cl.h>
#endif

namespace ntn {

/// Motor DSP LEO acelerado via OpenCL 3.0 (Unified Memory CL_MEM_ALLOC_HOST_PTR na Intel Arc).
/// Todos os buffers são pré-alocados no construtor (zero clCreateBuffer no loop real-time).
class OpenCLLeoDsp final : public IChannelDsp {
public:
    OpenCLLeoDsp(double srate_hz,
                 std::size_t max_delay_samples,
                 std::size_t max_block_samples,
                 const LeoChannelParams& initial_params,
                 const std::string& kernel_path);
    ~OpenCLLeoDsp() override;

    OpenCLLeoDsp(const OpenCLLeoDsp&) = delete;
    OpenCLLeoDsp& operator=(const OpenCLLeoDsp&) = delete;

    void set_target_params(const LeoChannelParams& target, std::size_t ramp_samples = 76800);
    void update_fast_params(float noise_std,
                            bool tdl_enabled,
                            const std::array<Cf32, 4>& tdl_taps,
                            const std::array<int, 4>& tdl_delays = {{0, 2, 5, 9}});
    void set_rng_seed(std::uint32_t seed) { rng_seed_ = (seed == 0u) ? 0xA5A55A5Au : seed; }

    void process(const Cf32* in, Cf32* out, std::size_t count) override;
    void enqueue_process(const Cf32* in, Cf32* out, std::size_t count);
    void wait_process();
    void advance_phase_only(std::size_t count);
    std::size_t delay_samples() const override { return static_cast<std::size_t>(current_.delay_samples + 0.5); }
    double delay_samples_exact() const { return current_.delay_samples; }
    double doppler_hz() const { return current_.doppler_hz; }
    double phase_rad() const { return phase_rad_; }
    std::size_t sample_slip() const override { return 0; }
    std::string device_name() const { return device_name_; }

    static bool is_available();

private:
    double srate_hz_;
    std::size_t ring_size_;
    std::size_t max_block_;
    std::size_t write_idx_ = 0;

    LeoChannelParams current_;
    LeoChannelParams target_;
    double delay_step_ = 0.0;
    double doppler_step_ = 0.0;
    float gain_step_ = 0.0f;
    std::size_t ramp_remaining_ = 0;

    double phase_rad_ = 0.0;
    std::uint32_t rng_seed_ = 0xA5A55A5Au;
    std::string device_name_;
    bool pending_ = false;
    Cf32* pending_out_dst_ = nullptr;
    std::size_t pending_count_ = 0;

#ifdef NTN_HAS_OPENCL
    cl_context context_ = nullptr; // owned by shared runtime singleton
    cl_command_queue queue_ = nullptr;
    cl_program program_ = nullptr; // owned by shared runtime singleton
    cl_kernel kernel_ = nullptr;
    cl_mem ring_buf_ = nullptr;
    cl_mem out_buf_ = nullptr;
    cl_mem in_stage_buf_ = nullptr;
    cl_mem out_stage_buf_ = nullptr;
    Cf32* in_stage_ptr_ = nullptr;
    Cf32* out_stage_ptr_ = nullptr;
#endif
};

} // namespace ntn
