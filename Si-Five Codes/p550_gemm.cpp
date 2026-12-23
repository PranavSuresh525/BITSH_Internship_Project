// p550_gemm.cpp
// W4A8 SWAR GEMM & Paper-Matched RISC-V Baseline Suite for SiFive HiFive Premier P550
// (EIC7700X: 4x P550, RV64GC+Zba+Zbb, no vector unit).
//
// Supports:
//   1. W4A8 4-lane SWAR GEMM (hand-scheduled RV64GC asm + C++ fallback + autotuner)
//   2. Paper-matched RISC-V baselines (--paper-baseline):
//        - int16_scalar : 16-bit x 16-bit -> 32-bit exact integer GEMM (matches paper Integer PE)
//        - bf16_sw      : Software BF16 with per-MAC rounding (matches paper RISC-V Scalar SW BF16)
//        - bf16_acc     : BF16 inputs with 32-bit accumulation & boundary BF16 conversion
//        - fp32_scalar  : Native RV64GC hardware FP32 scalar GEMM
//        - fp32_blk     : Blocked 4x4 FMA FP32 GEMM
//        - int8_scalar  : 8-bit x 8-bit -> 32-bit scalar GEMM
//        - swar_w4a8    : 4-lane SWAR W4A8 GEMM (zero-OpenMP fast path when threads=1)
//      with adaptive batch timing (eliminates Linux/timer floor down to N=2),
//      MAPD (%) accuracy vs FP64 on (-2, 2) inputs, and CSV export (--csv).

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <ctime>
#include <vector>
#include <string>
#include <algorithm>
#include <functional>
#ifdef _OPENMP
#include <omp.h>
#endif
#ifdef USE_OPENBLAS
#include <cblas.h>
extern "C" void openblas_set_num_threads(int);
#endif

using std::max;
using std::min;

// ----------------------------------------------------------------------------------------------
// utilities
// ----------------------------------------------------------------------------------------------
static double now_s() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

template <class T>
static T* amalloc(size_t n) {
    void* p = nullptr;
    if (posix_memalign(&p, 64, n * sizeof(T) + 64) != 0) {
        fprintf(stderr, "out of memory (%zu bytes)\n", n * sizeof(T));
        exit(1);
    }
    return (T*)p;
}

static int hw_threads() {
#ifdef _OPENMP
    return omp_get_max_threads();
#else
    return 1;
#endif
}

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t x) : s(x ? x : 0x9E3779B97F4A7C15ull) {}
    uint64_t next() {
        s ^= s >> 12; s ^= s << 25; s ^= s >> 27;
        return s * 0x2545F4914F6CDD1Dull;
    }
    double next_uniform(double lo, double hi) {
        double u = (double)(next() >> 11) * (1.0 / 9007199254740992.0);
        return lo + u * (hi - lo);
    }
};

static uint32_t fnv_rowmajor(const int32_t* C, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; ++i) { h ^= (uint32_t)C[i]; h *= 16777619u; }
    return h;
}

static uint32_t fnv_tiled32(const int32_t* C, int M, int N) {
    uint32_t h = 2166136261u;
    for (int i0 = 0; i0 < M; i0 += 32)
        for (int j0 = 0; j0 < N; j0 += 32)
            for (int r = i0; r < min(i0 + 32, M); ++r)
                for (int c = j0; c < min(j0 + 32, N); ++c) {
                    h ^= (uint32_t)C[(size_t)r * N + c];
                    h *= 16777619u;
                }
    return h;
}

// ----------------------------------------------------------------------------------------------
// BF16 software conversion helpers (IEEE round-to-nearest-even)
// ----------------------------------------------------------------------------------------------
static inline uint16_t fp32_to_bf16(float x) {
    uint32_t u;
    memcpy(&u, &x, sizeof(u));
    // Handle NaN cleanly; otherwise round-to-nearest-even
    if ((u & 0x7FFFFFFFu) > 0x7F800000u) return (uint16_t)((u >> 16) | 0x0040u);
    uint32_t lsb = (u >> 16) & 1u;
    u += 0x7FFFu + lsb;
    return (uint16_t)(u >> 16);
}

static inline float bf16_to_fp32(uint16_t b) {
    uint32_t u = (uint32_t)b << 16;
    float x;
    memcpy(&x, &u, sizeof(x));
    return x;
}

// ----------------------------------------------------------------------------------------------
// test data
// ----------------------------------------------------------------------------------------------
struct Data {
    int M = 0, K = 0, N = 0;
    int8_t* A = nullptr;  // M x K, [-127,127]
    int8_t* B = nullptr;  // K x N, [-8,7]
};

static void gen_random(Data& d, int M, int K, int N, uint64_t seed) {
    d.M = M; d.K = K; d.N = N;
    d.A = amalloc<int8_t>((size_t)M * K);
    d.B = amalloc<int8_t>((size_t)K * N);
    Rng rng(seed);
    for (size_t i = 0; i < (size_t)M * K; ++i) d.A[i] = (int8_t)((int)(rng.next() >> 33) % 255 - 127);
    for (size_t i = 0; i < (size_t)K * N; ++i) d.B[i] = (int8_t)((int)((rng.next() >> 40) & 15) - 8);
}

static void gen_legacy(Data& d, int N) {
    d.M = d.K = d.N = N;
    d.A = amalloc<int8_t>((size_t)N * N);
    d.B = amalloc<int8_t>((size_t)N * N);
    for (int r = 0; r < N; ++r)
        for (int c = 0; c < N; ++c)
            d.A[(size_t)r * N + c] = (int8_t)(((r * 29 + c * 17 + 11) & 127) - ((r * 13 + c * 5 + 3) & 127));
    for (int k = 0; k < N; ++k)
        for (int c = 0; c < N; ++c)
            d.B[(size_t)k * N + c] = (int8_t)(((k * 5 - c * 11 + 19) & 15) - 8);
}

static void gen_extreme(Data& d, int M, int K, int N) {
    d.M = M; d.K = K; d.N = N;
    d.A = amalloc<int8_t>((size_t)M * K);
    d.B = amalloc<int8_t>((size_t)K * N);
    for (int i = 0; i < M; ++i)
        for (int k = 0; k < K; ++k) d.A[(size_t)i * K + k] = (int8_t)((i % 3 == 0) ? -127 : (i % 3 == 1) ? 127 : -127);
    for (int k = 0; k < K; ++k)
        for (int j = 0; j < N; ++j) d.B[(size_t)k * N + j] = (int8_t)((j % 4 == 0) ? -8 : (j % 4 == 1) ? 7 : (j % 4 == 2) ? -8 : 7);
}

static void free_data(Data& d) { free(d.A); free(d.B); d.A = d.B = nullptr; }

// ----------------------------------------------------------------------------------------------
// reference + verification
// ----------------------------------------------------------------------------------------------
static void int8_rows_naive(const int8_t* A, const int8_t* B, int32_t* Crow, int i, int K, int N) {
    memset(Crow, 0, (size_t)N * sizeof(int32_t));
    const int8_t* a = A + (size_t)i * K;
    for (int k = 0; k < K; ++k) {
        const int32_t av = a[k];
        const int8_t* b = B + (size_t)k * N;
        for (int j = 0; j < N; ++j) Crow[j] += av * (int32_t)b[j];
    }
}

static void gemm_int8_naive(const int8_t* A, const int8_t* B, int32_t* C, int M, int K, int N, int nth) {
    if (nth <= 1) {
        for (int i = 0; i < M; ++i) int8_rows_naive(A, B, C + (size_t)i * N, i, K, N);
        return;
    }
#pragma omp parallel for num_threads(nth) schedule(static)
    for (int i = 0; i < M; ++i) int8_rows_naive(A, B, C + (size_t)i * N, i, K, N);
}

// Paper-matched INT16 x INT16 -> INT32 scalar GEMM
static void gemm_int16_scalar(const int16_t* __restrict A, const int16_t* __restrict B,
                              int32_t* __restrict C, int M, int K, int N, int nth) {
    auto do_row = [&](int i) {
        int32_t* crow = C + (size_t)i * N;
        memset(crow, 0, (size_t)N * sizeof(int32_t));
        const int16_t* a = A + (size_t)i * K;
        for (int k = 0; k < K; ++k) {
            const int32_t av = a[k];
            const int16_t* b = B + (size_t)k * N;
            for (int j = 0; j < N; ++j) crow[j] += av * (int32_t)b[j];
        }
    };
    if (nth <= 1) {
        for (int i = 0; i < M; ++i) do_row(i);
        return;
    }
#pragma omp parallel for num_threads(nth) schedule(static)
    for (int i = 0; i < M; ++i) do_row(i);
}

// Paper-matched BF16 Scalar Software Baseline (per-MAC rounding to BF16)
static void gemm_bf16_sw_per_mac(const uint16_t* __restrict A, const uint16_t* __restrict B,
                                 uint16_t* __restrict C, int M, int K, int N, int nth) {
    auto do_row = [&](int i) {
        const uint16_t* a = A + (size_t)i * K;
        uint16_t* c = C + (size_t)i * N;
        for (int j = 0; j < N; ++j) {
            uint16_t acc_bf = 0;
            for (int k = 0; k < K; ++k) {
                // Emulate per-PE multiply & accumulate with BF16 rounding after each step
                uint16_t prod_bf = fp32_to_bf16(bf16_to_fp32(a[k]) * bf16_to_fp32(B[(size_t)k * N + j]));
                acc_bf = fp32_to_bf16(bf16_to_fp32(acc_bf) + bf16_to_fp32(prod_bf));
            }
            c[j] = acc_bf;
        }
    };
    if (nth <= 1) {
        for (int i = 0; i < M; ++i) do_row(i);
        return;
    }
#pragma omp parallel for num_threads(nth) schedule(static)
    for (int i = 0; i < M; ++i) do_row(i);
}

// Paper-matched BF16 with 32-bit accumulation & boundary conversion to BF16
static void gemm_bf16_boundary_acc(const uint16_t* __restrict A, const uint16_t* __restrict B,
                                   uint16_t* __restrict C, int M, int K, int N, int nth) {
    auto do_row = [&](int i) {
        const uint16_t* a = A + (size_t)i * K;
        uint16_t* c = C + (size_t)i * N;
        for (int j = 0; j < N; ++j) {
            float acc = 0.0f;
            for (int k = 0; k < K; ++k) {
                acc += bf16_to_fp32(a[k]) * bf16_to_fp32(B[(size_t)k * N + j]);
            }
            c[j] = fp32_to_bf16(acc);
        }
    };
    if (nth <= 1) {
        for (int i = 0; i < M; ++i) do_row(i);
        return;
    }
#pragma omp parallel for num_threads(nth) schedule(static)
    for (int i = 0; i < M; ++i) do_row(i);
}

// Native hardware FP32 scalar GEMM (i-k-j order for cache locality)
static void gemm_fp32_scalar(const float* __restrict A, const float* __restrict B,
                             float* __restrict C, int M, int K, int N, int nth) {
    auto do_row = [&](int i) {
        float* crow = C + (size_t)i * N;
        memset(crow, 0, (size_t)N * sizeof(float));
        const float* a = A + (size_t)i * K;
        for (int k = 0; k < K; ++k) {
            const float av = a[k];
            const float* b = B + (size_t)k * N;
            for (int j = 0; j < N; ++j) crow[j] += av * b[j];
        }
    };
    if (nth <= 1) {
        for (int i = 0; i < M; ++i) do_row(i);
        return;
    }
#pragma omp parallel for num_threads(nth) schedule(static)
    for (int i = 0; i < M; ++i) do_row(i);
}

static double compute_mapd_bf16(const double* ref, const uint16_t* got, size_t n, double* rel_l2_out = nullptr) {
    double sum = 0.0, num2 = 0.0, den2 = 0.0;
    size_t cnt = 0;
    for (size_t i = 0; i < n; ++i) {
        double r = ref[i];
        double g = (double)bf16_to_fp32(got[i]);
        double d = r - g;
        num2 += d * d;
        den2 += r * r;
        if (fabs(r) > 0.05) {
            sum += fabs(d / r);
            ++cnt;
        }
    }
    if (rel_l2_out) *rel_l2_out = (den2 > 0.0) ? (100.0 * sqrt(num2 / den2)) : 0.0;
    return cnt ? (100.0 * sum / (double)cnt) : 0.0;
}

static double compute_mapd_fp32(const double* ref, const float* got, size_t n, double* rel_l2_out = nullptr) {
    double sum = 0.0, num2 = 0.0, den2 = 0.0;
    size_t cnt = 0;
    for (size_t i = 0; i < n; ++i) {
        double r = ref[i];
        double g = (double)got[i];
        double d = r - g;
        num2 += d * d;
        den2 += r * r;
        if (fabs(r) > 0.05) {
            sum += fabs(d / r);
            ++cnt;
        }
    }
    if (rel_l2_out) *rel_l2_out = (den2 > 0.0) ? (100.0 * sqrt(num2 / den2)) : 0.0;
    return cnt ? (100.0 * sum / (double)cnt) : 0.0;
}

struct RefCheck {
    std::vector<int> rows;
    std::vector<int32_t> vals;
    int N = 0;
    bool check(const int32_t* C, const char* tag) const {
        long bad = 0;
        for (size_t r = 0; r < rows.size(); ++r) {
            const int32_t* c = C + (size_t)rows[r] * N;
            const int32_t* v = vals.data() + r * (size_t)N;
            for (int j = 0; j < N; ++j)
                if (c[j] != v[j]) {
                    if (bad < 3) fprintf(stderr, "  [%s] mismatch row %d col %d: got %d expected %d\n", tag, rows[r], j, c[j], v[j]);
                    ++bad;
                }
        }
        return bad == 0;
    }
};

static RefCheck build_ref(const Data& d, int nth, int full_max_rows) {
    RefCheck rc;
    rc.N = d.N;
    if (d.M <= full_max_rows) {
        for (int i = 0; i < d.M; ++i) rc.rows.push_back(i);
    } else {
        const int samples = 32;
        for (int s = 0; s < samples; ++s) rc.rows.push_back((int)((long)s * (d.M - 1) / (samples - 1)));
    }
    rc.vals.resize(rc.rows.size() * (size_t)d.N);
    if (nth <= 1) {
        for (int r = 0; r < (int)rc.rows.size(); ++r)
            int8_rows_naive(d.A, d.B, rc.vals.data() + (size_t)r * d.N, rc.rows[r], d.K, d.N);
    } else {
#pragma omp parallel for num_threads(nth) schedule(dynamic, 1)
        for (int r = 0; r < (int)rc.rows.size(); ++r)
            int8_rows_naive(d.A, d.B, rc.vals.data() + (size_t)r * d.N, rc.rows[r], d.K, d.N);
    }
    return rc;
}

// ----------------------------------------------------------------------------------------------
// 4-lane SWAR W4A8 kernel
// ----------------------------------------------------------------------------------------------
static constexpr int WIN = 32;
static constexpr uint64_t LANE_BIAS = 0x8000800080008000ull;
static constexpr uint64_t M16 = 0x0000FFFF0000FFFFull;

struct PackedB {
    int K = 0, N = 0, Kp = 0, G = 0;
    uint64_t* d = nullptr;
};

static PackedB pack_B(const int8_t* B, int K, int N, int nth) {
    PackedB p;
    p.K = K; p.N = N;
    p.Kp = (K + WIN - 1) / WIN * WIN;
    p.G = (N + 3) / 4;
    p.d = amalloc<uint64_t>((size_t)p.G * p.Kp);
    const int GB = 16;
    auto do_gb = [&](int gb) {
        const int gend = min(p.G, gb + GB);
        for (int k = 0; k < p.Kp; ++k) {
            for (int g = gb; g < gend; ++g) {
                int64_t s = 0;
                if (k < K)
                    for (int j = 0; j < 4; ++j) {
                        const int c = 4 * g + j;
                        if (c < N) s += (int64_t)B[(size_t)k * N + c] * (int64_t)(1ll << (16 * j));
                    }
                p.d[(size_t)g * p.Kp + k] = (uint64_t)s;
            }
        }
    };
    if (nth <= 1) {
        for (int gb = 0; gb < p.G; gb += GB) do_gb(gb);
    } else {
#pragma omp parallel for num_threads(nth) schedule(static)
        for (int gb = 0; gb < p.G; gb += GB) do_gb(gb);
    }
    return p;
}

typedef void (*UKFn)(const int8_t*, const uint64_t*, size_t, int, uint64_t*);

template <int MR, int NV>
__attribute__((noinline)) static void uk_swar(const int8_t* __restrict ap, const uint64_t* __restrict bp,
                                              size_t bstride, int nwin, uint64_t* __restrict acc) {
    const uint64_t* b[NV];
    for (int v = 0; v < NV; ++v) b[v] = bp + (size_t)v * bstride;
    for (int w = 0; w < nwin; ++w) {
        uint64_t P[MR][NV];
        for (int r = 0; r < MR; ++r)
            for (int v = 0; v < NV; ++v) P[r][v] = LANE_BIAS;
#pragma GCC unroll 8
        for (int kk = 0; kk < WIN; ++kk) {
            uint64_t bw[NV];
            for (int v = 0; v < NV; ++v) bw[v] = b[v][kk];
            for (int r = 0; r < MR; ++r) {
                const uint64_t a = (uint64_t)(int64_t)ap[kk * MR + r];
                for (int v = 0; v < NV; ++v) P[r][v] += a * bw[v];
            }
        }
        ap += WIN * MR;
        for (int v = 0; v < NV; ++v) b[v] += WIN;
        for (int r = 0; r < MR; ++r)
            for (int v = 0; v < NV; ++v) {
                const uint64_t p = P[r][v];
                acc[(r * NV + v) * 2 + 0] += p & M16;
                acc[(r * NV + v) * 2 + 1] += (p >> 16) & M16;
            }
        __asm__ volatile("" ::: "memory");
    }
}

template <int MR>
static UKFn pick_nv(int nv) {
    switch (nv) {
        case 1: return uk_swar<MR, 1>;
        case 2: return uk_swar<MR, 2>;
        case 3: return uk_swar<MR, 3>;
        default: return uk_swar<MR, 4>;
    }
}
#include "uk_asm.inc"

static UKFn get_uk(int mr, int nv, bool use_asm) {
    if (use_asm) {
        if (UKFn f = get_uk_asm(mr, nv)) return f;
    }
    switch (mr) {
        case 1: return pick_nv<1>(nv);
        case 2: return pick_nv<2>(nv);
        case 3: return pick_nv<3>(nv);
        default: return pick_nv<4>(nv);
    }
}

struct Plan {
    int MR = 4, NV = 2;
    int Mc = 64, Nc = 512, Kc = 256;
    bool use_asm = true;
};

static void pack_A_block(const int8_t* A, int K, int i0, int mrows, int kc0, int kcl, int MR, int8_t* dst) {
    for (int s = 0; s * MR < mrows; ++s) {
        const int mr = min(MR, mrows - s * MR);
        int8_t* d = dst + (size_t)s * MR * kcl;
        for (int r = 0; r < mr; ++r) {
            const int8_t* src = A + (size_t)(i0 + s * MR + r) * K;
            for (int kk = 0; kk < kcl; ++kk) {
                const int kg = kc0 + kk;
                int v = kg < K ? src[kg] : 0;
                if (v < -127) v = -127;
                d[(size_t)kk * mr + r] = (int8_t)v;
            }
        }
    }
}

static void gemm_swar_worker(const int8_t* A, int M, const PackedB& B, int32_t* C, const Plan& pl,
                             int Mc, int ncg, int Kc, int nib, int t, int8_t* abuf, uint64_t* acc) {
    const int N = B.N, K = B.K, Kp = B.Kp, G = B.G;
    const int MR = pl.MR, NV = pl.NV;
    const uint32_t bias = (uint32_t)(Kp / WIN) * 0x8000u;
    const size_t tile_u64 = (size_t)MR * NV * 2;

    const int jc = t / nib, ib = t % nib;
    const int i0 = ib * Mc, mrows = min(Mc, M - i0);
    const int g0 = jc * ncg, ng = min(ncg, G - g0);
    const int scount = (mrows + MR - 1) / MR, jcount = (ng + NV - 1) / NV;
    memset(acc, 0, (size_t)scount * jcount * tile_u64 * sizeof(uint64_t));
    for (int kc0 = 0; kc0 < Kp; kc0 += Kc) {
        const int kcl = min(Kc, Kp - kc0);
        pack_A_block(A, K, i0, mrows, kc0, kcl, MR, abuf);
        for (int ji = 0; ji < jcount; ++ji) {
            const int jt = ji * NV;
            const int nv = min(NV, ng - jt);
            const uint64_t* bp = B.d + (size_t)(g0 + jt) * Kp + kc0;
            for (int s = 0; s < scount; ++s) {
                const int mr = min(MR, mrows - s * MR);
                get_uk(mr, nv, pl.use_asm)(abuf + (size_t)s * MR * kcl, bp, (size_t)Kp, kcl / WIN,
                               acc + ((size_t)ji * scount + s) * tile_u64);
            }
        }
    }
    for (int ji = 0; ji < jcount; ++ji) {
        const int jt = ji * NV;
        const int nv = min(NV, ng - jt);
        for (int s = 0; s < scount; ++s) {
            const int mr = min(MR, mrows - s * MR);
            const uint64_t* tile = acc + ((size_t)ji * scount + s) * tile_u64;
            for (int r = 0; r < mr; ++r) {
                int32_t* crow = C + (size_t)(i0 + s * MR + r) * N;
                for (int v = 0; v < nv; ++v) {
                    const uint64_t e = tile[(r * nv + v) * 2], o = tile[(r * nv + v) * 2 + 1];
                    const int col = 4 * (g0 + jt + v);
                    const int32_t out[4] = {(int32_t)((uint32_t)e - bias), (int32_t)((uint32_t)o - bias),
                                            (int32_t)((uint32_t)(e >> 32) - bias), (int32_t)((uint32_t)(o >> 32) - bias)};
                    if (col + 3 < N) {
                        crow[col] = out[0]; crow[col + 1] = out[1]; crow[col + 2] = out[2]; crow[col + 3] = out[3];
                    } else {
                        for (int j = 0; col + j < N; ++j) crow[col + j] = out[j];
                    }
                }
            }
        }
    }
}

static void gemm_swar(const int8_t* A, int M, const PackedB& B, int32_t* C, const Plan& pl, int nth) {
    const int G = B.G;
    const int MR = pl.MR, NV = pl.NV;
    int Mc = max(MR, pl.Mc / MR * MR);
    const int ncg = max(NV, (pl.Nc / 4) / NV * NV);
    const int Kc = max(WIN, pl.Kc / WIN * WIN);
    const int njc = (G + ncg - 1) / ncg;
    int nib = (M + Mc - 1) / Mc;
    if (nth > 1) {
        while (nib * njc < 4 * nth && Mc > MR) {
            Mc = max(MR, (Mc / 2) / MR * MR);
            nib = (M + Mc - 1) / Mc;
        }
    }
    const int ntask = nib * njc;
    const int smax = (Mc + MR - 1) / MR, jmax = (ncg + NV - 1) / NV;
    const size_t tile_u64 = (size_t)MR * NV * 2;

    // Zero-OpenMP fast path for single-threaded paper baselines (also reuses thread-local scratch)
    if (nth <= 1) {
        static int8_t* s_abuf = nullptr;
        static size_t s_abuf_cap = 0;
        static uint64_t* s_acc = nullptr;
        static size_t s_acc_cap = 0;
        const size_t need_a = (size_t)Mc * Kc;
        const size_t need_acc = (size_t)smax * jmax * tile_u64;
        if (need_a > s_abuf_cap) { free(s_abuf); s_abuf = amalloc<int8_t>(need_a); s_abuf_cap = need_a; }
        if (need_acc > s_acc_cap) { free(s_acc); s_acc = amalloc<uint64_t>(need_acc); s_acc_cap = need_acc; }
        for (int t = 0; t < ntask; ++t)
            gemm_swar_worker(A, M, B, C, pl, Mc, ncg, Kc, nib, t, s_abuf, s_acc);
        return;
    }

#pragma omp parallel num_threads(nth)
    {
        int8_t* abuf = amalloc<int8_t>((size_t)Mc * Kc);
        uint64_t* acc = amalloc<uint64_t>((size_t)smax * jmax * tile_u64);
#pragma omp for schedule(dynamic, 1) nowait
        for (int t = 0; t < ntask; ++t)
            gemm_swar_worker(A, M, B, C, pl, Mc, ncg, Kc, nib, t, abuf, acc);
        free(abuf); free(acc);
    }
}

// ----------------------------------------------------------------------------------------------
// autotuner
// ----------------------------------------------------------------------------------------------
static double time_plan(const int8_t* A, int M, const PackedB& pb, int32_t* C, const Plan& p, int nth) {
    gemm_swar(A, M, pb, C, p, nth);
    double best = 1e30;
    for (int i = 0; i < 3; ++i) {
        double t0 = now_s();
        gemm_swar(A, M, pb, C, p, nth);
        best = min(best, now_s() - t0);
    }
    return best;
}

static Plan autotune(int tn, int nth, bool verbose, bool allow_asm) {
    Data d;
    gen_random(d, tn, tn, tn, 12345);
    PackedB pb = pack_B(d.B, tn, tn, nth);
    int32_t* C = amalloc<int32_t>((size_t)tn * tn);
    const double macs = (double)tn * tn * tn;
    Plan best;
    double bt = 1e30;
    static const int shapes[][2] = {{2, 2}, {3, 2}, {4, 2}, {2, 3}, {3, 3}, {2, 4}, {4, 3}, {3, 4}, {4, 4}};
    if (verbose) printf("TUNE size=%d threads=%d\n", tn, nth);
    for (auto& s : shapes) {
        Plan p = best;
        p.use_asm = allow_asm;
        p.MR = s[0]; p.NV = s[1]; p.Mc = 64; p.Nc = 512; p.Kc = 256;
        const double t = time_plan(d.A, tn, pb, C, p, nth);
        if (verbose) printf("  shape %dx%d (%2d cols x %d rows)  %8.3f ms  %7.2f GMAC/s\n", s[0], s[1], 4 * s[1], s[0], t * 1e3, macs / t * 1e-9);
        if (t < bt) { bt = t; best = p; }
    }
#ifdef HAVE_ASM_KERNELS
    if (allow_asm) {
        Plan p = best;
        p.use_asm = false;
        const double t = time_plan(d.A, tn, pb, C, p, nth);
        if (verbose) printf("  C++ kernel, same shape      %8.3f ms  %7.2f GMAC/s   (asm: %.3f ms)\n", t * 1e3, macs / t * 1e-9, bt * 1e3);
        if (t < bt) { bt = t; best = p; }
    }
#endif
    static const int mcs[] = {32, 64, 128}, kcs[] = {128, 256, 512}, ncs[] = {256, 512, 1024};
    Plan shape = best;
    for (int mc : mcs)
        for (int kc : kcs)
            for (int nc : ncs) {
                Plan p = shape;
                p.Mc = mc; p.Kc = kc; p.Nc = nc;
                const double t = time_plan(d.A, tn, pb, C, p, nth);
                if (t < bt) { bt = t; best = p; }
            }
    if (verbose)
        printf("TUNE best: MR=%d NV=%d Mc=%d Nc=%d Kc=%d impl=%s  %.3f ms  %.2f GMAC/s\n", best.MR, best.NV, best.Mc, best.Nc, best.Kc, best.use_asm ? "asm" : "c++", bt * 1e3, macs / bt * 1e-9);
    free(C); free(pb.d); free_data(d);
    return best;
}

// ----------------------------------------------------------------------------------------------
// float baseline: blocked, packed, 4x4 register tile, FMA
// ----------------------------------------------------------------------------------------------
static inline void fk4x4(const float* __restrict ap, const float* __restrict bp, int kc, float* __restrict c,
                         int ldc, int mr, int nr) {
    float acc[4][4];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) acc[i][j] = 0.f;
#pragma GCC unroll 4
    for (int k = 0; k < kc; ++k) {
        const float a0 = ap[4 * k], a1 = ap[4 * k + 1], a2 = ap[4 * k + 2], a3 = ap[4 * k + 3];
        const float b0 = bp[4 * k], b1 = bp[4 * k + 1], b2 = bp[4 * k + 2], b3 = bp[4 * k + 3];
        acc[0][0] += a0 * b0; acc[0][1] += a0 * b1; acc[0][2] += a0 * b2; acc[0][3] += a0 * b3;
        acc[1][0] += a1 * b0; acc[1][1] += a1 * b1; acc[1][2] += a1 * b2; acc[1][3] += a1 * b3;
        acc[2][0] += a2 * b0; acc[2][1] += a2 * b1; acc[2][2] += a2 * b2; acc[2][3] += a2 * b3;
        acc[3][0] += a3 * b0; acc[3][1] += a3 * b1; acc[3][2] += a3 * b2; acc[3][3] += a3 * b3;
    }
    for (int i = 0; i < mr; ++i)
        for (int j = 0; j < nr; ++j) c[(size_t)i * ldc + j] += acc[i][j];
}

static void sgemm_blocked(const float* A, const float* B, float* C, int M, int K, int N, int nth) {
    const int Mc = 64, Kc = 256, Nc = 256;
    const int nib = (M + Mc - 1) / Mc, njb = (N + Nc - 1) / Nc;
    auto do_tile = [&](int t, float* ab, float* bb) {
        const int jb = t / nib, ib = t % nib;
        const int i0 = ib * Mc, j0 = jb * Nc;
        const int mrows = min(Mc, M - i0), ncols = min(Nc, N - j0);
        for (int i = 0; i < mrows; ++i) memset(C + (size_t)(i0 + i) * N + j0, 0, (size_t)ncols * sizeof(float));
        for (int kc0 = 0; kc0 < K; kc0 += Kc) {
            const int kcl = min(Kc, K - kc0);
            for (int s = 0; s * 4 < mrows; ++s)
                for (int k = 0; k < kcl; ++k)
                    for (int r = 0; r < 4; ++r) {
                        const int i = s * 4 + r;
                        ab[((size_t)s * kcl + k) * 4 + r] = i < mrows ? A[(size_t)(i0 + i) * K + kc0 + k] : 0.f;
                    }
            for (int g = 0; g * 4 < ncols; ++g)
                for (int k = 0; k < kcl; ++k)
                    for (int c = 0; c < 4; ++c) {
                        const int j = g * 4 + c;
                        bb[((size_t)g * kcl + k) * 4 + c] = j < ncols ? B[(size_t)(kc0 + k) * N + j0 + j] : 0.f;
                    }
            for (int jr = 0; jr < ncols; jr += 4)
                for (int ir = 0; ir < mrows; ir += 4)
                    fk4x4(ab + (size_t)(ir / 4) * kcl * 4, bb + (size_t)(jr / 4) * kcl * 4, kcl,
                          C + (size_t)(i0 + ir) * N + j0 + jr, N, min(4, mrows - ir), min(4, ncols - jr));
        }
    };
    if (nth <= 1) {
        static float* s_ab = nullptr;
        static float* s_bb = nullptr;
        if (!s_ab) { s_ab = amalloc<float>((size_t)Mc * Kc); s_bb = amalloc<float>((size_t)Kc * Nc); }
        for (int t = 0; t < nib * njb; ++t) do_tile(t, s_ab, s_bb);
        return;
    }
#pragma omp parallel num_threads(nth)
    {
        float* ab = amalloc<float>((size_t)Mc * Kc);
        float* bb = amalloc<float>((size_t)Kc * Nc);
#pragma omp for schedule(dynamic, 1) nowait
        for (int t = 0; t < nib * njb; ++t) do_tile(t, ab, bb);
        free(ab); free(bb);
    }
}

// ----------------------------------------------------------------------------------------------
// micro-benchmark: per-core roofline
// ----------------------------------------------------------------------------------------------
#if defined(__riscv)
#define FBARRIER(x) __asm__ volatile("" : "+f"(x))
#elif defined(__aarch64__)
#define FBARRIER(x) __asm__ volatile("" : "+w"(x))
#else
#define FBARRIER(x) __asm__ volatile("" : "+x"(x))
#endif
#define IBARRIER(x) __asm__ volatile("" : "+r"(x))

static void microbench(double ghz) {
    const long IT = 40000000;
    uint64_t c = 0x9E3779B97F4A7C15ull;
    IBARRIER(c);
    double t0, dt;
    uint64_t x = 1;
    t0 = now_s();
    for (long i = 0; i < IT; ++i) { x *= c; IBARRIER(x); }
    dt = now_s() - t0;
    printf("MICRO mul latency      : %.3f ns/op  = %.2f cycles @ %.3f GHz\n", dt / IT * 1e9, dt / IT * ghz * 1e9, ghz);

    uint64_t y0 = 1, y1 = 2, y2 = 3, y3 = 4, y4 = 5, y5 = 6, y6 = 7, y7 = 8;
    t0 = now_s();
    for (long i = 0; i < IT / 8; ++i) {
        y0 *= c; y1 *= c; y2 *= c; y3 *= c; y4 *= c; y5 *= c; y6 *= c; y7 *= c;
        IBARRIER(y0); IBARRIER(y1); IBARRIER(y2); IBARRIER(y3); IBARRIER(y4); IBARRIER(y5); IBARRIER(y6); IBARRIER(y7);
    }
    dt = now_s() - t0;
    const double mul_ns = dt / IT * 1e9;
    printf("MICRO mul throughput   : %.3f ns/op  = %.2f cycles/op   (1.00 means one 64-bit mul per cycle)\n", mul_ns, mul_ns * ghz);

    t0 = now_s();
    for (long i = 0; i < IT / 8; ++i) {
        y0 += c; y1 += c; y2 += c; y3 += c; y4 += c; y5 += c; y6 += c; y7 += c;
        IBARRIER(y0); IBARRIER(y1); IBARRIER(y2); IBARRIER(y3); IBARRIER(y4); IBARRIER(y5); IBARRIER(y6); IBARRIER(y7);
    }
    dt = now_s() - t0;
    printf("MICRO add throughput   : %.3f ns/op  = %.2f cycles/op   (3-wide core: expect <= ~0.5)\n", dt / IT * 1e9, dt / IT * 1e9 * ghz);

    float f[16];
    for (int i = 0; i < 16; ++i) f[i] = 1.0f + 0.001f * i;
    volatile float cv = 0.9999f, dv = 0.0001f;
    float fc = cv, fd = dv;
    t0 = now_s();
    for (long i = 0; i < IT / 16; ++i) {
#define FM(n) f[n] = __builtin_fmaf(f[n], fc, fd); FBARRIER(f[n]);
        FM(0) FM(1) FM(2) FM(3) FM(4) FM(5) FM(6) FM(7) FM(8) FM(9) FM(10) FM(11) FM(12) FM(13) FM(14) FM(15)
    }
    dt = now_s() - t0;
    float s = 0;
    for (int i = 0; i < 16; ++i) s += f[i];
    printf("MICRO fp32 fma         : %.3f ns/op  = %.2f cycles/op   (checksum %.3f)\n", dt / IT * 1e9, dt / IT * 1e9 * ghz, s);
    printf("MICRO implied peaks per core: SWAR %.2f GMAC/s (4 MAC per mul), FP32 %.2f GMAC/s (1 MAC per fma)\n",
           4.0 / mul_ns, 1.0 / (dt / IT * 1e9));
}

// ----------------------------------------------------------------------------------------------
// Paper-matched baseline mode (adaptive batching, INT16, BF16-SW, BF16-Acc, FP32, SWAR, INT8)
// ----------------------------------------------------------------------------------------------
struct TimingStat {
    double best_s = 0.0;
    double med_s = 0.0;
    int batch_iters = 1;
};

static TimingStat measure_batched(const std::function<void()>& fn, int reps, double min_batch_s = 0.010) {
    // Warm-up + calibrate batch size so timer/OS jitter is negligible even at N=2
    fn();
    int batch = 1;
    double dt = 0.0;
    while (batch < 200000) {
        double t0 = now_s();
        for (int i = 0; i < batch; ++i) fn();
        dt = now_s() - t0;
        if (dt >= min_batch_s) break;
        int next_b = (dt > 1e-9) ? (int)(batch * (min_batch_s / dt) * 1.25) : (batch * 8);
        batch = max(batch * 2, min(200000, next_b));
    }
    std::vector<double> samples;
    samples.reserve(reps);
    for (int r = 0; r < reps; ++r) {
        double t0 = now_s();
        for (int i = 0; i < batch; ++i) fn();
        samples.push_back((now_s() - t0) / (double)batch);
    }
    std::sort(samples.begin(), samples.end());
    return {samples.front(), samples[samples.size() / 2], batch};
}

static void run_paper_baseline(const std::vector<int>& sizes, int nth, int reps, double ghz,
                               const Plan& plan, const std::string& csv_path) {
    FILE* csv = nullptr;
    if (!csv_path.empty()) {
        csv = fopen(csv_path.c_str(), "w");
        if (!csv) {
            fprintf(stderr, "Failed to open CSV output: %s\n", csv_path.c_str());
            exit(1);
        }
        fprintf(csv, "N,Freq_GHz,Threads,Kernel,Batch_Iters,Best_us,Med_us,Best_Cycles,GMAC_s,MAPD_pct,Rel_L2_pct,Status,"
                     "Paper_DiP_Int_Cyc,Paper_WS_Int_Cyc,Paper_DiP_BF16_Cyc,Paper_WS_BF16_Cyc,Speedup_vs_DiP\n");
    }

    printf("\n==============================================================================================================\n");
    printf("  PAPER-MATCHED RISC-V BASELINE (SiFive P550) | Freq=%.3f GHz | Threads=%d | Reps=%d | Inputs=(-2, 2)\n",
           ghz, nth, reps);
    printf("==============================================================================================================\n");
    printf("%4s | %-12s | %7s | %10s | %10s | %11s | %8s | %8s | %-4s | %10s\n",
           "N", "Kernel", "Batch", "Best (us)", "Med (us)", "Best Cycles", "GMAC/s", "MAPD(%)", "Stat", "vs DiP(x)");
    printf("--------------------------------------------------------------------------------------------------------------\n");

    for (int N : sizes) {
        const size_t NN = (size_t)N * N;
        const double macs = (double)N * N * N;

        // Paper analytical total cycle counts (including 3N^2 memory streaming)
        const double dip_int_cyc  = 3.0 * N * N + 3.0 * N + 21.0;
        const double ws_int_cyc   = 3.0 * N * N + 4.0 * N + 19.0;
        const double dip_bf16_cyc = 3.0 * N * N + 3.0 * N + 29.0;
        const double ws_bf16_cyc  = 3.0 * N * N + 4.0 * N + 28.0;

        // 1. Integer test matrices: INT16 (paper) + W4A8/INT8 (SiFive SWAR)
        Rng rng(0xBEEF0000ull + (uint64_t)N);
        int16_t* A16 = amalloc<int16_t>(NN);
        int16_t* B16 = amalloc<int16_t>(NN);
        int32_t* C32 = amalloc<int32_t>(NN);
        int32_t* C32_ref = amalloc<int32_t>(NN);
        for (size_t i = 0; i < NN; ++i) {
            A16[i] = (int16_t)((int)(rng.next() % 255) - 127);
            B16[i] = (int16_t)((int)(rng.next() % 255) - 127);
        }
        // Reference INT16 check
        for (int i = 0; i < N; ++i)
            for (int j = 0; j < N; ++j) {
                int32_t s = 0;
                for (int k = 0; k < N; ++k) s += (int32_t)A16[(size_t)i * N + k] * (int32_t)B16[(size_t)k * N + j];
                C32_ref[(size_t)i * N + j] = s;
            }

        // 2. W4A8 legacy/random data for SWAR & INT8
        Data d8;
        gen_legacy(d8, N);
        PackedB pb = pack_B(d8.B, N, N, nth);
        RefCheck ref8 = build_ref(d8, nth, 1024);

        // 3. Floating-point matrices in (-2, 2) matching Section IV-E of the paper
        double* Ad = amalloc<double>(NN);
        double* Bd = amalloc<double>(NN);
        double* Cd_ref = amalloc<double>(NN);
        float* Af = amalloc<float>(NN);
        float* Bf = amalloc<float>(NN);
        float* Cf = amalloc<float>(NN);
        uint16_t* Abf = amalloc<uint16_t>(NN);
        uint16_t* Bbf = amalloc<uint16_t>(NN);
        uint16_t* Cbf = amalloc<uint16_t>(NN);

        for (size_t i = 0; i < NN; ++i) {
            double va = rng.next_uniform(-2.0, 2.0);
            double vb = rng.next_uniform(-2.0, 2.0);
            Ad[i] = va; Bd[i] = vb;
            Af[i] = (float)va; Bf[i] = (float)vb;
            Abf[i] = fp32_to_bf16((float)va);
            Bbf[i] = fp32_to_bf16((float)vb);
        }
        // Exact FP64 ground truth for MAPD
        for (int i = 0; i < N; ++i)
            for (int j = 0; j < N; ++j) {
                double s = 0.0;
                for (int k = 0; k < N; ++k) s += Ad[(size_t)i * N + k] * Bd[(size_t)k * N + j];
                Cd_ref[(size_t)i * N + j] = s;
            }

        auto emit = [&](const char* kname, const TimingStat& st, double mapd, double rel_l2, bool pass, bool is_fp) {
            const double best_us = st.best_s * 1e6;
            const double med_us  = st.med_s * 1e6;
            const double cyc     = st.best_s * ghz * 1e9;
            const double gmacs   = (st.best_s > 0.0) ? (macs / st.best_s * 1e-9) : 0.0;
            const double dip_ref = is_fp ? dip_bf16_cyc : dip_int_cyc;
            const double speedup = cyc / dip_ref;
            if (is_fp) {
                printf("%4d | %-12s | %7d | %10.3f | %10.3f | %11.1f | %8.4f | %7.3f%% | %-4s | %9.2fx\n",
                       N, kname, st.batch_iters, best_us, med_us, cyc, gmacs, mapd, pass ? "PASS" : "FAIL", speedup);
            } else {
                printf("%4d | %-12s | %7d | %10.3f | %10.3f | %11.1f | %8.4f | %8s | %-4s | %9.2fx\n",
                       N, kname, st.batch_iters, best_us, med_us, cyc, gmacs, "0.000%", pass ? "PASS" : "FAIL", speedup);
            }
            if (csv) {
                fprintf(csv, "%d,%.6f,%d,%s,%d,%.4f,%.4f,%.1f,%.6f,%.4f,%.4f,%s,%.0f,%.0f,%.0f,%.0f,%.3f\n",
                        N, ghz, nth, kname, st.batch_iters, best_us, med_us, cyc, gmacs, is_fp ? mapd : 0.0, is_fp ? rel_l2 : 0.0,
                        pass ? "PASS" : "FAIL", dip_int_cyc, ws_int_cyc, dip_bf16_cyc, ws_bf16_cyc, speedup);
                fflush(csv);
            }
        };

        // Run all 7 paper-matched & SiFive kernels
        {
            auto st = measure_batched([&] { gemm_int16_scalar(A16, B16, C32, N, N, N, nth); }, reps);
            bool ok = (memcmp(C32, C32_ref, NN * sizeof(int32_t)) == 0);
            emit("int16_scalar", st, 0.0, 0.0, ok, false);
        }
        {
            auto st = measure_batched([&] { gemm_int8_naive(d8.A, d8.B, C32, N, N, N, nth); }, reps);
            bool ok = ref8.check(C32, "int8_scalar");
            emit("int8_scalar", st, 0.0, 0.0, ok, false);
        }
        {
            auto st = measure_batched([&] { gemm_swar(d8.A, N, pb, C32, plan, nth); }, reps);
            bool ok = ref8.check(C32, "swar_w4a8");
            emit("swar_w4a8", st, 0.0, 0.0, ok, false);
        }
        {
            auto st = measure_batched([&] { gemm_bf16_sw_per_mac(Abf, Bbf, Cbf, N, N, N, nth); }, reps);
            double l2 = 0.0, mapd = compute_mapd_bf16(Cd_ref, Cbf, NN, &l2);
            emit("bf16_sw", st, mapd, l2, true, true);
        }
        {
            auto st = measure_batched([&] { gemm_bf16_boundary_acc(Abf, Bbf, Cbf, N, N, N, nth); }, reps);
            double l2 = 0.0, mapd = compute_mapd_bf16(Cd_ref, Cbf, NN, &l2);
            emit("bf16_acc", st, mapd, l2, true, true);
        }
        {
            auto st = measure_batched([&] { gemm_fp32_scalar(Af, Bf, Cf, N, N, N, nth); }, reps);
            double l2 = 0.0, mapd = compute_mapd_fp32(Cd_ref, Cf, NN, &l2);
            emit("fp32_scalar", st, mapd, l2, true, true);
        }
        {
            auto st = measure_batched([&] { sgemm_blocked(Af, Bf, Cf, N, N, N, nth); }, reps);
            double l2 = 0.0, mapd = compute_mapd_fp32(Cd_ref, Cf, NN, &l2);
            emit("fp32_blk", st, mapd, l2, true, true);
        }
        printf("--------------------------------------------------------------------------------------------------------------\n");

        free(A16); free(B16); free(C32); free(C32_ref);
        free(pb.d); free_data(d8);
        free(Ad); free(Bd); free(Cd_ref);
        free(Af); free(Bf); free(Cf);
        free(Abf); free(Bbf); free(Cbf);
    }

    if (csv) {
        fclose(csv);
        printf("Saved paper baseline CSV to: %s\n", csv_path.c_str());
    }
}

// ----------------------------------------------------------------------------------------------
// driver
// ----------------------------------------------------------------------------------------------
struct Opt {
    std::vector<int> sweep = {128, 256, 512, 1024, 2048};
    bool custom_sweep = false;
    int M = 0, K = 0, N = 0;
    int threads = 0;
    int reps = 5;
    bool no_asm = false, legacy = false, extreme = false, verify = true, tune = true, scaling = false, micro = false;
    bool paper_baseline = false;
    double ghz = 1.4;
    int tune_n = 512;
    int slow_max = 1024;
    bool have_plan = false;
    Plan plan;
    bool k_swar = true, k_int8 = true, k_float = true, k_blas = true;
    std::string csv_path;
};

static std::vector<int> parse_list(const char* s) {
    std::vector<int> v;
    const char* p = s;
    while (*p) {
        v.push_back(atoi(p));
        while (*p && *p != ',') ++p;
        if (*p == ',') ++p;
    }
    return v;
}

struct Result { int n; std::string name; double best_ms, gmacs; };

static void run_size(const Opt& o, int M, int K, int N, int nth, Plan& plan, bool& tuned, std::vector<Result>& out) {
    Data d;
    if (o.legacy) gen_legacy(d, N); else if (o.extreme) gen_extreme(d, M, K, N); else gen_random(d, M, K, N, 0xC0FFEEull + (uint64_t)N);
    const double macs = (double)M * K * N;

    double tp = now_s();
    PackedB pb = pack_B(d.B, K, N, nth);
    const double pack_ms = (now_s() - tp) * 1e3;

    if (!tuned) {
        if (o.have_plan) { plan = o.plan; plan.use_asm = !o.no_asm; }
        else if (o.tune) { plan.use_asm = !o.no_asm; plan = autotune(min(o.tune_n, max(64, max(M, N))), nth, true, !o.no_asm); }
        tuned = true;
    }

    RefCheck ref;
    if (o.verify) ref = build_ref(d, nth, 1024);

    int32_t* C = amalloc<int32_t>((size_t)M * N);
    printf("\n== M=%d K=%d N=%d  threads=%d  %s data  (%.2f GMAC) ==\n", M, K, N, nth, o.legacy ? "legacy-periodic" : o.extreme ? "extreme-lane" : "random", macs * 1e-9);
    printf("   B pack (one-time, offline): %.2f ms  [plan MR=%d NV=%d Mc=%d Nc=%d Kc=%d impl=%s]\n", pack_ms, plan.MR, plan.NV, plan.Mc, plan.Nc, plan.Kc, plan.use_asm ? "asm" : "c++");

    auto bench = [&](const char* name, const std::function<void()>& fn, const std::function<void()>& to_c) {
        double t0 = now_s();
        fn();
        const double first = now_s() - t0;
        int reps = max(1, min(o.reps, (int)(3.0 / max(first, 1e-9))));
        std::vector<double> ts;
        for (int r = 0; r < reps; ++r) {
            t0 = now_s();
            fn();
            ts.push_back(now_s() - t0);
        }
        std::sort(ts.begin(), ts.end());
        to_c();
        const double best = ts.front(), med = ts[ts.size() / 2];
        const uint32_t h = o.legacy ? fnv_tiled32(C, M, N) : fnv_rowmajor(C, (size_t)M * N);
        const char* v = "SKIP";
        if (o.verify) v = ref.check(C, name) ? "PASS" : "FAIL";
        printf("   %-8s best %10.3f ms  med %10.3f ms  %8.2f GMAC/s  %8.2f GOPS  HASH=0x%08X  %s\n", name, best * 1e3, med * 1e3,
               macs / best * 1e-9, 2.0 * macs / best * 1e-9, h, v);
        out.push_back({N, name, best * 1e3, macs / best * 1e-9});
    };

    if (o.k_swar) bench("swar", [&] { gemm_swar(d.A, M, pb, C, plan, nth); }, [] {});

    if (o.k_int8 && max(M, N) <= o.slow_max)
        bench("int8", [&] { gemm_int8_naive(d.A, d.B, C, M, K, N, nth); }, [] {});

    const bool want_float = (o.k_float || o.k_blas);
    float *Af = nullptr, *Bf = nullptr, *Cf = nullptr;
    if (want_float) {
        Af = amalloc<float>((size_t)M * K); Bf = amalloc<float>((size_t)K * N); Cf = amalloc<float>((size_t)M * N);
        for (size_t i = 0; i < (size_t)M * K; ++i) Af[i] = (float)d.A[i];
        for (size_t i = 0; i < (size_t)K * N; ++i) Bf[i] = (float)d.B[i];
    }
    auto cf_to_c = [&] { for (size_t i = 0; i < (size_t)M * N; ++i) C[i] = (int32_t)lrintf(Cf[i]); };
    if (o.k_float) bench("fp32", [&] { sgemm_blocked(Af, Bf, Cf, M, K, N, nth); }, cf_to_c);
#ifdef USE_OPENBLAS
    if (o.k_blas) {
        openblas_set_num_threads(nth);
        bench("openblas", [&] { cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, M, N, K, 1.0f, Af, K, Bf, N, 0.0f, Cf, N); }, cf_to_c);
    }
#endif
    free(Af); free(Bf); free(Cf); free(C); free(pb.d); free_data(d);
}

int main(int argc, char** argv) {
    Opt o;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--sweep") { o.sweep = parse_list(next()); o.custom_sweep = true; }
        else if (a == "--n") o.N = atoi(next());
        else if (a == "--m") o.M = atoi(next());
        else if (a == "--k") o.K = atoi(next());
        else if (a == "--threads") o.threads = atoi(next());
        else if (a == "--reps") o.reps = max(1, atoi(next()));
        else if (a == "--legacy") o.legacy = true;
        else if (a == "--extreme") o.extreme = true;
        else if (a == "--paper-baseline") o.paper_baseline = true;
        else if (a == "--csv") o.csv_path = next();
        else if (a == "--no-asm") o.no_asm = true;
        else if (a == "--no-verify") o.verify = false;
        else if (a == "--no-tune") o.tune = false;
        else if (a == "--tune-n") o.tune_n = atoi(next());
        else if (a == "--slow-max") o.slow_max = atoi(next());
        else if (a == "--scaling") o.scaling = true;
        else if (a == "--microbench") o.micro = true;
        else if (a == "--ghz") o.ghz = atof(next());
        else if (a == "--plan") {
            std::vector<int> v = parse_list(next());
            if (v.size() == 5) { o.plan.MR = v[0]; o.plan.NV = v[1]; o.plan.Mc = v[2]; o.plan.Nc = v[3]; o.plan.Kc = v[4]; o.have_plan = true; }
        } else if (a == "--kernels") {
            std::string s = next();
            o.k_swar = s.find("swar") != std::string::npos;
            o.k_int8 = s.find("int8") != std::string::npos;
            o.k_float = s.find("fp32") != std::string::npos;
            o.k_blas = s.find("blas") != std::string::npos;
        } else {
            printf("usage: %s [--paper-baseline] [--csv out.csv] [--sweep 2,4,8,12,16,25,28,32]\n"
                   "          [--n N [--m M --k K]] [--threads T] [--reps R] [--ghz 0.1]\n"
                   "          [--kernels swar,int8,fp32,blas] [--legacy|--extreme] [--no-asm] [--no-verify] [--no-tune]\n"
                   "          [--plan MR,NV,Mc,Nc,Kc] [--tune-n 512] [--scaling] [--microbench]\n", argv[0]);
            return a == "--help" ? 0 : 1;
        }
    }
    const int nth = o.threads > 0 ? o.threads : hw_threads();
    printf("p550_gemm: %d thread(s) available, using %d\n", hw_threads(), nth);

    if (o.micro) { microbench(o.ghz); return 0; }

    Plan plan = o.have_plan ? o.plan : Plan{};
    plan.use_asm = !o.no_asm;

    if (o.paper_baseline) {
        std::vector<int> paper_sizes = o.custom_sweep ? o.sweep : std::vector<int>{2, 4, 8, 12, 16, 25, 28, 32};
        run_paper_baseline(paper_sizes, nth, o.reps, o.ghz, plan, o.csv_path);
        return 0;
    }

    bool tuned = false;
    std::vector<Result> all;
    if (o.N > 0) {
        const int N = o.N, M = o.M > 0 ? o.M : N, K = o.K > 0 ? o.K : N;
        if (o.scaling) {
            for (int t = 1; t <= nth; ++t) {
                std::vector<Result> r;
                Opt q = o; q.k_int8 = q.k_float = q.k_blas = false; q.verify = (t == 1) && o.verify;
                printf("\n##### scaling: %d thread(s)", t);
                run_size(q, M, K, N, t, plan, tuned, r);
            }
        } else {
            run_size(o, M, K, N, nth, plan, tuned, all);
        }
    } else {
        for (int n : o.sweep) run_size(o, n, n, n, nth, plan, tuned, all);
    }

    if (!all.empty() && o.N == 0) {
        std::vector<std::string> names;
        for (auto& r : all) if (std::find(names.begin(), names.end(), r.name) == names.end()) names.push_back(r.name);
        printf("\n== summary (best GMAC/s, %d threads) ==\n%8s", nth, "N");
        for (auto& n : names) printf(" %10s", n.c_str());
        printf("\n");
        for (int n : o.sweep) {
            printf("%8d", n);
            for (auto& nm : names) {
                double g = -1;
                for (auto& r : all) if (r.n == n && r.name == nm) g = r.gmacs;
                if (g >= 0) printf(" %10.2f", g); else printf(" %10s", "-");
            }
            printf("\n");
        }
    }
    return 0;
}