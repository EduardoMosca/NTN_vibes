#include "opencl_leo_dsp.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace ntn {
namespace {
constexpr double kTwoPi = 6.28318530717958647692;

#ifdef NTN_HAS_OPENCL
/// Singleton compartilhado de contexto e programa OpenCL:
/// elimina troca de contexto CUDA/GPU entre os canais DL e UL na matriz N_sat x M_UE,
/// mantendo command queues, kernels e buffers 100% isolados por par (sat, ue).
struct OpenCLSharedRuntime {
    std::mutex mu;
    cl_device_id device = nullptr;
    cl_context context = nullptr;
    std::string device_name;
    std::unordered_map<std::string, cl_program> programs;

    void ensure_initialized() {
        if (context != nullptr) {
            return;
        }
        cl_uint num_platforms = 0;
        if (clGetPlatformIDs(0, nullptr, &num_platforms) != CL_SUCCESS || num_platforms == 0) {
            throw std::runtime_error("No OpenCL platforms available");
        }
        std::vector<cl_platform_id> platforms(num_platforms);
        clGetPlatformIDs(num_platforms, platforms.data(), nullptr);

        cl_device_id dev = nullptr;
        for (cl_platform_id p : platforms) {
            if (clGetDeviceIDs(p, CL_DEVICE_TYPE_GPU, 1, &dev, nullptr) == CL_SUCCESS) {
                break;
            }
        }
        if (!dev) {
            throw std::runtime_error("No OpenCL GPU device found");
        }

        char name_buf[256] = {};
        clGetDeviceInfo(dev, CL_DEVICE_NAME, sizeof(name_buf), name_buf, nullptr);
        cl_int err = CL_SUCCESS;
        cl_context ctx = clCreateContext(nullptr, 1, &dev, nullptr, nullptr, &err);
        if (err != CL_SUCCESS || !ctx) {
            throw std::runtime_error("clCreateContext failed");
        }
        device = dev;
        context = ctx;
        device_name = name_buf;
    }

    cl_program get_or_build_program(const std::string& kernel_path) {
        auto it = programs.find(kernel_path);
        if (it != programs.end()) {
            return it->second;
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

        cl_int err = CL_SUCCESS;
        cl_program prog = clCreateProgramWithSource(context, 1, &src_ptr, &src_len, &err);
        if (err != CL_SUCCESS || !prog) {
            throw std::runtime_error("clCreateProgramWithSource failed");
        }

        err = clBuildProgram(prog, 1, &device, "-cl-fast-relaxed-math", nullptr, nullptr);
        if (err != CL_SUCCESS) {
            std::size_t log_sz = 0;
            clGetProgramBuildInfo(prog, device, CL_PROGRAM_BUILD_LOG, 0, nullptr, &log_sz);
            std::string log(log_sz, '\0');
            clGetProgramBuildInfo(prog, device, CL_PROGRAM_BUILD_LOG, log_sz, log.data(), nullptr);
            clReleaseProgram(prog);
            throw std::runtime_error("clBuildProgram failed: " + log);
        }
        programs.emplace(kernel_path, prog);
        return prog;
    }
};

OpenCLSharedRuntime& shared_opencl_runtime() {
    static auto* runtime = new OpenCLSharedRuntime();
    return *runtime;
}
#endif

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
    OpenCLSharedRuntime& rt = shared_opencl_runtime();
    cl_device_id device = nullptr;
    {
        std::lock_guard<std::mutex> lock(rt.mu);
        rt.ensure_initialized();
        device = rt.device;
        context_ = rt.context;
        device_name_ = rt.device_name;
        program_ = rt.get_or_build_program(kernel_path);
    }

    cl_int err = CL_SUCCESS;
    queue_ = clCreateCommandQueueWithProperties(context_, device, nullptr, &err);
    if (err != CL_SUCCESS || !queue_) {
        throw std::runtime_error("clCreateCommandQueueWithProperties failed");
    }

    kernel_ = clCreateKernel(program_, "ntn_leo_channel", &err);
    if (err != CL_SUCCESS || !kernel_) {
        throw std::runtime_error("clCreateKernel(ntn_leo_channel) failed");
    }

    // Buffers dedicados e 100% isolados por par (sat, ue) dentro do contexto compartilhado.
    const std::size_t ring_bytes = ring_size_ * sizeof(Cf32);
    const std::size_t out_bytes = max_block_ * sizeof(Cf32);
    ring_buf_ = clCreateBuffer(context_, CL_MEM_READ_ONLY, ring_bytes, nullptr, &err);
    if (err != CL_SUCCESS || !ring_buf_) {
        throw std::runtime_error("clCreateBuffer(ring_buf) failed");
    }
    out_buf_ = clCreateBuffer(context_, CL_MEM_WRITE_ONLY, out_bytes, nullptr, &err);
    if (err != CL_SUCCESS || !out_buf_) {
        throw std::runtime_error("clCreateBuffer(out_buf) failed");
    }

    // Zera o ring buffer inicial usando write assíncrono + finish único na inicialização.
    std::vector<float> zeros(ring_size_ * 2, 0.0f);
    err = clEnqueueWriteBuffer(queue_, ring_buf_, CL_TRUE, 0, ring_bytes, zeros.data(), 0, nullptr, nullptr);
    if (err != CL_SUCCESS) {
        throw std::runtime_error("clEnqueueWriteBuffer(ring_buf init) failed");
    }

    // Staging pinned persistente (CL_MEM_ALLOC_HOST_PTR): acelera DMA PCIe na GPU discreta
    // e mantém compatibilidade zero-copy UMA na Intel Arc. Fallback silencioso se indisponível.
    cl_int st_err = CL_SUCCESS;
    in_stage_buf_ = clCreateBuffer(context_, CL_MEM_READ_ONLY | CL_MEM_ALLOC_HOST_PTR, out_bytes, nullptr, &st_err);
    if (st_err == CL_SUCCESS && in_stage_buf_) {
        void* mapped = clEnqueueMapBuffer(queue_, in_stage_buf_, CL_TRUE, CL_MAP_WRITE, 0, out_bytes,
                                          0, nullptr, nullptr, &st_err);
        if (st_err == CL_SUCCESS && mapped) {
            in_stage_ptr_ = static_cast<Cf32*>(mapped);
        } else {
            clReleaseMemObject(in_stage_buf_);
            in_stage_buf_ = nullptr;
        }
    }
    st_err = CL_SUCCESS;
    out_stage_buf_ = clCreateBuffer(context_, CL_MEM_WRITE_ONLY | CL_MEM_ALLOC_HOST_PTR, out_bytes, nullptr, &st_err);
    if (st_err == CL_SUCCESS && out_stage_buf_) {
        void* mapped = clEnqueueMapBuffer(queue_, out_stage_buf_, CL_TRUE, CL_MAP_READ, 0, out_bytes,
                                          0, nullptr, nullptr, &st_err);
        if (st_err == CL_SUCCESS && mapped) {
            out_stage_ptr_ = static_cast<Cf32*>(mapped);
        } else {
            clReleaseMemObject(out_stage_buf_);
            out_stage_buf_ = nullptr;
        }
    }
#endif
}

OpenCLLeoDsp::~OpenCLLeoDsp() {
#ifdef NTN_HAS_OPENCL
    if (queue_ && pending_) {
        clFinish(queue_);
        pending_ = false;
    }
    if (queue_ && in_stage_buf_ && in_stage_ptr_) {
        clEnqueueUnmapMemObject(queue_, in_stage_buf_, in_stage_ptr_, 0, nullptr, nullptr);
        in_stage_ptr_ = nullptr;
    }
    if (queue_ && out_stage_buf_ && out_stage_ptr_) {
        clEnqueueUnmapMemObject(queue_, out_stage_buf_, out_stage_ptr_, 0, nullptr, nullptr);
        out_stage_ptr_ = nullptr;
    }
    if (queue_) {
        clFinish(queue_);
    }
    if (in_stage_buf_) clReleaseMemObject(in_stage_buf_);
    if (out_stage_buf_) clReleaseMemObject(out_stage_buf_);
    if (ring_buf_) clReleaseMemObject(ring_buf_);
    if (out_buf_) clReleaseMemObject(out_buf_);
    if (kernel_) clReleaseKernel(kernel_);
    if (queue_) clReleaseCommandQueue(queue_);
    // program_ e context_ pertencem ao OpenCLSharedRuntime compartilhado.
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

void OpenCLLeoDsp::update_fast_params(float noise_std,
                                      bool tdl_enabled,
                                      const std::array<Cf32, 4>& tdl_taps,
                                      const std::array<int, 4>& tdl_delays) {
    current_.noise_std = noise_std;
    target_.noise_std = noise_std;
    current_.tdl_enabled = tdl_enabled;
    target_.tdl_enabled = tdl_enabled;
    current_.tdl_taps = tdl_taps;
    target_.tdl_taps = tdl_taps;
    current_.tdl_delays = tdl_delays;
    target_.tdl_delays = tdl_delays;
}

void OpenCLLeoDsp::enqueue_process(const Cf32* in, Cf32* out, std::size_t count) {
#ifndef NTN_HAS_OPENCL
    (void)in;
    (void)out;
    (void)count;
#else
    if (count == 0) {
        return;
    }

    // Processa em chunks síncronos caso count > max_block_ (mantém continuidade exata de fase e atraso).
    if (count > max_block_) {
        for (std::size_t offset = 0; offset < count; offset += max_block_) {
            const std::size_t chunk = std::min(max_block_, count - offset);
            enqueue_process(in + offset, out + offset, chunk);
            wait_process();
        }
        return;
    }

    if (pending_) {
        wait_process();
    }

    // 1) Write assíncrono via staging pinned (quando disponível) na command queue dedicada do par (sat, ue).
    const Cf32* write_src = in;
    if (in_stage_ptr_) {
        std::memcpy(in_stage_ptr_, in, count * sizeof(Cf32));
        write_src = in_stage_ptr_;
    }
    const std::size_t base_write = write_idx_;
    const std::size_t first = std::min(count, ring_size_ - base_write);
    const std::size_t first_bytes = first * sizeof(Cf32);
    cl_int err = clEnqueueWriteBuffer(queue_, ring_buf_, CL_FALSE,
                                      base_write * sizeof(Cf32), first_bytes, write_src,
                                      0, nullptr, nullptr);
    if (err != CL_SUCCESS) {
        throw std::runtime_error("clEnqueueWriteBuffer(ring_buf write) failed: " + std::to_string(err));
    }
    if (count > first) {
        const std::size_t rem_bytes = (count - first) * sizeof(Cf32);
        err = clEnqueueWriteBuffer(queue_, ring_buf_, CL_FALSE,
                                   0, rem_bytes, write_src + first,
                                   0, nullptr, nullptr);
        if (err != CL_SUCCESS) {
            throw std::runtime_error("clEnqueueWriteBuffer(ring_buf wrap) failed: " + std::to_string(err));
        }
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
    Cf32* read_dst = out_stage_ptr_ ? out_stage_ptr_ : out;
    err = clEnqueueReadBuffer(queue_, out_buf_, CL_FALSE, 0, out_bytes, read_dst, 0, nullptr, nullptr);
    if (err != CL_SUCCESS) {
        throw std::runtime_error("clEnqueueReadBuffer(out_buf read) failed: " + std::to_string(err));
    }
    clFlush(queue_);
    pending_ = true;
    pending_out_dst_ = out_stage_ptr_ ? out : nullptr;
    pending_count_ = out_stage_ptr_ ? count : 0;

    // Atualiza estado contínuo imediatamente para o próximo bloco.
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

void OpenCLLeoDsp::wait_process() {
#ifdef NTN_HAS_OPENCL
    if (pending_ && queue_) {
        const cl_int err = clFinish(queue_);
        pending_ = false;
        if (err != CL_SUCCESS) {
            pending_out_dst_ = nullptr;
            pending_count_ = 0;
            throw std::runtime_error("clFinish failed: " + std::to_string(err));
        }
        if (out_stage_ptr_ && pending_out_dst_ && pending_count_ > 0) {
            std::memcpy(pending_out_dst_, out_stage_ptr_, pending_count_ * sizeof(Cf32));
        }
        pending_out_dst_ = nullptr;
        pending_count_ = 0;
    }
#endif
}

void OpenCLLeoDsp::process(const Cf32* in, Cf32* out, std::size_t count) {
    enqueue_process(in, out, count);
    wait_process();
}

void OpenCLLeoDsp::advance_phase_only(std::size_t count) {
    if (count == 0) {
        return;
    }
    const double dc = static_cast<double>(count);
    const double inv_srate = 1.0 / srate_hz_;
    const double f_step = (ramp_remaining_ > 0) ? doppler_step_ : 0.0;
    phase_rad_ += kTwoPi * inv_srate * (current_.doppler_hz * dc + 0.5 * f_step * dc * (dc - 1.0));
    phase_rad_ = std::fmod(phase_rad_, kTwoPi);

    if (ramp_remaining_ > count) {
        current_.delay_samples += delay_step_ * dc;
        current_.doppler_hz += doppler_step_ * dc;
        current_.gain_linear += gain_step_ * static_cast<float>(count);
        ramp_remaining_ -= count;
    } else if (ramp_remaining_ > 0) {
        current_.delay_samples = target_.delay_samples;
        current_.doppler_hz = target_.doppler_hz;
        current_.gain_linear = target_.gain_linear;
        ramp_remaining_ = 0;
    }
}

} // namespace ntn
