#include "opencl_leo_dsp.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace ntn {
namespace {
constexpr double kTwoPi = 6.28318530717958647692;
} // namespace

bool OpenCLLeoDsp::is_available() {
#ifdef NTN_HAS_OPENCL
    cl_uint num_platforms = 0;
    if (clGetPlatformIDs(0, nullptr, &num_platforms) != CL_SUCCESS || num_platforms == 0) {
        return false;
    }
    std::vector<cl_platform_id> platforms(num_platforms);
    if (clGetPlatformIDs(num_platforms, platforms.data(), nullptr) != CL_SUCCESS) {
        return false;
    }
    for (cl_platform_id p : platforms) {
        cl_uint num_devs = 0;
        if (clGetDeviceIDs(p, CL_DEVICE_TYPE_GPU, 0, nullptr, &num_devs) == CL_SUCCESS && num_devs > 0) {
            return true;
        }
    }
    return false;
#else
    return false;
#endif
}

OpenCLLeoDsp::OpenCLLeoDsp(double srate_hz,
                           std::size_t max_delay_samples,
                           std::size_t max_block_samples,
                           const LeoChannelParams& initial_params,
                           const std::string& kernel_path)
    : srate_hz_(srate_hz),
      ring_size_(max_delay_samples + max_block_samples + 32),
      max_block_(max_block_samples),
      current_(initial_params),
      target_(initial_params) {
#ifndef NTN_HAS_OPENCL
    (void)kernel_path;
    throw std::runtime_error("OpenCL backend requested, but channel_engine_cpp was built without opencl-headers.");
#else
    cl_uint num_platforms = 0;
    if (clGetPlatformIDs(0, nullptr, &num_platforms) != CL_SUCCESS || num_platforms == 0) {
        throw std::runtime_error("No OpenCL platforms available");
    }
    std::vector<cl_platform_id> platforms(num_platforms);
    clGetPlatformIDs(num_platforms, platforms.data(), nullptr);

    cl_device_id device = nullptr;
    for (cl_platform_id p : platforms) {
        if (clGetDeviceIDs(p, CL_DEVICE_TYPE_GPU, 1, &device, nullptr) == CL_SUCCESS) {
            break;
        }
    }
    if (!device) {
        throw std::runtime_error("No OpenCL GPU device found");
    }

    char name_buf[256] = {};
    clGetDeviceInfo(device, CL_DEVICE_NAME, sizeof(name_buf), name_buf, nullptr);
    device_name_ = name_buf;

    cl_int err = CL_SUCCESS;
    context_ = clCreateContext(nullptr, 1, &device, nullptr, nullptr, &err);
    if (err != CL_SUCCESS) {
        throw std::runtime_error("clCreateContext failed");
    }

    queue_ = clCreateCommandQueueWithProperties(context_, device, nullptr, &err);
    if (err != CL_SUCCESS) {
        throw std::runtime_error("clCreateCommandQueueWithProperties failed");
    }

    std::ifstream ifs(kernel_path);
    if (!ifs) {
        throw std::runtime_error("Failed to open OpenCL kernel: " + kernel_path);
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const std::string src = oss.str();
    const char* src_ptr = src.c_str();
    const std::size_t src_len = src.size();

    program_ = clCreateProgramWithSource(context_, 1, &src_ptr, &src_len, &err);
    if (err != CL_SUCCESS) {
        throw std::runtime_error("clCreateProgramWithSource failed");
    }

    err = clBuildProgram(program_, 1, &device, "-cl-fast-relaxed-math", nullptr, nullptr);
    if (err != CL_SUCCESS) {
        std::size_t log_sz = 0;
        clGetProgramBuildInfo(program_, device, CL_PROGRAM_BUILD_LOG, 0, nullptr, &log_sz);
        std::string log(log_sz, '\0');
        clGetProgramBuildInfo(program_, device, CL_PROGRAM_BUILD_LOG, log_sz, log.data(), nullptr);
        throw std::runtime_error("clBuildProgram failed: " + log);
    }

    kernel_ = clCreateKernel(program_, "ntn_leo_channel", &err);
    if (err != CL_SUCCESS) {
        throw std::runtime_error("clCreateKernel(ntn_leo_channel) failed");
    }

    // Unified Memory (CL_MEM_ALLOC_HOST_PTR): zero cópia discreta PCIe na Intel Arc.
    const std::size_t ring_bytes = ring_size_ * sizeof(Cf32);
    const std::size_t out_bytes = max_block_ * sizeof(Cf32);
    ring_buf_ = clCreateBuffer(context_, CL_MEM_READ_ONLY | CL_MEM_ALLOC_HOST_PTR, ring_bytes, nullptr, &err);
    if (err != CL_SUCCESS) {
        throw std::runtime_error("clCreateBuffer(ring_buf) failed");
    }
    out_buf_ = clCreateBuffer(context_, CL_MEM_WRITE_ONLY | CL_MEM_ALLOC_HOST_PTR, out_bytes, nullptr, &err);
    if (err != CL_SUCCESS) {
        throw std::runtime_error("clCreateBuffer(out_buf) failed");
    }

    // Zera o ring buffer inicial usando map/unmap explícito (conformidade OpenCL 3.0).
    void* init_ptr = clEnqueueMapBuffer(
        queue_, ring_buf_, CL_TRUE, CL_MAP_WRITE, 0, ring_bytes, 0, nullptr, nullptr, &err);
    if (err != CL_SUCCESS || !init_ptr) {
        throw std::runtime_error("clEnqueueMapBuffer(ring_buf init) failed");
    }
    std::fill_n(static_cast<float*>(init_ptr), ring_size_ * 2, 0.0f);
    clEnqueueUnmapMemObject(queue_, ring_buf_, init_ptr, 0, nullptr, nullptr);
    clFinish(queue_);
#endif
}

OpenCLLeoDsp::~OpenCLLeoDsp() {
#ifdef NTN_HAS_OPENCL
    if (ring_buf_) clReleaseMemObject(ring_buf_);
    if (out_buf_) clReleaseMemObject(out_buf_);
    if (kernel_) clReleaseKernel(kernel_);
    if (program_) clReleaseProgram(program_);
    if (queue_) clReleaseCommandQueue(queue_);
    if (context_) clReleaseContext(context_);
#endif
}

void OpenCLLeoDsp::set_target_params(const LeoChannelParams& target, std::size_t ramp_samples) {
    target_ = target;
    target_.delay_samples = std::clamp(target_.delay_samples, 0.0, static_cast<double>(ring_size_ - max_block_ - 16));
    current_.noise_std = target_.noise_std;
    current_.tdl_enabled = target_.tdl_enabled;
    current_.tdl_taps = target_.tdl_taps;
    current_.tdl_delays = target_.tdl_delays;
    if (ramp_samples == 0) {
        current_ = target_;
        delay_step_ = 0.0;
        doppler_step_ = 0.0;
        gain_step_ = 0.0f;
        ramp_remaining_ = 0;
        return;
    }
    const double inv = 1.0 / static_cast<double>(ramp_samples);
    delay_step_ = (target_.delay_samples - current_.delay_samples) * inv;
    doppler_step_ = (target_.doppler_hz - current_.doppler_hz) * inv;
    gain_step_ = (target_.gain_linear - current_.gain_linear) * static_cast<float>(inv);
    ramp_remaining_ = ramp_samples;
}

void OpenCLLeoDsp::update_fast_params(float noise_std, bool tdl_enabled, const std::array<Cf32, 4>& tdl_taps) {
    current_.noise_std = noise_std;
    target_.noise_std = noise_std;
    current_.tdl_enabled = tdl_enabled;
    target_.tdl_enabled = tdl_enabled;
    current_.tdl_taps = tdl_taps;
    target_.tdl_taps = tdl_taps;
}

void OpenCLLeoDsp::process(const Cf32* in, Cf32* out, std::size_t count) {
#ifndef NTN_HAS_OPENCL
    (void)in;
    (void)out;
    (void)count;
#else
    if (count == 0) {
        return;
    }

    // Processa em chunks caso count > max_block_ (mantém continuidade exata de fase e atraso).
    if (count > max_block_) {
        for (std::size_t offset = 0; offset < count; offset += max_block_) {
            const std::size_t chunk = std::min(max_block_, count - offset);
            process(in + offset, out + offset, chunk);
        }
        return;
    }

    // 1) Atualiza apenas a janela nova no ring buffer em Unified Memory (conformidade OpenCL 3.0).
    const std::size_t base_write = write_idx_;
    const std::size_t first = std::min(count, ring_size_ - base_write);
    const std::size_t first_bytes = first * sizeof(Cf32);
    cl_int err = CL_SUCCESS;
    void* p1 = clEnqueueMapBuffer(queue_, ring_buf_, CL_TRUE, CL_MAP_WRITE_INVALIDATE_REGION,
                                  base_write * sizeof(Cf32), first_bytes, 0, nullptr, nullptr, &err);
    if (err != CL_SUCCESS || !p1) {
        throw std::runtime_error("clEnqueueMapBuffer(ring_buf write) failed");
    }
    std::memcpy(p1, in, first_bytes);
    clEnqueueUnmapMemObject(queue_, ring_buf_, p1, 0, nullptr, nullptr);
    if (count > first) {
        const std::size_t rem_bytes = (count - first) * sizeof(Cf32);
        void* p2 = clEnqueueMapBuffer(queue_, ring_buf_, CL_TRUE, CL_MAP_WRITE_INVALIDATE_REGION,
                                      0, rem_bytes, 0, nullptr, nullptr, &err);
        if (err != CL_SUCCESS || !p2) {
            throw std::runtime_error("clEnqueueMapBuffer(ring_buf wrap) failed");
        }
        std::memcpy(p2, in + first, rem_bytes);
        clEnqueueUnmapMemObject(queue_, ring_buf_, p2, 0, nullptr, nullptr);
    }

    const cl_uint rs = static_cast<cl_uint>(ring_size_);
    const cl_uint bw = static_cast<cl_uint>(base_write);
    const cl_uint cnt = static_cast<cl_uint>(count);
    const double inv_srate = 1.0 / srate_hz_;
    const double d_step = (ramp_remaining_ > 0) ? delay_step_ : 0.0;
    const double f_step = (ramp_remaining_ > 0) ? doppler_step_ : 0.0;
    const float g_step = (ramp_remaining_ > 0) ? gain_step_ : 0.0f;
    const cl_uint seed = rng_seed_++;

    const cl_int tdl_en = current_.tdl_enabled ? 1 : 0;
    const cl_float2 h0 = {{current_.tdl_taps[0].real(), current_.tdl_taps[0].imag()}};
    const cl_float2 h1 = {{current_.tdl_taps[1].real(), current_.tdl_taps[1].imag()}};
    const cl_float2 h2 = {{current_.tdl_taps[2].real(), current_.tdl_taps[2].imag()}};
    const cl_float2 h3 = {{current_.tdl_taps[3].real(), current_.tdl_taps[3].imag()}};
    const cl_int4 tdl_d = {{current_.tdl_delays[0], current_.tdl_delays[1], current_.tdl_delays[2], current_.tdl_delays[3]}};

    clSetKernelArg(kernel_, 0, sizeof(cl_mem), &ring_buf_);
    clSetKernelArg(kernel_, 1, sizeof(cl_uint), &rs);
    clSetKernelArg(kernel_, 2, sizeof(cl_uint), &bw);
    clSetKernelArg(kernel_, 3, sizeof(cl_mem), &out_buf_);
    clSetKernelArg(kernel_, 4, sizeof(cl_uint), &cnt);
    clSetKernelArg(kernel_, 5, sizeof(double), &current_.delay_samples);
    clSetKernelArg(kernel_, 6, sizeof(double), &d_step);
    clSetKernelArg(kernel_, 7, sizeof(double), &phase_rad_);
    clSetKernelArg(kernel_, 8, sizeof(double), &current_.doppler_hz);
    clSetKernelArg(kernel_, 9, sizeof(double), &f_step);
    clSetKernelArg(kernel_, 10, sizeof(double), &inv_srate);
    clSetKernelArg(kernel_, 11, sizeof(float), &current_.gain_linear);
    clSetKernelArg(kernel_, 12, sizeof(float), &g_step);
    clSetKernelArg(kernel_, 13, sizeof(float), &current_.noise_std);
    clSetKernelArg(kernel_, 14, sizeof(cl_uint), &seed);
    clSetKernelArg(kernel_, 15, sizeof(cl_int), &tdl_en);
    clSetKernelArg(kernel_, 16, sizeof(cl_float2), &h0);
    clSetKernelArg(kernel_, 17, sizeof(cl_float2), &h1);
    clSetKernelArg(kernel_, 18, sizeof(cl_float2), &h2);
    clSetKernelArg(kernel_, 19, sizeof(cl_float2), &h3);
    clSetKernelArg(kernel_, 20, sizeof(cl_int4), &tdl_d);

    const std::size_t global_work = count;
    err = clEnqueueNDRangeKernel(queue_, kernel_, 1, nullptr, &global_work, nullptr, 0, nullptr, nullptr);
    if (err != CL_SUCCESS) {
        throw std::runtime_error("clEnqueueNDRangeKernel failed: " + std::to_string(err));
    }

    const std::size_t out_bytes = count * sizeof(Cf32);
    void* out_ptr = clEnqueueMapBuffer(
        queue_, out_buf_, CL_TRUE, CL_MAP_READ, 0, out_bytes, 0, nullptr, nullptr, &err);
    if (err != CL_SUCCESS || !out_ptr) {
        throw std::runtime_error("clEnqueueMapBuffer(out_buf read) failed");
    }
    std::memcpy(out, out_ptr, out_bytes);
    clEnqueueUnmapMemObject(queue_, out_buf_, out_ptr, 0, nullptr, nullptr);

    // Atualiza estado contínuo para o próximo bloco.
    const double dc = static_cast<double>(count);
    phase_rad_ += kTwoPi * inv_srate * (current_.doppler_hz * dc + 0.5 * f_step * dc * (dc - 1.0));
    phase_rad_ = std::fmod(phase_rad_, kTwoPi);

    write_idx_ = (base_write + count) % ring_size_;
    if (ramp_remaining_ > count) {
        current_.delay_samples += d_step * dc;
        current_.doppler_hz += f_step * dc;
        current_.gain_linear += g_step * static_cast<float>(count);
        ramp_remaining_ -= count;
    } else if (ramp_remaining_ > 0) {
        current_.delay_samples = target_.delay_samples;
        current_.doppler_hz = target_.doppler_hz;
        current_.gain_linear = target_.gain_linear;
        ramp_remaining_ = 0;
    }
#endif
}

} // namespace ntn
