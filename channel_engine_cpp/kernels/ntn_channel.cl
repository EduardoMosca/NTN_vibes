// Kernel OpenCL 3.0 do Canal NTN LEO — otimizado para Unified Memory (Intel Arc NEO).
// Executa em paralelo por amostra (ou lote de subquadro de 7680 amostras):
//   1) Atraso variável contínuo por interpolação fracionária cúbica de Farrow (4 taps)
//   2) Rotação de fase Doppler contínua (acumulador base em double)
//   3) Atenuação relativa (FSPL)
//   4) AWGN opcional (xorshift32 + Box-Muller)

inline float2 cmul(float2 a, float2 b) {
    return (float2)(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x);
}

inline float xorshift_uniform(uint* state) {
    uint x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return ((float)(x & 0x00FFFFFFu) + 0.5f) * (1.0f / 16777216.0f);
}

__kernel void ntn_leo_channel(
    __global const float2* restrict ring,
    const uint ring_size,
    const uint base_write_idx,
    __global float2* restrict out,
    const uint count,
    const double delay_start,
    const double delay_step,
    const double phase_start_rad,
    const double doppler_start_hz,
    const double doppler_step_hz,
    const double inv_srate_hz,
    const float gain_start,
    const float gain_step,
    const float noise_std,
    const uint rng_seed,
    const int tdl_enabled,
    const float2 h0,
    const float2 h1,
    const float2 h2,
    const float2 h3,
    const int4 tdl_delays)
{
    const uint i = get_global_id(0);
    if (i >= count) {
        return;
    }

    const double delay = delay_start + delay_step * (double)i;
    const double d_floor = floor(delay);
    const float mu = (float)(delay - d_floor);
    const long d_int = (long)d_floor;

    // Índice de escrita correspondente à amostra i no ring buffer já preenchido.
    const long w = (long)base_write_idx + (long)i;
    const long r0 = (w - d_int) % (long)ring_size;

    const int i_m1 = (int)((r0 + 1 + (long)ring_size) % (long)ring_size);
    const int i_0  = (int)((r0 + (long)ring_size) % (long)ring_size);
    const int i_p1 = (int)((r0 - 1 + (long)ring_size) % (long)ring_size);
    const int i_p2 = (int)((r0 - 2 + (long)ring_size) % (long)ring_size);

    const float2 xm1 = ring[i_m1];
    const float2 x0  = ring[i_0];
    const float2 x1  = ring[i_p1];
    const float2 x2  = ring[i_p2];

    // Filtro de Farrow cúbico (Lagrange 4 taps, forma de Horner).
    const float2 c0 = x0;
    const float2 c1 = (float2)(
        -xm1.x / 3.0f - 0.5f * x0.x + x1.x - x2.x / 6.0f,
        -xm1.y / 3.0f - 0.5f * x0.y + x1.y - x2.y / 6.0f);
    const float2 c2 = (float2)(
        0.5f * xm1.x - x0.x + 0.5f * x1.x,
        0.5f * xm1.y - x0.y + 0.5f * x1.y);
    const float2 c3 = (float2)(
        -xm1.x / 6.0f + 0.5f * x0.x - 0.5f * x1.x + x2.x / 6.0f,
        -xm1.y / 6.0f + 0.5f * x0.y - 0.5f * x1.y + x2.y / 6.0f);

    float2 sample = ((c3 * mu + c2) * mu + c1) * mu + c0;

    if (tdl_enabled != 0) {
        const long r_rs = (long)ring_size;
        const long base = (long)i_0;
        const long r1 = (base - (long)tdl_delays.y + r_rs) % r_rs;
        const long r1n = (r1 - 1 + r_rs) % r_rs;
        const long r2 = (base - (long)tdl_delays.z + r_rs) % r_rs;
        const long r2n = (r2 - 1 + r_rs) % r_rs;
        const long r3 = (base - (long)tdl_delays.w + r_rs) % r_rs;
        const long r3n = (r3 - 1 + r_rs) % r_rs;

        const float2 t1 = mix(ring[r1], ring[r1n], mu);
        const float2 t2 = mix(ring[r2], ring[r2n], mu);
        const float2 t3 = mix(ring[r3], ring[r3n], mu);
        sample = cmul(sample, h0) + cmul(t1, h1) + cmul(t2, h2) + cmul(t3, h3);
    }

    // Fase Doppler acumulada exatamente (integral linear de doppler_start + k*doppler_step).
    const double di = (double)i;
    const double phase = phase_start_rad +
        6.28318530717958647692 * inv_srate_hz * (doppler_start_hz * di + 0.5 * doppler_step_hz * di * (di - 1.0));
    const float p = (float)phase;
    const float2 rot = (float2)(cos(p), sin(p));

    const float gain = gain_start + gain_step * (float)i;
    sample = cmul(sample, rot) * gain;

    if (noise_std > 0.0f) {
        uint st = rng_seed ^ (i * 747796405u + 2891336453u);
        const float u1 = fmax(xorshift_uniform(&st), 1.0e-7f);
        const float u2 = xorshift_uniform(&st);
        const float mag = noise_std * sqrt(-2.0f * log(u1));
        const float ang = 6.2831853f * u2;
        sample += (float2)(mag * cos(ang), mag * sin(ang));
    }

    out[i] = sample;
}
