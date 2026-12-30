#include "vcr_core.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <queue>
#include <thread>

#if defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "pocketfft_hdronly.h"

namespace vcr {

namespace {

struct Prof {
    std::atomic<int64_t> ns[32];
    const char* names[32] = {};
    Prof() { for (auto& v : ns) v = 0; }
    ~Prof() {
        if (!getenv("VCR_PROF")) return;
        for (int i = 0; i < 32; i++)
            if (names[i]) fprintf(stderr, "%-14s %8.1f ms\n", names[i], ns[i] / 1e6);
    }
};
Prof g_prof;
struct PT {
    int id;
    std::chrono::steady_clock::time_point t0;
    PT(int i, const char* n) : id(i), t0(std::chrono::steady_clock::now()) { g_prof.names[i] = n; }
    ~PT() { g_prof.ns[id] += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count(); }
};
#define PROF(i, n) PT _pt##i(i, n)

inline uint64_t splitmix(uint64_t& x) {
    uint64_t z = (x += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

struct Rng {
    uint64_t s[4];
    bool spare_ok = false;
    double spare = 0;

    Rng(std::initializer_list<int64_t> keys) {
        uint64_t h = 0x6a09e667f3bcc908ULL;
        for (int64_t k : keys) {
            h ^= (uint64_t)k;
            splitmix(h);
            h = splitmix(h);
        }
        for (auto& v : s) v = splitmix(h);
    }
    static inline uint64_t rotl(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }
    inline uint64_t next() {
        uint64_t r = rotl(s[1] * 5, 7) * 9, t = s[1] << 17;
        s[2] ^= s[0];
        s[3] ^= s[1];
        s[1] ^= s[2];
        s[0] ^= s[3];
        s[2] ^= t;
        s[3] = rotl(s[3], 45);
        return r;
    }
    inline double uniform() { return (next() >> 11) * 0x1.0p-53; }
    inline double uniform(double a, double b) { return a + (b - a) * uniform(); }
    inline float uniformf() { return (next() >> 40) * 0x1.0p-24f; }
    double normal() {
        if (spare_ok) {
            spare_ok = false;
            return spare;
        }
        double u, v, q;
        do {
            u = 2 * uniform() - 1;
            v = 2 * uniform() - 1;
            q = u * u + v * v;
        } while (q >= 1 || q == 0);
        double m = std::sqrt(-2 * std::log(q) / q);
        spare = v * m;
        spare_ok = true;
        return u * m;
    }
    double normal(double mu, double sd) { return mu + sd * normal(); }
    void fill_normal(float* out, size_t n);
    inline float znorm();
    int64_t integers(int64_t n) { return (int64_t)(uniform() * n); }
    double exponential(double scale) { return -scale * std::log(1 - uniform()); }
    double lognormal(double mu, double sig) { return std::exp(normal(mu, sig)); }
    int64_t geometric(double p) { return (int64_t)std::ceil(std::log(1 - uniform()) / std::log(1 - p)); }
    int64_t poisson(double lam) {
        if (lam <= 0) return 0;
        if (lam < 30) {
            double L = std::exp(-lam), p = 1;
            int64_t k = 0;
            do {
                k++;
                p *= uniform();
            } while (p > L);
            return k - 1;
        }
        return std::max<int64_t>(0, (int64_t)std::llround(normal(lam, std::sqrt(lam))));
    }
    double sign() { return (next() >> 63) ? 1.0 : -1.0; }
};

struct Zig {
    uint32_t kn[128];
    float wn[128], fn[128];
    Zig() {
        const double m1 = 2147483648.0;
        double dn = 3.442619855899, tn = dn, vn = 9.91256303526217e-3;
        double q = vn / std::exp(-.5 * dn * dn);
        kn[0] = (uint32_t)((dn / q) * m1);
        kn[1] = 0;
        wn[0] = (float)(q / m1);
        wn[127] = (float)(dn / m1);
        fn[0] = 1.0f;
        fn[127] = (float)std::exp(-.5 * dn * dn);
        for (int i = 126; i >= 1; i--) {
            dn = std::sqrt(-2. * std::log(vn / dn + std::exp(-.5 * dn * dn)));
            kn[i + 1] = (uint32_t)((dn / tn) * m1);
            tn = dn;
            fn[i] = (float)std::exp(-.5 * dn * dn);
            wn[i] = (float)(dn / m1);
        }
    }
};
const Zig g_zig;

constexpr int NTAB_BITS = 20;
constexpr uint32_t NTAB_N = 1u << NTAB_BITS, NTAB_MASK = NTAB_N - 1;

static const float* normal_table() {
    static std::once_flag once;
    static std::vector<float> tab;
    std::call_once(once, [] {
        tab.resize(NTAB_N + 1024);
        Rng r({0x5eed, 77, 1234567});
        double s2 = 0;
        for (uint32_t i = 0; i < NTAB_N; i++) {
            tab[i] = r.znorm();
            s2 += (double)tab[i] * tab[i];
        }
        float k = (float)(1.0 / std::sqrt(s2 / NTAB_N));
        for (uint32_t i = 0; i < NTAB_N; i++) tab[i] *= k;
        for (int i = 0; i < 1024; i++) tab[NTAB_N + i] = tab[i];
    });
    return tab.data();
}

void Rng::fill_normal(float* out, size_t n) {
    PROF(6, "fill_normal");
    const float* T = normal_table();
    const float h = 0.70710678f;
    for (size_t b0 = 0; b0 < n; b0 += 1024) {
        size_t bn = std::min<size_t>(1024, n - b0);
        uint64_t u = next();
        const float* ta = T + (uint32_t)(u & NTAB_MASK);
        const float* tb = T + (uint32_t)((u >> 24) & NTAB_MASK);
        float sa = (u >> 62) & 1 ? -h : h, sb = (u >> 63) ? -h : h;
        float* o = out + b0;
        for (size_t i = 0; i < bn; i++) o[i] = sa * ta[i] + sb * tb[i];
    }
}

inline float Rng::znorm() {
    for (;;) {
        uint64_t u = next();
        int iz = (int)(u & 127);
        int32_t hz = (int32_t)(u >> 32);
        uint32_t ahz = hz < 0 ? (uint32_t)(-(int64_t)hz) : (uint32_t)hz;
        float x = hz * g_zig.wn[iz];
        if (ahz < g_zig.kn[iz]) return x;
        if (iz == 0) {
            const float r = 3.442620f;
            float xx, yy;
            do {
                xx = -std::log(1.0f - uniformf()) * 0.2904764f;
                yy = -std::log(1.0f - uniformf());
            } while (yy + yy < xx * xx);
            return hz > 0 ? r + xx : -r - xx;
        }
        if (g_zig.fn[iz] + uniformf() * (g_zig.fn[iz - 1] - g_zig.fn[iz]) < std::exp(-.5f * x * x)) return x;
    }
}

inline float fast_tanh(float x) {
    if (x > 6.0f) return 1.0f;
    if (x < -6.0f) return -1.0f;
    float x2 = x * x;
    float p = x * (2027025.0f + x2 * (270270.0f + x2 * (6930.0f + x2 * 36.0f)));
    float q = 2027025.0f + x2 * (945945.0f + x2 * (51975.0f + x2 * (630.0f + x2)));
    float r = p / q;
    return r > 1.0f ? 1.0f : (r < -1.0f ? -1.0f : r);
}

inline float fast_atan2(float y, float x) {
    float ax = std::fabs(x), ay = std::fabs(y);
    float mx = std::max(ax, ay), mn = std::min(ax, ay);
    if (mx == 0.0f) return 0.0f;
    float a = mn / mx, s = a * a;
    float r = ((((((-0.0040540580f * s + 0.0218612288f) * s - 0.0559098861f) * s + 0.0964200441f) * s - 0.1390853351f) * s + 0.1994653599f) * s - 0.3332985605f) * s * a + a;
    if (ay > ax) r = 1.57079637f - r;
    if (x < 0) r = 3.14159274f - r;
    return y < 0 ? -r : r;
}

inline double clampd(double x, double a, double b) { return x < a ? a : (x > b ? b : x); }
inline double smoothstep(double x) {
    x = clampd(x, 0.0, 1.0);
    return x * x * (3 - 2 * x);
}
inline int64_t fdiv(int64_t a, int64_t b) {
    int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) q--;
    return q;
}

int next_fast_len(int n) {
    int best = 1;
    while (best < n) best <<= 1;
    for (int64_t p5 = 1; p5 < best; p5 *= 5)
        for (int64_t p35 = p5; p35 < best; p35 *= 3) {
            int64_t q = p35;
            while (q < n) q *= 2;
            if (q < best) best = (int)q;
        }
    return best;
}

inline double interp_lines(const double* v, double pos) {
    if (pos <= 0) return v[0];
    double q = pos / LINE;
    if (q >= NL - 1) return v[NL - 1];
    int i = (int)q;
    double f = q - i;
    return v[i] * (1 - f) + v[i + 1] * f;
}

void interp_fill(const double* v, int64_t p0, int stride, int n, float* out) {
    int i = 0;
    while (i < n && p0 + (int64_t)i * stride <= 0) out[i++] = (float)v[0];
    while (i < n) {
        int64_t pos = p0 + (int64_t)i * stride;
        int64_t q = pos / LINE;
        if (q >= NL - 1) break;
        int64_t seg_end = (q + 1) * LINE;
        double a = v[q], d = (v[q + 1] - v[q]) / LINE;
        int m = (int)std::min<int64_t>(n - i, (seg_end - pos + stride - 1) / stride);
        double off = (double)(pos - q * LINE);
        for (int t = 0; t < m; t++) out[i + t] = (float)(a + d * (off + (double)t * stride));
        i += m;
    }
    while (i < n) out[i++] = (float)v[NL - 1];
}

template <class T>
void gauss1d(const T* in, T* out, int n, double sigma) {
    PROF(3, "gauss1d");
    int r = (int)(4.0 * sigma + 0.5);
    std::vector<float> w(2 * r + 1);
    double s = 0;
    for (int i = -r; i <= r; i++) s += (w[i + r] = (float)std::exp(-0.5 * (i / sigma) * (i / sigma)));
    for (auto& x : w) x = (float)(x / s);
    auto at = [&](int i) -> const T& {
        while (i < 0 || i >= n) {
            if (i < 0) i = -i - 1;
            if (i >= n) i = 2 * n - i - 1;
        }
        return in[i];
    };
    int a = std::min(r, n), b = std::max(a, n - r);
    for (int i = 0; i < a; i++) {
        T acc = T(0);
        for (int k = -r; k <= r; k++) acc += w[k + r] * at(i + k);
        out[i] = acc;
    }
    for (int i = a; i < b; i++) {
        T acc = w[r] * in[i];
        for (int k = 1; k <= r; k++) acc += w[r + k] * (in[i - k] + in[i + k]);
        out[i] = acc;
    }
    for (int i = b; i < n; i++) {
        T acc = T(0);
        for (int k = -r; k <= r; k++) acc += w[k + r] * at(i + k);
        out[i] = acc;
    }
}

template <class T>
void gauss1d_inplace(std::vector<T>& v, double sigma) {
    std::vector<T> o(v.size());
    gauss1d(v.data(), o.data(), (int)v.size(), sigma);
    v.swap(o);
}

void uniform1d(const float* in, float* out, int n, int size) {
    int a = size / 2, b = size - 1 - a;
    auto at = [&](int i) {
        while (i < 0 || i >= n) {
            if (i < 0) i = -i - 1;
            if (i >= n) i = 2 * n - i - 1;
        }
        return in[i];
    };
    double acc = 0;
    for (int k = -a; k <= b; k++) acc += at(k);
    const double inv = 1.0 / size;
    out[0] = (float)(acc * inv);
    int i = 1;
    for (; i < n && i - a - 1 < 0; i++) {
        acc += at(i + b) - at(i - a - 1);
        out[i] = (float)(acc * inv);
    }
    int lim = n - b;
    for (; i < lim; i++) {
        acc += (double)in[i + b] - (double)in[i - a - 1];
        out[i] = (float)(acc * inv);
    }
    for (; i < n; i++) {
        acc += at(i + b) - at(i - a - 1);
        out[i] = (float)(acc * inv);
    }
}

std::vector<uint8_t> maxfilt(const std::vector<uint8_t>& m, int size) {
    int n = (int)m.size(), a = size / 2, b = size - 1 - a;
    std::vector<int> cs(n + 1, 0);
    for (int i = 0; i < n; i++) cs[i + 1] = cs[i] + (m[i] ? 1 : 0);
    std::vector<uint8_t> o(n);
    for (int i = 0; i < n; i++) {
        int lo = i - a, hi = i + b;
        bool any = false;
        if (lo < 0) any |= cs[std::min(n, -lo)] > 0;
        if (hi >= n) any |= (cs[n] - cs[std::max(0, n - (hi - n + 1))]) > 0;
        int l = std::max(lo, 0), h = std::min(hi, n - 1);
        if (h >= l) any |= (cs[h + 1] - cs[l]) > 0;
        o[i] = any;
    }
    return o;
}

struct FiltCache {
    std::mutex mu;
    std::map<std::tuple<int, int, double, double>, std::shared_ptr<std::vector<cf>>> m;
    std::shared_ptr<std::vector<cf>> get(int name, int N, const Params& P) {
        auto key = std::make_tuple(name, N, P.rec_mhz, P.luma_mhz);
        std::lock_guard<std::mutex> lk(mu);
        auto it = m.find(key);
        if (it != m.end()) return it->second;
        auto h = std::make_shared<std::vector<cf>>(N / 2 + 1);
        for (int i = 0; i <= N / 2; i++) {
            double f = (double)i * FS / N;
            std::complex<double> v;
            if (name == 0) {
                double lp = 1 / std::sqrt(1 + std::pow(f / (P.rec_mhz * 1e6), 8));
                v = lp * std::complex<double>(1, f / 0.9e6) / std::complex<double>(1, f / 2.6e6);
            } else {
                double lp = 1 / std::sqrt(1 + std::pow(f / (P.luma_mhz * 1e6), 4));
                v = lp * std::complex<double>(1, f / 2.6e6) / std::complex<double>(1, f / 0.9e6);
            }
            (*h)[i] = cf((float)(v.real() / N), (float)(v.imag() / N));
        }
        if (m.size() > 16) m.clear();
        m[key] = h;
        return h;
    }
};
FiltCache g_filt;

struct Scratch {
    std::vector<double> tf;
    std::vector<float> A, Bv, gzv, ire, env, mag, Y, lo, Y0, xp, sy, yr, q1, q2, q3;
    std::vector<cf> r, gn, gs, hn, c, cn, cs, cp, tmp, sc, rb;
    std::vector<uint8_t> drop, dd;
};
Scratch& scratch(int slot) {
    static thread_local Scratch s[9];
    return s[std::min(8, std::max(0, slot))];
}

constexpr int FIRL = 64;

struct Fir {
    std::vector<float> taps;
    int a = 0, b = 0;
};

struct FirCache {
    std::mutex mu;
    std::map<std::tuple<int, double, double>, std::shared_ptr<Fir>> m;
    std::shared_ptr<Fir> get(int name, const Params& P) {
        auto key = std::make_tuple(name, P.rec_mhz, P.luma_mhz);
        std::lock_guard<std::mutex> lk(mu);
        auto it = m.find(key);
        if (it != m.end()) return it->second;
        const int N = 1 << 16;
        std::vector<std::complex<double>> Hs(N / 2 + 1);
        for (int i = 0; i <= N / 2; i++) {
            double f = (double)i * FS / N;
            std::complex<double> v;
            if (name == 0) {
                double lp = 1 / std::sqrt(1 + std::pow(f / (P.rec_mhz * 1e6), 8));
                v = lp * std::complex<double>(1, f / 0.9e6) / std::complex<double>(1, f / 2.6e6);
            } else {
                double lp = 1 / std::sqrt(1 + std::pow(f / (P.luma_mhz * 1e6), 4));
                v = lp * std::complex<double>(1, f / 2.6e6) / std::complex<double>(1, f / 0.9e6);
            }
            Hs[i] = v / (double)N;
        }
        std::vector<double> h(N);
        pocketfft::shape_t shp{(size_t)N};
        pocketfft::stride_t sc{sizeof(std::complex<double>)}, sr{sizeof(double)};
        pocketfft::c2r(shp, sc, sr, 0, pocketfft::BACKWARD, Hs.data(), h.data(), 1.0, 1);
        std::vector<double> pre(N);
        double acc = 0;
        for (int i = 0; i < N; i++) {
            int lag = i - N / 2;
            acc += h[(lag + N) % N];
            pre[i] = acc;
        }
        auto err = [&](int a, int b) {
            double e = 0;
            int ia = a + N / 2, ib = b + N / 2;
            for (int i = 0; i < ia; i++) e = std::max(e, std::fabs(pre[i]));
            double left = ia > 0 ? pre[ia - 1] : 0.0;
            for (int i = ib + 1; i < N; i++) e = std::max(e, std::fabs(left + pre[i] - pre[ib]));
            return e;
        };
        int a = -FIRL / 2, b = FIRL / 2 - 1;
        const double tol = std::max(5e-4, err(a, b) * 1.15);
        while (b - a + 1 > 8) {
            bool leftFirst = std::fabs(h[(a + N) % N]) <= std::fabs(h[(b + N) % N]);
            bool done = true;
            for (int side = 0; side < 2 && done; side++) {
                bool left = (side == 0) == leftFirst;
                if (left && a < -2 && err(a + 1, b) <= tol) {
                    a++;
                    done = false;
                } else if (!left && b > 2 && err(a, b - 1) <= tol) {
                    b--;
                    done = false;
                }
            }
            if (done) break;
        }
        auto fir = std::make_shared<Fir>();
        fir->a = a;
        fir->b = b;
        fir->taps.resize(b - a + 1);
        for (int lag = a; lag <= b; lag++) fir->taps[lag - a] = (float)h[(lag + N) % N];
        if (m.size() > 16) m.clear();
        m[key] = fir;
        return fir;
    }
};
FirCache g_fir;

void fft_filter(const float* x, int M, float* out, int name, const Params& P, Scratch& FS_) {
    PROF(0, "fir_filter");
    auto tp = g_fir.get(name, P);
    const float* h = tp->taps.data();
    const int a = tp->a, b = tp->b, nt = b - a + 1;
    auto& xp = FS_.xp;
    xp.resize((size_t)M + nt);
    std::fill(xp.begin(), xp.begin() + b, 0.0f);
    std::memcpy(xp.data() + b, x, sizeof(float) * M);
    std::fill(xp.begin() + b + M, xp.end(), 0.0f);
    constexpr int BS = 2048;
    for (int b0 = 0; b0 < M; b0 += BS) {
        int bn = std::min(BS, M - b0);
        float acc[BS];
        for (int i = 0; i < bn; i++) acc[i] = 0.0f;
        for (int t = 0; t < nt; t++) {
            float hk = h[t];
            const float* src = xp.data() + b0 + (b - a - t);
            for (int i = 0; i < bn; i++) acc[i] += hk * src[i];
        }
        std::memcpy(out + b0, acc, sizeof(float) * bn);
    }
}

class Pool {
public:
    explicit Pool(int n) {
        for (int i = 0; i < n; i++)
            th_.emplace_back([this] {
#if defined(__linux__)
                setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -8);
#endif
                for (;;) {
                    std::function<void()> job;
                    {
                        std::unique_lock<std::mutex> lk(mu_);
                        cv_.wait(lk, [this] { return stop_ || !q_.empty(); });
                        if (stop_ && q_.empty()) return;
                        job = std::move(q_.front());
                        q_.pop_front();
                    }
                    job();
                }
            });
    }
    ~Pool() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& t : th_) t.join();
    }
    template <class F>
    auto submit(F f) -> std::future<decltype(f())> {
        auto task = std::make_shared<std::packaged_task<decltype(f())()>>(std::move(f));
        auto fut = task->get_future();
        {
            std::lock_guard<std::mutex> lk(mu_);
            q_.push_back([task] { (*task)(); });
        }
        cv_.notify_one();
        return fut;
    }

private:
    std::vector<std::thread> th_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> q_;
    bool stop_ = false;
};

template <class V>
class Memo {
public:
    Memo(std::function<std::shared_ptr<const V>(int64_t)> fn, size_t size) : fn_(std::move(fn)), size_(size) {}
    std::shared_ptr<const V> operator()(int64_t k) {
        std::shared_future<std::shared_ptr<const V>> fut;
        std::promise<std::shared_ptr<const V>> pr;
        bool mine = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = m_.find(k);
            if (it != m_.end()) {
                fut = it->second;
            } else {
                fut = pr.get_future().share();
                m_[k] = fut;
                order_.push_back(k);
                while (order_.size() > size_) {
                    m_.erase(order_.front());
                    order_.pop_front();
                }
                mine = true;
            }
        }
        if (mine) {
            try {
                pr.set_value(fn_(k));
            } catch (...) {
                pr.set_exception(std::current_exception());
            }
        }
        return fut.get();
    }

private:
    std::function<std::shared_ptr<const V>(int64_t)> fn_;
    size_t size_;
    std::mutex mu_;
    std::map<int64_t, std::shared_future<std::shared_ptr<const V>>> m_;
    std::deque<int64_t> order_;
};

struct Chunk {
    std::vector<float> y;
    std::vector<cf> c;
    float env = -1;
};

constexpr float NLE_T = 9.0f;
constexpr float NLE_A = 1.2387f;

class NonLinEmph {
public:
    static float gain(float a) { return NLE_A * a; }

    static void lowpass(const float* y, int n, float* lp) {
        constexpr int LN = 8, WU = 72;
        const float al = NLE_ALPHA;
        int L = (n + LN - 1) / LN;
        float st[LN];
        for (int s = 0; s < LN; s++) {
            int a = s * L;
            if (a >= n) {
                st[s] = 0;
                continue;
            }
            int w0 = std::max(0, a - WU);
            float v = y[w0];
            for (int i = w0; i < a; i++) v += al * (y[i] - v);
            st[s] = v;
        }
        int full = n / L;
        for (int t = 0; t < L; t++) {
            for (int s = 0; s < full; s++) {
                int i = s * L + t;
                st[s] += al * (y[i] - st[s]);
                lp[i] = st[s];
            }
        }
        for (int s = full; s < LN; s++) {
            for (int i = s * L; i < std::min(n, (s + 1) * L); i++) {
                st[s] += al * (y[i] - st[s]);
                lp[i] = st[s];
            }
        }
    }

    static void emphasize(float* y, int n, float amt) {
        if (amt <= 0 || n <= 0) return;
        const float a = gain(amt), it2 = 1.0f / (NLE_T * NLE_T);
        static thread_local std::vector<float> lpv;
        lpv.resize(n);
        float* lp = lpv.data();
        lowpass(y, n, lp);
        for (int i = 0; i < n; i++) {
            float h = y[i] - lp[i];
            y[i] = lp[i] + h * (1.0f + a / (1.0f + h * h * it2));
        }
    }

    static void deemphasize(float* y, int n, float amt) {
        if (amt <= 0 || n <= 0) return;
        auto t = table(amt);
        const float* tb = t->data();
        const float sc = 1.0f / NLE_STEP, lim = NLE_RANGE - 1.0f;
        static thread_local std::vector<float> lpv;
        lpv.resize(n);
        float* lp = lpv.data();
        lowpass(y, n, lp);
        for (int i = 0; i < n; i++) {
            float z = y[i] - lp[i];
            float u = z < -lim ? -lim : (z > lim ? lim : z);
            float p = (u + NLE_RANGE) * sc;
            int j = (int)p;
            float f = p - j;
            y[i] = lp[i] + tb[j] + (tb[j + 1] - tb[j]) * f + (z - u);
        }
    }

private:
    static constexpr float NLE_ALPHA = 0.355f;
    static constexpr float NLE_RANGE = 256.0f;
    static constexpr float NLE_STEP = 0.125f;

    static std::shared_ptr<const std::vector<float>> table(float amt) {
        static std::mutex mu;
        static float last = -1;
        static std::shared_ptr<const std::vector<float>> tab;
        std::lock_guard<std::mutex> lk(mu);
        if (tab && last == amt) return tab;
        const float a = gain(amt), it2 = 1.0f / (NLE_T * NLE_T);
        int nt = (int)(2 * NLE_RANGE / NLE_STEP) + 2;
        auto v = std::make_shared<std::vector<float>>(nt);
        for (int j = 0; j < nt; j++) {
            double z = -NLE_RANGE + j * NLE_STEP, lo = -NLE_RANGE, hi = NLE_RANGE;
            for (int it = 0; it < 60; it++) {
                double m = 0.5 * (lo + hi);
                double g = m * (1.0 + a / (1.0 + m * m * it2));
                if (g < z) lo = m;
                else hi = m;
            }
            (*v)[j] = (float)(0.5 * (lo + hi));
        }
        tab = v;
        last = amt;
        return tab;
    }
};

class Stream {
public:
    Stream(std::function<std::shared_ptr<const Chunk>(int64_t)> fn, int64_t off) : off_(off), memo_(std::move(fn), 16) {}
    void get(int64_t a, int64_t b, std::vector<float>& y, std::vector<cf>& c) {
        y.resize(b - a);
        c.resize((b - a) / D);
        int64_t j0 = fdiv(a - off_, SPF), j1 = fdiv(b - 1 - off_, SPF);
        for (int64_t j = j0; j <= j1; j++) {
            auto ch = memo_(j);
            int64_t st = j * SPF + off_;
            int64_t lo = std::max(a, st), hi = std::min(b, st + (int64_t)SPF);
            std::memcpy(y.data() + (lo - a), ch->y.data() + (lo - st), sizeof(float) * (hi - lo));
            int64_t c0 = (lo - st) / D, c1 = (hi - st) / D;
            std::memcpy(c.data() + (lo - a) / D, ch->c.data() + c0, sizeof(cf) * (c1 - c0));
        }
    }

private:
    int64_t off_;
    Memo<Chunk> memo_;
};

struct Layout {
    std::vector<float> sync;
    std::vector<int> burst;
    int ap0;
    explicit Layout(int f) {
        sync.assign(SPF, 0.0f);
        for (int hl = 0; hl < 18; hl++) {
            int p = hl * HALF, w = (6 <= hl && hl < 12) ? HALF - 67 : 33;
            for (int i = p; i < p + w; i++) sync[i] = -40.0f;
        }
        std::vector<int> st;
        for (int i = 0; i < 263; i++) {
            int p = f * HALF + i * LINE;
            if (p >= 18 * HALF && p + 67 <= SPF) st.push_back(p);
        }
        for (int p : st)
            for (int i = p; i < p + 67; i++) sync[i] = -40.0f;
        for (int p : st)
            if (p + 112 <= SPF)
                for (int i = 0; i < 6; i++) burst.push_back((p + 80) / D + i);
        ap0 = f * HALF;
    }
};
const Layout& layout(int f) {
    static Layout L0(0), L1(1);
    return f ? L1 : L0;
}

struct ResizeTab {
    int up_sx[ACTW];
    float up_fx[ACTW];
    static constexpr int CWN = ACTW / D + 1;
    int dn_start[CWN], dn_n[CWN];
    float dn_w[CWN][8];
    ResizeTab() {
        const int sw = W;
        {
            const int dw = ACTW;
            double scale = (double)sw / dw, inv = (double)dw / sw;
            for (int dx = 0; dx < dw; dx++) {
                int sx = (int)std::floor(dx * scale);
                float fx = (float)((dx + 1) - (sx + 1) * inv);
                fx = fx <= 0 ? 0.f : fx - std::floor(fx);
                if (sx < 0) {
                    fx = 0;
                    sx = 0;
                }
                if (sx >= sw - 1) {
                    fx = 0;
                    sx = sw - 2;
                    fx = 1.0f;
                }
                up_sx[dx] = sx;
                up_fx[dx] = fx;
            }
        }
        {
            const int dw = CWN;
            double scale = (double)sw / dw;
            for (int dx = 0; dx < dw; dx++) {
                double fsx1 = dx * scale, fsx2 = fsx1 + scale;
                double cw = std::min(scale, (double)sw - fsx1);
                int sx1 = (int)std::ceil(fsx1), sx2 = (int)std::floor(fsx2);
                sx2 = std::min(sx2, sw - 1);
                sx1 = std::min(sx1, sx2);
                int n = 0, start = sx1;
                float* w = dn_w[dx];
                if (sx1 - fsx1 > 1e-3) {
                    start = sx1 - 1;
                    w[n++] = (float)((sx1 - fsx1) / cw);
                }
                for (int sx = sx1; sx < sx2; sx++) w[n++] = (float)(1.0 / cw);
                if (fsx2 - sx2 > 1e-3) w[n++] = (float)(std::min(std::min(fsx2 - sx2, 1.0), cw) / cw);
                dn_start[dx] = start;
                dn_n[dx] = n;
            }
        }
    }
};
const ResizeTab& resize_tab() {
    static ResizeTab t;
    return t;
}

std::atomic<bool> g_mv{false};

double mv_level(double t) {
    double ph = std::fmod(t, 22.0);
    if (ph < 0) ph += 22.0;
    ph /= 22.0;
    double dn = smoothstep((ph - 0.40) / 0.10), up = smoothstep((ph - 0.90) / 0.10);
    return 12.0 + 106.0 * (1 - dn + up);
}

struct GTaps {
    int r;
    std::vector<float> w;
};

static const GTaps& gtaps(double sigma) {
    static std::mutex mu;
    static std::map<int, std::unique_ptr<GTaps>> cache;
    int key = (int)std::lround(sigma * 1000);
    std::lock_guard<std::mutex> lk(mu);
    auto& e = cache[key];
    if (!e) {
        e.reset(new GTaps);
        e->r = std::max(1, (int)std::ceil(3.2 * sigma));
        e->w.resize(2 * e->r + 1);
        double s = 0;
        for (int t = -e->r; t <= e->r; t++) s += (e->w[t + e->r] = (float)std::exp(-0.5 * t * t / (sigma * sigma)));
        for (auto& v : e->w) v = (float)(v / s);
    }
    return *e;
}

static void smooth_dec(const std::vector<cf>& in, std::vector<cf>& out, double sig_full) {
    double var = sig_full * sig_full - 3.25;
    const int nd = (int)in.size();
    out.resize(nd);
    if (var <= 1.0) {
        std::copy(in.begin(), in.end(), out.begin());
        return;
    }
    const GTaps& g = gtaps(std::sqrt(var) / D);
    const int r = g.r;
    const float* w = g.w.data() + r;
    const float* src = reinterpret_cast<const float*>(in.data());
    float* dst = reinterpret_cast<float*>(out.data());
    for (int m = 0; m < nd; m++) {
        if (m >= r && m + r < nd) {
            float re = 0, im = 0;
            const float* p = src + 2 * (m - r);
            for (int t = 0; t <= 2 * r; t++) {
                re += p[2 * t] * w[t - r];
                im += p[2 * t + 1] * w[t - r];
            }
            dst[2 * m] = re;
            dst[2 * m + 1] = im;
        } else {
            float re = 0, im = 0, ws = 0;
            for (int t = -r; t <= r; t++) {
                int q = std::min(nd - 1, std::max(0, m + t));
                re += src[2 * q] * w[t];
                im += src[2 * q + 1] * w[t];
                ws += w[t];
            }
            dst[2 * m] = re / ws;
            dst[2 * m + 1] = im / ws;
        }
    }
}

static void composite_path(std::vector<float>& y, std::vector<cf>& c, int64_t pos0, bool comb, float amt, double sig_c, double sig_y,
                           std::vector<float>* hist) {
    if (amt <= 0) return;
    PROF(22, "composite");
    const int n = (int)y.size(), nd = (int)c.size();
    if (n < 64 || nd < 8) return;
    static const float RS[4] = {0, 1, 0, -1}, RC[4] = {1, 0, -1, 0};
    const int ph0 = (int)(((pos0 % 4) + 4) % 4);
    float RS20[20], RC20[20];
    for (int t = 0; t < 20; t++) {
        RS20[t] = RS[(ph0 + t) & 3];
        RC20[t] = RC[(ph0 + t) & 3];
    }
    static thread_local std::vector<float> x, dv;
    static thread_local std::vector<cf> bx, cy, cc;
    x.resize(n);
    const int nblk = (n + 19) / 20;
    for (int b = 0; b < nblk; b++) {
        for (int mi = 0; mi < 4; mi++) {
            int m = b * 4 + mi;
            cf c0 = c[std::min(m, nd - 1)], c1 = c[std::min(m + 1, nd - 1)];
            float r0 = c0.real(), i0 = c0.imag(), dr = (c1.real() - r0) * 0.2f, di = (c1.imag() - i0) * 0.2f;
            int ib = m * D;
            if (ib + D <= n) {
                for (int t = 0; t < D; t++) {
                    int k = mi * D + t;
                    x[ib + t] = y[ib + t] + (r0 + dr * t) * RS20[k] + (i0 + di * t) * RC20[k];
                }
            } else {
                for (int t = 0; ib + t < n; t++) {
                    int k = mi * D + t;
                    x[ib + t] = y[ib + t] + (r0 + dr * t) * RS20[k] + (i0 + di * t) * RC20[k];
                }
            }
        }
    }
    const float* src = x.data();
    if (comb) {
        dv.resize(n);
        const bool hv = hist && (int)hist->size() == LINE;
        for (int i = 0; i < n; i++) {
            float pv = i >= LINE ? x[i - LINE] : (hv ? (*hist)[i] : x[std::min(n - 1, i + LINE)]);
            dv[i] = 0.5f * (x[i] - pv);
        }
        src = dv.data();
    }
    static const float TW[8] = {1, 2, 3, 4, 4, 3, 2, 1};
    float WR[4][8], WI[4][8];
    for (int p = 0; p < 4; p++)
        for (int k = 0; k < 8; k++) {
            WR[p][k] = TW[k] * RS[(p + k) & 3] * 0.1f;
            WI[p][k] = TW[k] * RC[(p + k) & 3] * 0.1f;
        }
    bx.resize(nd);
    for (int m = 0; m < nd; m++) {
        int i0 = m * D - 3;
        float re = 0, im = 0;
        if (i0 >= 0 && i0 + 8 <= n) {
            const float* wr = WR[(ph0 + i0) & 3];
            const float* wi = WI[(ph0 + i0) & 3];
            const float* sp = src + i0;
            for (int k = 0; k < 8; k++) {
                re += sp[k] * wr[k];
                im += sp[k] * wi[k];
            }
            bx[m] = cf(re, im);
            continue;
        } else {
            for (int k = 0; k < 8; k++) {
                int ii = std::min(n - 1, std::max(0, i0 + k));
                int ph = (ph0 + i0 + k + 400) & 3;
                float v = src[ii] * TW[k];
                re += v * RS[ph];
                im += v * RC[ph];
            }
        }
        bx[m] = cf(re * 0.1f, im * 0.1f);
    }
    smooth_dec(bx, cc, sig_c);
    smooth_dec(bx, cy, sig_y);
    if (hist) hist->assign(x.end() - std::min(n, LINE), x.end());
    for (int b = 0; b < nblk; b++) {
        for (int mi = 0; mi < 4; mi++) {
            int m = b * 4 + mi;
            cf c0 = cy[std::min(m, nd - 1)], c1 = cy[std::min(m + 1, nd - 1)];
            float r0 = c0.real(), i0 = c0.imag(), dr = (c1.real() - r0) * 0.2f, di = (c1.imag() - i0) * 0.2f;
            int ib = m * D;
            int tn = std::min(D, n - ib);
            for (int t = 0; t < tn; t++) {
                int k = mi * D + t;
                float yn = x[ib + t] - ((r0 + dr * t) * RS20[k] + (i0 + di * t) * RC20[k]);
                y[ib + t] += amt * (yn - y[ib + t]);
            }
        }
    }
    for (int m = 0; m < nd; m++) c[m] += amt * (cc[m] - c[m]);
}

std::shared_ptr<Chunk> encode_field(const std::vector<uint8_t>& rgb, int f, int64_t j) {
    PROF(15, "encode");
    const Layout& L = layout(f);
    auto ch = std::make_shared<Chunk>();
    ch->y = L.sync;
    ch->c.assign(SPFD, cf(0, 0));
    for (int i : L.burst) ch->c[i] = cf(-20.0f, 0.0f);
    constexpr int CW = ACTW / D + 1;
    const ResizeTab& T = resize_tab();
    float yl[W];
    for (int row = 0; row < 240; row++) {
        const uint8_t* s = rgb.data() + (size_t)(2 * row + f) * W * 3;
        for (int x = 0; x < W; x++) yl[x] = (.299f / 255.0f) * s[x * 3] + (.587f / 255.0f) * s[x * 3 + 1] + (.114f / 255.0f) * s[x * 3 + 2];
        int ap = L.ap0 + (20 + row) * LINE;
        float* yo = ch->y.data() + ap + ACT0;
        for (int x = 0; x < ACTW; x++) {
            int sx = T.up_sx[x];
            float fx = T.up_fx[x];
            yo[x] = 7.5f + 92.5f * (yl[sx] * (1 - fx) + yl[sx + 1] * fx);
        }
        cf* co = ch->c.data() + (ap + ACT0) / D;
        for (int x = 0; x < CW; x++) {
            const float* w = T.dn_w[x];
            const uint8_t* p = s + (size_t)T.dn_start[x] * 3;
            float R = 0, G = 0, B = 0;
            for (int k = 0; k < T.dn_n[x]; k++) {
                R += w[k] * p[k * 3];
                G += w[k] * p[k * 3 + 1];
                B += w[k] * p[k * 3 + 2];
            }
            R *= 1.0f / 255.0f;
            G *= 1.0f / 255.0f;
            B *= 1.0f / 255.0f;
            float Yc = .299f * R + .587f * G + .114f * B;
            co[x] = cf(92.5f * .492f * (B - Yc), 92.5f * .877f * (R - Yc));
        }
    }
    if (g_mv) {
        float A = (float)mv_level(j / FR);
        for (int n = 10; n < 18; n++) {
            int p = f * HALF + n * LINE;
            for (int i = 0; i < 5; i++) {
                int q = p + 170 + i * 130;
                for (int t = q; t < q + 33; t++) ch->y[t] = -40.0f;
                for (int t = q + 33; t < q + 71; t++) ch->y[t] = A;
            }
        }
        for (int n = 255; n < 260; n++) {
            int p = f * HALF + n * LINE + 67;
            for (int t = p; t < p + 45 && t < SPF; t++) ch->y[t] = A * 0.6f;
        }
        int nb = (int)L.burst.size() / 6;
        for (int b = 0; b < nb; b++) {
            int ln = b + 9;
            if (ln >= 30 && ((ln + 10 * f) % 21) < 4)
                for (int i = 0; i < 6; i++) ch->c[L.burst[b * 6 + i]] = cf(20.0f, 0.0f);
        }
    }
    return ch;
}

struct OldTape {
    static constexpr int CW = 76, CH = 120, N = 256;
    struct Snap {
        int64_t fr;
        int8_t uv[CH][CW][2];
    };

    void put(const std::vector<cf>& c, int64_t j) {
        if (j & 1) return;
        auto s = std::make_shared<Snap>();
        s->fr = j >> 1;
        const cf* p = c.data() + (20 * LINE + ACT0) / D;
        for (int r = 0; r < CH; r++)
            for (int x = 0; x < CW; x++) {
                const cf *a = p + 2 * r * LD + 2 * x, *b = a + LD;
                cf v = 0.5f * (a[0] + a[1] + b[0] + b[1]);
                s->uv[r][x][0] = (int8_t)std::lround(std::min(127.0f, std::max(-127.0f, v.real())));
                s->uv[r][x][1] = (int8_t)std::lround(std::min(127.0f, std::max(-127.0f, v.imag())));
            }
        std::lock_guard<std::mutex> lk(mu_);
        ring_[((s->fr % N) + N) % N] = s;
    }

    void put_rgb(const std::vector<uint8_t>& f, int64_t j) {
        if (j & 1) return;
        auto s = std::make_shared<Snap>();
        s->fr = j >> 1;
        const float ku = 2 * 92.5f * 0.492f / 255, kv = 2 * 92.5f * 0.877f / 255;
        for (int r = 0; r < CH; r++)
            for (int x = 0; x < CW; x++) {
                const int px = std::min(W - 8, (ACT0 + 2 * D * x - CAP0) * W / CAPW);
                float c[3] = {0, 0, 0};
                for (int a = 0; a < 4; a++) {
                    const uint8_t* q = f.data() + ((size_t)(4 * r + a) * W + px) * 3;
                    for (int b = 0; b < 24; b++) c[b % 3] += q[b];
                }
                const float R = c[0] / 32, G = c[1] / 32, B = c[2] / 32, Y = 0.299f * R + 0.587f * G + 0.114f * B;
                s->uv[r][x][0] = (int8_t)std::lround(std::min(127.0f, std::max(-127.0f, ku * (B - Y))));
                s->uv[r][x][1] = (int8_t)std::lround(std::min(127.0f, std::max(-127.0f, kv * (R - Y))));
            }
        std::lock_guard<std::mutex> lk(mu_);
        ring_[((s->fr % N) + N) % N] = s;
    }

    std::shared_ptr<const Snap> get(int64_t j) {
        int64_t fr = j >> 1;
        std::lock_guard<std::mutex> lk(mu_);
        auto& s = ring_[((fr % N) + N) % N];
        return s && s->fr == fr ? s : nullptr;
    }

    static void line(const Snap& s, int ln, bool flip, float col, cf* o) {
        static const float BW[10] = {0.022f, 0.25f, 0.75f, 0.978f, 1, 1, 0.978f, 0.75f, 0.25f, 0.022f};
        std::fill(o, o + LD + 2, cf(0, 0));
        if (ln < 0 || ln >= 9)
            for (int i = 0; i < 10; i++) o[14 + i] = cf(-20.0f * BW[i], 0);
        int row = ln < 0 ? ln + 242 : ln - 20;
        if (row < 0 || row >= 240 || col <= 0) return;
        float rv = std::min(CH - 1.001f, std::max(0.0f, (row - 0.5f) * 0.5f));
        int r0 = (int)rv;
        float f = rv - r0, g0 = 0.5f * col * (1 - f), g1 = 0.5f * col * f;
        cf q[CW + 1];
        for (int x = 0; x < CW; x++) {
            int sx = flip ? CW - 1 - x : x;
            const int8_t *a = s.uv[r0][sx], *b = s.uv[r0 + 1][sx];
            q[x] = cf(a[0] * g0 + b[0] * g1, a[1] * g0 + b[1] * g1);
        }
        q[CW] = q[CW - 1];
        cf* v = o + ACT0 / D;
        for (int x = 0; x < CW; x++) {
            v[2 * x] += x ? 0.25f * q[x - 1] + 0.75f * q[x] : q[0];
            if (ACT0 / D + 2 * x + 1 < LD) v[2 * x + 1] += 0.75f * q[x] + 0.25f * q[x + 1];
        }
    }

private:
    std::mutex mu_;
    std::shared_ptr<const Snap> ring_[N];
};

struct Event {
    std::string kind;
    int64_t k0;
    int64_t sd;
    double L = 1, sc = 0, drift = 0, w = 0, wp[3] = {0, 0, 0}, bend = 0, res = 0, rd = 1, fl = 0, fd = 1, ca = 0, cd = 1, specks = 0;
    double ss = 0, amp = 0, fin = 1, fout = 1, wan = 0, rate = 0, peak = 0, tilt = 0;
    int64_t from = INT64_MIN;
};

struct Drop {
    double p, ln, dp;
};

struct Track {
    std::vector<cf> fm;
    std::vector<cf> cu;
};

class Tape {
public:
    Tape(std::shared_ptr<Stream> stream, Params* P, uint64_t seed, int gen)
        : stream_(std::move(stream)), P(P), seed(seed), gen(gen),
          track([this](int64_t k) { return record(k); }, 16) {}

    bool last = true;

    std::shared_ptr<const Track> record(int64_t k) {
        PROF(1, "record");
        int64_t a = k * SPF - HSW - MARG;
        Scratch& SC = scratch(gen);
        auto& y = SC.sy;
        auto& c = SC.sc;
        stream_->get(a, a + SPF + 2 * MARG, y, c);
        int M = (int)y.size();
        if (g_mv && gen == 1) {
            int nk = (M + 4096) / 4096 + 1;
            std::vector<double> g0(nk);
            for (int q = 0; q < nk; q++) {
                double tq = (double)(a + (int64_t)q * 4096) / (SPF * FR);
                g0[q] = 1.0 / (1.0 + std::max(mv_level(tq - 0.3) - 12.0, 0.0) / 70.0);
            }
            std::vector<float> gv(M);
            for (int i = 0; i < M; i++) {
                double p = i / 4096.0;
                int q = std::min((int)p, nk - 2);
                double fq = p - q;
                double g = g0[q] * (1 - fq) + g0[q + 1] * fq;
                int64_t m = ((a + i - 18 * LINE) % SPF + SPF) % SPF;
                g = g + (1 - g) * 0.15 * (1 - std::exp(-(double)m / (SPF / 3.0)));
                gv[i] = (float)g;
                y[i] *= gv[i];
            }
            for (size_t i = 0; i < c.size(); i++) c[i] *= gv[std::min((int)(i * D), M - 1)];
        }
        NonLinEmph::emphasize(y.data(), M, (float)P->nlemph);
        auto& yr = SC.yr;
        yr.resize(M);
        fft_filter(y.data(), M, yr.data(), 0, *P, SC);
        auto tr = std::make_shared<Track>();
        tr->fm.resize(M);
        const double k1 = 1e6 / 140.0 * TWO_PI / FS, k2 = (3.4e6 - FC + 40e6 / 140.0) * TWO_PI / FS;
        PROF(2, "rec_fm_loop");
        double phi = 0;
        const float wc = (float)P->white_clip, k1f = (float)k1, k2f = (float)k2;
        const float PI_F = 3.14159265358979f, HPI_F = 1.57079632679490f;
        float* fmo = reinterpret_cast<float*>(tr->fm.data());
        constexpr int FB = 1024;
        float ph[FB];
        for (int b0 = 0; b0 < M; b0 += FB) {
            int bn = std::min(FB, M - b0);
            const float* ys = yr.data() + b0;
            for (int i = 0; i < bn; i++) {
                float v = ys[i] < -60.0f ? -60.0f : (ys[i] > wc ? wc : ys[i]);
                phi += (double)(v * k1f + k2f);
                if (phi >= TWO_PI) phi -= TWO_PI;
                else if (phi < 0) phi += TWO_PI;
                ph[i] = (float)(phi - M_PI);
            }
            float* o = fmo + (size_t)b0 * 2;
            for (int i = 0; i < bn; i++) {
                float y = ph[i];
                float ay = y < 0 ? -y : y;
                bool fold = ay > HPI_F;
                float yf = fold ? (y < 0 ? -PI_F - y : PI_F - y) : y;
                float y2 = yf * yf;
                float sn = yf * (1 + y2 * (-1.0f / 6 + y2 * (1.0f / 120 + y2 * (-1.0f / 5040 + y2 * (1.0f / 362880 + y2 * (-1.0f / 39916800))))));
                float cs = 1 + y2 * (-0.5f + y2 * (1.0f / 24 + y2 * (-1.0f / 720 + y2 * (1.0f / 40320 + y2 * (-1.0f / 3628800 + y2 * (1.0f / 479001600))))));
                o[2 * i] = fold ? cs : -cs;
                o[2 * i + 1] = -sn;
            }
        }
        auto& cu = tr->cu;
        cu.resize(c.size());
        gauss1d(c.data(), cu.data(), (int)c.size(), 0.8);
        for (auto& v : cu) {
            float mag = std::abs(v);
            v *= 60.0f * fast_tanh(mag / 60.0f) / std::max(mag, 1e-6f);
        }
        return tr;
    }

    void add_event(const std::string& kind, int64_t k0, Rng& rng, bool peak = false) {
        Event e;
        e.kind = kind;
        e.k0 = k0;
        e.sd = rng.integers(1LL << 30);
        if (kind == "smear") {
            e.w = rng.uniform(6, 10);
            e.drift = 1.05 + (11 + e.w + 2) / 262.5;
            e.L = e.drift / (33350.0 / speed_geom(*P).sf / 1000.0 / FR / 97.0);
            e.sc = -0.03;
            for (auto& v : e.wp) v = rng.uniform(0, TWO_PI);
            e.bend = rng.uniform(10, 26);
            e.res = rng.uniform(0.02, 0.07);
            e.rd = rng.uniform(30, 70);
            e.fl = rng.uniform(0.1, 0.3);
            e.fd = rng.uniform(40, 90);
            e.ca = rng.uniform(0.5, 0.9);
            e.cd = rng.uniform(70, 150);
            e.specks = rng.uniform(3, 9);
        } else if (kind == "crease") {
            bool edge = rng.uniform() < 0.7;
            e.sc = edge ? (rng.uniform() < 0.5 ? rng.uniform(0.04, 0.2) : rng.uniform(0.8, 0.95)) : rng.uniform(0.2, 0.8);
            e.L = rng.uniform(150, 420);
            e.ss = rng.uniform(0.004, 0.012);
            e.amp = rng.uniform(0.5, 1.0);
            e.fin = rng.uniform(0.12, 0.3);
            e.fout = rng.uniform(0.15, 0.35);
            e.wan = rng.uniform(0.004, 0.015);
            e.fl = rng.uniform(0.15, 0.45);
        } else if (kind == "dropouts") {
            e.L = rng.uniform(40, 130);
            e.rate = rng.uniform(4, 20);
        } else if (kind == "mistrack") {
            e.L = rng.uniform(70, 200);
            e.peak = rng.sign() * rng.uniform(0.65, 1.0);
            e.tilt = rng.sign() * rng.uniform(0.4, 1.1);
            if (peak) {
                e.from = k0;
                e.k0 = k0 - (int64_t)(0.3 * e.L);
            }
        } else {
            return;
        }
        std::lock_guard<std::mutex> lk(emu);
        events.push_back(e);
        if (events.size() > 200) events.erase(events.begin());
    }

    void effects(int64_t k, const double* sg0, double* e, double* sp, double* dtau, std::vector<Drop>& drops, double* dphi,
                 double* nz, double* xc) {
        double sgv[NL];
        for (int q = 0; q < NL; q++) sgv[q] = sg0[q] + ((int64_t)q * LINE < HSW ? 1.0 : 0.0);
        const double* sg = sgv;
        std::vector<Event> evs;
        {
            std::lock_guard<std::mutex> lk(emu);
            evs = events;
        }
        const int nl = NL;
        const double pcs[5][6] = {{P->pc1, P->pc1_y, P->pc1_size, P->pc1_white, P->pc1_snow, P->pc1_speed},
                                  {P->pc2, P->pc2_y, P->pc2_size, P->pc2_white, P->pc2_snow, P->pc2_speed},
                                  {P->pc3, P->pc3_y, P->pc3_size, P->pc3_white, P->pc3_snow, P->pc3_speed},
                                  {P->pc4, P->pc4_y, P->pc4_size, P->pc4_white, P->pc4_snow, P->pc4_speed},
                                  {P->pc5, P->pc5_y, P->pc5_size, P->pc5_white, P->pc5_snow, P->pc5_speed}};
        for (int c = 0; c < 5 && last; c++) {
            double amp = pcs[c][0];
            if (amp <= 0) continue;
            Rng r({(int64_t)seed, gen, 9100 + c, k & 0x7fffffff});
            double ph = 1.7 + 2.3 * c;
            double fl = 1 - 0.25 * (0.5 + 0.5 * std::sin(k * 0.37 + ph)) * (0.5 + 0.5 * std::sin(k * 0.13 + 2 * ph));
            double spd = std::max(0.0, pcs[c][5]);
            double sc = 0.02 + 0.96 * clampd(pcs[c][1], 0, 1) + 0.004 * std::sin(k * 0.045 + ph) + 0.0015 * r.normal();
            if (spd > 0) {
                sc += spd * (double)k / FR;
                sc -= std::floor(sc);
            }
            double ss = 0.008 * std::max(0.05, pcs[c][2]);
            double cw = clampd(pcs[c][3], 0, 1), sn = std::max(0.0, pcs[c][4]);
            double jt = r.normal(0, 0.8);
            for (int q = 0; q < nl; q++) {
                double dq = sg[q] - sc;
                if (spd > 0) dq -= std::floor(dq + 0.5);
                double t = dq / ss;
                if (t > 7 || t < -7) continue;
                double g = std::exp(-0.5 * t * t);
                sp[q] += amp * fl * g * cw;
                double t2 = t / 1.8;
                xc[q] += 5.0 * amp * fl * std::exp(-0.5 * t2 * t2) * (1 - cw);
                dtau[q] += 5.0 * (1 - cw) * amp * g * r.normal();
                if (sn > 0) {
                    double t3 = t / 1.6;
                    nz[q] += 0.6 * sn * fl * std::exp(-0.5 * t3 * t3) * (0.8 + 0.4 * r.uniform());
                }
                e[q] += 0.15 * amp * g;
                dtau[q] += amp * g * jt;
            }
        }
        for (const Event& ev : evs) {
            double u = (double)(k - ev.k0) / ev.L;
            double ulim = 1.0;
            if (ev.kind == "smear") {
                const double ln = 1.0 / 262.5, sz = std::max(0.05, P->sm_size), ns = clampd(P->sm_snow, 0, 1);
                double band = (P->doc_max + ev.w * sz + 1) * ln;
                double tail = 3.0 * (0.45 * band + 7.0 * ns * sz * ln) + 4.0 * ln;
                ulim = std::max(1.0, (1.03 + band + tail - ev.sc) / ev.drift);
            }
            if (u < 0 || u > ulim || k < ev.from) continue;
            Rng r({ev.sd, k & 0x7fffffff});
            if (ev.kind == "smear") {
                double env = 1.0, ln = 1.0 / 262.5;
                double stick = 1.2 * std::sin(TWO_PI * 3.1 * u + ev.wp[0]) + 0.6 * std::sin(TWO_PI * 7.3 * u + ev.wp[1]);
                double bot = ev.sc + ev.drift * u + (stick + r.normal(0, 0.15)) * ln;
                double wide = 0.55 + 0.45 * (0.5 + 0.5 * std::sin(TWO_PI * 1.3 * u + ev.wp[2]));
                double ns = clampd(P->sm_snow, 0, 1), sz = std::max(0.05, P->sm_size);
                double top = bot - (P->doc_max + ev.w * wide * sz + 1) * ln;
                double sig = 0.45 * (bot - top) + 7.0 * ns * sz * ln;
                double smt = P->sm_trail;
                double sw = clampd(P->sm_white, 0, 2), dry = 1 - 0.93 * ns;
                double hold = std::max(0.0, 1 - sw);
                double lift = sw < 1 ? dry * (0.65 * std::pow(sw, 0.45) + 1.85 * std::pow(sw, 8.0)) : 2.5 * (dry + (sw - 1) * (1 - dry));
                for (int q = 0; q < nl; q++) {
                    double in = smoothstep((sg[q] - top) / (1.2 * ln)) * (1 - smoothstep((sg[q] - bot) / ln));
                    if (hold <= 0) {
                        sp[q] += lift * in;
                    } else {
                        sp[q] += lift * in * std::max(0.0, 1 + 0.45 * hold * r.normal());
                        xc[q] += 5.0 * hold * dry * in;
                        dtau[q] += 5.0 * hold * in * r.normal();
                    }
                    if (ns > 0) {
                        double t = (sg[q] - 0.5 * (top + bot)) / sig;
                        nz[q] += 0.7 * ns * std::exp(-0.5 * t * t) * (0.85 + 0.3 * r.uniform());
                    }
                }
                static const double pat4[4] = {1.0, 1.0, -1.0, -1.0};
                for (int q = 0; q < nl; q++) {
                    double d = (sg[q] - bot) / ln;
                    double below = env * (d > 0 ? 1.0 : 0.0), dd = std::max(d, 0.0);
                    sp[q] += ev.res * smt * below * std::exp(-dd / ev.rd);
                    dtau[q] -= ev.bend * P->sm_bend * below * std::exp(-dd / 140.0);
                }
                for (int q = 0; q < nl; q++) {
                    double d = (sg[q] - bot) / ln, below = d > 0 ? 1.0 : 0.0, dd = std::max(d, 0.0);
                    dtau[q] += ev.fl * smt * below * std::exp(-dd / ev.fd) * r.normal();
                }
                for (int q = 0; q < nl; q++) {
                    double d = (sg[q] - bot) / ln, below = d > 0 ? 1.0 : 0.0, dd = std::max(d, 0.0);
                    double pat = pat4[(q + ev.sd) & 3];
                    dphi[q] += ev.ca * below * std::exp(-dd / ev.cd) * (pat + 0.3 * r.normal());
                }
                int64_t ns_ = r.poisson(ev.specks * env * smt);
                for (int64_t i = 0; i < ns_; i++) {
                    double q = bot + (1 + r.exponential(45)) * ln;
                    if (q < 1) drops.push_back({q * SPF + r.uniform(0, LINE), r.uniform(16, 60), r.uniform(0.9, 1.0)});
                }
            } else if (ev.kind == "crease") {
                double env = smoothstep(u / ev.fin) * smoothstep((1 - u) / ev.fout);
                double ph = (double)(ev.sd % 97);
                double fl = 1 - ev.fl * (0.5 + 0.5 * std::sin(k * 0.37 + ph)) * (0.5 + 0.5 * std::sin(k * 0.13 + 2 * ph));
                double sc = ev.sc + ev.wan * std::sin(k * 0.045 + ph) + 0.002 * r.normal();
                double ss = ev.ss * (0.6 + 0.4 * env) * std::max(0.05, P->cr_size);
                double cw = clampd(P->cr_white, 0, 1);
                double jt = r.normal(0, 0.8);
                for (int q = 0; q < nl; q++) {
                    double t = (sg[q] - sc) / ss;
                    double g = std::exp(-0.5 * t * t);
                    sp[q] += ev.amp * env * fl * g * cw;
                    double t2 = (sg[q] - sc) / (1.8 * ss);
                    xc[q] += 5.0 * ev.amp * env * fl * std::exp(-0.5 * t2 * t2) * (1 - cw);
                    dtau[q] += 5.0 * (1 - cw) * ev.amp * env * g * r.normal();
                    if (P->cr_snow > 0) {
                        double t3 = (sg[q] - sc) / (1.6 * ss);
                        nz[q] += 0.6 * P->cr_snow * env * fl * std::exp(-0.5 * t3 * t3) * (0.8 + 0.4 * r.uniform());
                    }
                    e[q] += 0.15 * env * g;
                    dtau[q] += env * g * jt;
                }
            } else if (ev.kind == "dropouts") {
                double env = std::sin(M_PI * u);
                int64_t nd = r.poisson(ev.rate * env);
                for (int64_t i = 0; i < nd; i++) drops.push_back({r.uniform(0, SPF), r.exponential(250) + 30, r.uniform(0.6, 1.0)});
            } else if (ev.kind == "mistrack") {
                double env = smoothstep(u / 0.3) * smoothstep((1 - u) / 0.3);
                double jn = r.normal();
                for (int q = 0; q < nl; q++) e[q] += env * ev.peak * (1 + ev.tilt * (sg[q] - 0.5)) + env * 0.05 * jn;
            }
        }
    }

    std::shared_ptr<Stream> stream_;
    Params* P;
    uint64_t seed;
    int gen;
    Memo<Track> track;
    std::mutex emu;
    std::vector<Event> events;
};

class Deck {
public:
    std::mutex svmu;
    std::map<int64_t, double> sv_corr;
    double sv_last = 0;

    void servo_set(int64_t k, double v) {
        std::lock_guard<std::mutex> lk(svmu);
        sv_corr[k] = v;
        sv_last = v;
        while (!sv_corr.empty() && sv_corr.begin()->first < k - 64) sv_corr.erase(sv_corr.begin());
    }

    double servo_corr(int64_t k) {
        std::lock_guard<std::mutex> lk(svmu);
        auto it = sv_corr.find(k);
        return it != sv_corr.end() ? it->second : sv_last;
    }

    struct Over {
        int64_t k0 = -1, lag = 0, sd = 0;
        std::shared_ptr<std::atomic<int64_t>> end;
        double dir = 1, mid = 1, kick = 0, v0 = 0, hue = 0, hd = 0, sk = 1, cv = 0, ph[6] = {0};
    };

    static Over make_over(int64_t sd, int64_t k0) {
        static const bool fixed = getenv("VCR_SYNC") != nullptr;
        Rng r({sd, 79, fixed ? 0 : (int64_t)std::chrono::system_clock::now().time_since_epoch().count()});
        Over o;
        o.k0 = k0;
        o.lag = 300 + 2 * r.integers(70);
        o.sd = r.integers(1LL << 30);
        o.dir = r.sign();
        o.mid = r.uniform(0.7, 1.3);
        o.kick = r.sign() * r.uniform(150, 350);
        o.v0 = -(o.dir > 0 ? r.uniform(0.55, 0.85) : r.uniform(0.1, 0.4));
        o.hue = 0.5 * M_PI * r.integers(4);
        o.hd = r.uniform(-1.1, 1.1);
        o.sk = r.sign() * r.uniform(0.7, 1.3);
        o.cv = r.uniform(-0.5, 0.5);
        for (auto& p : o.ph) p = r.uniform(0, TWO_PI);
        return o;
    }

    std::mutex spmu;
    int64_t br_k0 = -1;
    bool br_cut = false;
    Over over;
    std::shared_ptr<OldTape> old, below;

    void splice(int64_t kstart, Rng& r, bool cut, std::shared_ptr<std::atomic<int64_t>> end = nullptr) {
        Over o = make_over(r.integers(1LL << 30), kstart);
        o.end = end;
        std::lock_guard<std::mutex> lk(spmu);
        br_k0 = kstart;
        br_cut = cut;
        if (!cut) over = o;
    }

    bool erased(int64_t k, const Params& Pp, const SpeedGeom& g, double* keep) {
        int64_t end;
        {
            std::lock_guard<std::mutex> lk(spmu);
            if (!over.end) return false;
            end = over.end->load();
        }
        if (k < end) return false;
        const double x = 33.35 / g.sf * (double)(k - end) / FR - Pp.ov_dist;
        if (x > 96.3 * 1.02) return false;
        for (int q = 0; q < NL; q++) keep[q] = smoothstep((x / 96.3 - (q + 0.5) * LINE / SPF) / 0.012 + 0.5);
        return true;
    }

    bool leftover(int64_t k, const Params& Pp, const SpeedGeom& g, int lo5, int nd, std::vector<cf>& out) {
        if (Pp.ov_left <= 0 || !old) return false;
        Over o;
        {
            std::lock_guard<std::mutex> lk(spmu);
            o = over;
        }
        if (o.k0 < 0 || k < o.k0) return false;
        if (o.end && k >= o.end->load()) return false;
        constexpr double ERASE_V = 33.35, TRACK = 96.3, CYC = LINE / 40.0, SOFT = 0.012;
        const double n0 = (double)(k - o.k0);
        auto wiped = [&](double h) { return (ERASE_V / g.sf * (n0 + h) / FR - Pp.ov_dist) / TRACK; };
        if (wiped(1.0) > 1.0 + SOFT) return false;
        PROF(23, "leftover");
        auto snap = o.end ? below->get(k) : old->get(k - o.lag);
        const bool flip = !snap;
        if (!snap && !o.end) snap = old->get(k);
        if (!snap) return false;
        static const cf RT[4] = {cf(1, 0), cf(0, 1), cf(-1, 0), cf(0, -1)};
        const float DEEP = 0.26f;
        const int64_t kn = (int64_t)std::floor(0.5 * (n0 - 0.02)) - 1;
        double drum[6];
        for (int i = 0; i < 6; i++) {
            Rng r({(int64_t)seed, gen, 4417, o.sd, kn + i});
            double a = r.normal();
            drum[i] = 11.5 * Pp.ov_wow * a * std::exp(0.35 * r.normal());
        }
        const double BIN = 1.5, SETTLE = 0.075;
        const int64_t bn = (int64_t)std::floor((n0 - 0.02) / FR / BIN) - 2;
        double at[5], to[5];
        for (int i = 0; i < 5; i++) {
            Rng r({(int64_t)seed, gen, 4418, o.sd, bn + i});
            at[i] = BIN * (double)(bn + i) + BIN * r.uniform(0.1, 0.6);
            to[i] = bn + i < 0 ? 0.0 : 170.0 * r.uniform(-1, 1);
        }
        auto slip = [&](double t) {
            double x = to[0];
            for (int i = 1; i < 5; i++) {
                double a = (t - at[i]) / SETTLE;
                if (a > 0) x += (to[i] - to[i - 1]) * (1 - (1 + a) * std::exp(-a));
            }
            double c = std::max(0.0, t), w = TWO_PI * 3.54 / g.sf;
            x += o.kick * std::exp(-c / 0.22) * std::cos(TWO_PI * 1.6 * c + o.ph[0]);
            x += 6.0 * std::sin(TWO_PI * 1.55 * t + o.ph[1]) + 3.0 * std::sin(w * t + o.ph[2]);
            return Pp.ov_wow * x;
        };
        auto wobble = [&](double x) {
            int i = std::min(4, std::max(1, (int)std::floor(x) - (int)kn));
            double t = x - (double)(kn + i), a = drum[i - 1], b = drum[i], c = drum[i + 1], d = drum[std::min(5, i + 2)];
            return b + 0.5 * t * (c - a + t * (2 * a - 5 * b + 4 * c - d + t * (3 * (b - c) + d - a)));
        };
        const int f = (int)(k & 1), sg = f ? 1 : -1;
        const int64_t p0 = (1 - f) * HALF;
        const double aH = 1.5 / g.sf, dl = 0.01 * Pp.ov_slip;
        const double span = (std::max(0.0, Pp.ov_dist) + TRACK) * g.sf / ERASE_V * FR, u0 = -o.dir * o.mid * std::min(0.6, 0.5 * dl * span);
        out.assign(nd, cf(0, 0));
        cf ob[LD + 2];
        int64_t have = INT64_MIN;
        for (int q = -2; q <= NL; q++) {
            const double h = (q + 0.5) * LINE / SPF, n = n0 + h, t = n / FR;
            const double u = u0 + o.dir * dl * n + slip(t) / (aH * LINE);
            const double ub = u - 2 * std::floor(0.5 * (u + 1)), s = h - 0.5;
            const double gain = Pp.ov_left * (1 - std::fabs(ub)) * smoothstep((h - wiped(h)) / SOFT + 0.5);
            if (gain < 1e-4) continue;
            const double st = o.sk * s * (1 + 0.35 * std::sin(TWO_PI * 0.31 * t + o.ph[3])) + 0.5 * o.cv * (4 * s * s - 1.0 / 3) +
                              0.06 * std::sin(TWO_PI * (1.7 * h + 0.23 * t) + o.ph[4]) + 0.035 * std::sin(TWO_PI * (3.9 * h - 0.4 * t) + o.ph[5]);
            const double el = LINE * (o.v0 + aH * (ub - u0)) + Pp.ov_turn * CYC * st + sg * o.hd + wobble(0.5 * n);
            const double th = o.hue - TWO_PI * el / CYC;
            const cf z((float)(gain * std::cos(th)), (float)(gain * std::sin(th)));
            int64_t pn = (int64_t)q * LINE - p0, ln = fdiv(pn, LINE);
            pn -= ln * LINE;
            double po = q * (double)LINE - p0 + el;
            int64_t lo = (int64_t)std::floor(po / LINE);
            po -= (double)lo * LINE;
            int m = std::min(LD - 1, (int)(po / D));
            const cf fr((float)(po / D - m), DEEP);
            int a = (q * LINE + MARG) / D - lo5;
            const int b = a + LD;
            int nn = (int)((LINE - pn + D - 1) / D);
            while (a < b) {
                int run = std::min(b - a, std::min(LD - m, nn));
                if (lo != have) {
                    OldTape::line(*snap, (int)lo - 6 - f, flip, (float)Pp.ov_col, ob);
                    have = lo;
                }
                const cf zr = z * RT[((sg * (lo - ln)) % 4 + 4) % 4];
                for (int i = std::max(a, 0); i < std::min(a + run, nd); i++) {
                    const cf* v = ob + m + (i - a);
                    out[i] = zr * (v[0] + (v[1] - v[0]) * fr);
                }
                a += run;
                m += run;
                nn -= run;
                if (m >= LD) {
                    m = 0;
                    lo++;
                }
                if (nn <= 0) {
                    nn = LD;
                    ln++;
                }
            }
        }
        return true;
    }

    Deck(std::shared_ptr<Tape> tape, Params* P, uint64_t seed, int gen) : tape(std::move(tape)), P(P), seed(seed), gen(gen) {
        Rng r0({(int64_t)seed, gen, 77});
        for (auto& v : ph) v = r0.uniform(0, TWO_PI);
        Rng r({(int64_t)seed, gen, 78});
        for (auto& v : jp) v = r.uniform(0, TWO_PI);
        hx = r.sign() * r.uniform(0.5, 1.0);
        hc = (int)r.integers(2);
        cp[0] = r.uniform(0, TWO_PI);
        cp[1] = r.uniform(0, TWO_PI);
        for (int q = 0; q < NL; q++) {
            lp[q] = (double)q * LINE;
            sg[q] = lp[q] / SPF;
        }
    }

    double sw(int64_t b) {
        Rng r({(int64_t)seed, gen, 91, b & 0x7fffffff});
        return (6.5 - P->hs_pos) * LINE + 10.0 * std::sin(0.37 * b + ph[3]) + r.normal(0, 6.0);
    }

    struct Defect {
        double p, ln, dp;
        int64_t span;
        double dx;
    };
    std::vector<Defect> defects(int64_t kk) {
        Rng r({(int64_t)seed, gen, 555, kk & 0x7fffffff});
        std::vector<Defect> out;
        int64_t n = r.poisson(P->drop_rate * (1.0 + 0.5 * (speed_geom(*P).sf - 1.0)));
        for (int64_t i = 0; i < n; i++) {
            Defect d;
            d.p = r.uniform(0, SPF);
            d.ln = r.uniform(P->drop_len_lo, P->drop_len_hi) * r.lognormal(0, 0.5);
            d.dp = r.uniform(0.5, 1.0);
            d.span = r.geometric(0.55);
            d.dx = r.normal(0, 20);
            out.push_back(d);
        }
        return out;
    }

    template <class T>
    static void doc(T* Y, int n, const std::vector<uint8_t>& m, int L, int hold, double toward, Rng* wob) {
        PROF(8, "doc");
        std::vector<int> cnt(L, 0);
        int64_t last = -10;
        int nrow = (n + L - 1) / L;
        static const int choices[9] = {-2, -1, -1, 0, 0, 0, 1, 1, 2};
        std::vector<T> pv, pb;
        for (int r = 0; r < nrow; r++) {
            int a = r * L, b = std::min(n, a + L);
            bool any = false;
            for (int i = a; i < b; i++)
                if (m[i]) {
                    any = true;
                    break;
                }
            if (!any) continue;
            if (a < L) continue;
            int len = b - a;
            if (r != last + 1) std::fill(cnt.begin(), cnt.end(), 0);
            for (int i = 0; i < len; i++) cnt[i] = (cnt[i] + 1) * (m[a + i] ? 1 : 0);
            if (len < L) std::fill(cnt.begin() + len, cnt.end(), 0);
            int sh = wob ? choices[wob->integers(9)] : 0;
            if (a - L + sh < 0 || b - L + sh > n) sh = 0;
            pv.assign(Y + a - L + sh, Y + b - L + sh);
            pb = pv;
            for (int i = 1; i + 1 < len; i++) pb[i] = 0.1f * pv[i - 1] + 0.8f * pv[i] + 0.1f * pv[i + 1];
            for (int i = 0; i < len; i++) {
                if (!(m[a + i] && cnt[i] <= hold)) continue;
                Y[a + i] = adjust(pb[i], toward);
            }
            last = r;
        }
    }
    static float adjust(float v, double toward) {
        if (toward != 0.0) return v < -10 ? v : (float)(0.985 * v + 0.015 * toward);
        return 0.86f * v;
    }
    static cf adjust(cf v, double) { return 0.86f * v; }

    std::shared_ptr<const Chunk> play(int64_t k) {
        PROF(4, "play");
        const SpeedGeom sgm = speed_geom(*P);
        Params Pp = *P;
        if (sgm.sf > 1 || sgm.overhang > 0 || sgm.noise > 1.001) {
            Pp.head_noise *= sgm.noise;
            Pp.chroma_noise *= sgm.cnoise;
            Pp.adj *= 1.0 + 2.0 * sgm.overhang;
            Pp.adj_c = std::min(1.0, Pp.adj_c * (1.0 + sgm.overhang));
            Pp.az *= 1.0 + 0.5 * sgm.overhang;
            Pp.jitter *= 1.0 + 0.15 * (sgm.sf - 1.0);
            Pp.hue_jit *= 1.0 + 0.25 * (sgm.sf - 1.0);
        }
        Rng rng({(int64_t)seed, gen, 31337, k & 0x7fffffff});
        const int nl = NL;
        double ts = k / (2 * FPS);
        double e[NL], sp[NL] = {0}, dtau[NL] = {0}, dphi[NL] = {0}, nz[NL] = {0}, xc[NL] = {0};
        double wander = Pp.track_wander * (std::sin(TWO_PI * 0.21 * ts + ph[0]) + 0.5 * std::sin(TWO_PI * 0.73 * ts + ph[1]));
        double en = rng.normal(0, 0.012);
        double atk = servo_corr(k);
        for (int q = 0; q < nl; q++) e[q] = Pp.track + manual + Pp.track_curve * (sg[q] - 0.5) + wander + en - atk;
        std::vector<Drop> drops;
        tape->effects(k, sg, e, sp, dtau, drops, dphi, nz, xc);
        int64_t spK0;
        bool spCut;
        {
            std::lock_guard<std::mutex> lk(spmu);
            spK0 = br_k0;
            spCut = br_cut;
        }
        const int64_t spAge = spK0 >= 0 ? k - spK0 : -1;
        {
            static const double cutI[6] = {0.2, 0.2, 0.4, 0.4, 0.15, 0.15};
            static const double resI[2] = {0.3, 0.15};
            double si = 0;
            if (spAge >= 0) si = spCut ? (spAge < 6 ? cutI[spAge] : 0.0) : (spAge < 2 ? resI[spAge] : 0.0);
            if (si > 0) {
                Rng rb({(int64_t)seed, gen, 4413, k & 0x7fffffff});
                const int step = 5, ng = nl / step + 3;
                double g1[NL / 5 + 3], g2[NL / 5 + 3], g3[NL / 5 + 3];
                for (int i = 0; i < ng; i++) {
                    g1[i] = rb.normal();
                    g2[i] = rb.normal();
                    g3[i] = rb.normal();
                }
                for (int q = 0; q < nl; q++) {
                    int i0 = q / step;
                    double f = (q - i0 * step) / (double)step;
                    double u1 = g1[i0] * (1 - f) + g1[i0 + 1] * f, u2 = g2[i0] * (1 - f) + g2[i0 + 1] * f;
                    double u3 = g3[i0] * (1 - f) + g3[i0 + 1] * f;
                    nz[q] += si * (0.03 + 0.3 * std::max(0.0, u1 - 0.3));
                    sp[q] += si * 0.3 * std::max(0.0, u2);
                    dtau[q] += si * si * 90.0 * u3;
                }
            }
        }
        for (int j = 0; j < 4; j++)
            for (auto& d : defects(k - j))
                if (d.span > j) drops.push_back({d.p - j * (1.5 * LINE + d.dx), d.ln * (1 - 0.22 * j), d.dp * (1 - 0.12 * j)});
        double sw0 = sw(k), sw1 = SPF + sw(k + 1);

        double drive[NL];
        for (int q = 0; q < nl; q++) drive[q] = rng.normal();
        for (int q = 0; q < nl; q++)
            if (rng.uniform() < 0.012) drive[q] *= rng.uniform(2.5, 5.0);
        double breathe = 1.0 + 0.22 * std::sin(TWO_PI * 0.19 * ts + jp[0]) + 0.13 * std::sin(TWO_PI * 0.83 * ts + jp[1]);
        double tau[NL], jit = 0;
        double tb = 1.0 - clampd(Pp.tbc, 0, 1);
        const double lim = MARG - 3 * LINE;
        for (int q = 0; q < nl; q++) {
            double hl = std::max((lp[q] - sw0) / LINE, 0.0);
            double down = 1.0 + 0.2 * std::sin(TWO_PI * (0.7 * sg[q] + 0.11 * ts) + jp[2]);
            double settle = 1.0 + 0.9 * std::exp(-hl / 10.0);
            jit = drive[q] * (Pp.jitter * breathe) * down * settle + 0.75 * jit;
            double hd = (k & 1) ? 0.5 : -0.5;
            if (lp[q] < sw0 || lp[q] >= sw1) hd = -hd;
            double ph_ = std::fmod((lp[q] - sw0) / SPF, 1.0);
            if (ph_ < 0) ph_ += 1.0;
            tau[q] = clampd((jit + hd * 2.0 + Pp.hs_skew * (ph_ - 0.5) + dtau[q]) * tb, -lim, lim);
        }
        Scratch& SC = scratch(gen);
        auto& tf = SC.tf;
        tf.resize(SPF);
        for (int q = 0; q + 1 < nl; q++) {
            int i0 = q * LINE, i1 = std::min(SPF, (q + 1) * LINE);
            double a0 = tau[q], d0 = (tau[q + 1] - tau[q]) / LINE;
            for (int i = i0; i < i1; i++) tf[i] = a0 + d0 * (i - i0);
        }
        double xmin = 1e300, xmax = -1e300;
        for (int i = 0; i < SPF; i++) {
            double x = MARG + i + tf[i];
            xmin = std::min(xmin, x);
            xmax = std::max(xmax, x);
        }
        int lo = std::max(0, (int)std::floor(xmin) - 16);
        int hi = std::min(SPF + 2 * MARG, (int)std::ceil(xmax) + 16);
        lo -= lo % D;
        int n = hi - lo;

        PROF(18, "play_pre_track");
        auto tr = tape->track(k);
        double a_[NL], a2_[NL], b_[NL], spa[NL], emean = 0;
        double amax = 0, a2max = 0, bmax = 0;
        const double ohb = std::min(0.5, 0.45 * sgm.overhang);
        if (sgm.sf > 1)
            for (int q = 0; q < nl; q++) e[q] *= sgm.sf;
        double keep[NL];
        const bool gap = erased(k, Pp, sgm, keep);
        for (int q = 0; q < nl; q++) {
            double ae = std::fabs(e[q]);
            a_[q] = clampd(1.0 - ae, 0, 1);
            a2_[q] = clampd(ae - 1.0, 0, 1);
            b_[q] = std::max(ohb * a_[q], clampd(1.0 - std::fabs(ae - 1.0), 0, 1));
            if (gap) {
                a_[q] *= keep[q];
                a2_[q] *= keep[q];
                b_[q] *= keep[q];
            }
            spa[q] = std::exp(-4.0 * sp[q]);
            emean += e[q];
            amax = std::max(amax, a_[q]);
            a2max = std::max(a2max, a2_[q]);
            bmax = std::max(bmax, b_[q]);
        }
        int dirn = emean / nl > 0 ? 1 : -1;
        double blind[NL];
        {
            const double nr_ = std::max(0.02, Pp.rf);
            const double hn_ = 1.25 * Pp.head_noise * (nr_ < 1 ? std::pow(nr_, -2.0) : 1.0);
            for (int q = 0; q < nl; q++) {
                const double sig = (a_[q] + a2_[q]) * spa[q] * std::pow(nr_, 0.25), noi = hn_ + Pp.az * std::pow(b_[q], 1.5) * spa[q];
                blind[q] = noi * noi / (noi * noi + sig * sig + 1e-12);
            }
        }
        double aspa[NL], envsum = 0;
        for (int q = 0; q < nl; q++) {
            aspa[q] = a_[q] * spa[q];
            envsum += aspa[q];
        }

        PROF(5, "play_from_A");
        auto& A = SC.A;
        A.resize(n);
        interp_fill(aspa, (int64_t)lo - MARG, 1, n, A.data());
        double rfl = std::max(0.02, Pp.rf);
        if (rfl != 1.0) {
            float s = (float)std::pow(rfl, 0.25);
            for (auto& v : A) v *= s;
        }
        {
            int ng = n / 48 + 2;
            std::vector<double> g(ng), g2(ng);
            for (auto& v : g) v = rng.normal();
            for (int i = 0; i < ng; i++) g2[i] = 0.6 * g[i] + 0.4 * g[(i - 1 + ng) % ng];
            double rp = Pp.ripple;
            for (int s0 = 0; s0 < n; s0 += 48) {
                int kk = s0 / 48;
                double g0 = g2[std::min(kk, ng - 1)], g1 = kk + 1 < ng ? g2[kk + 1] : g2[ng - 1];
                float e0 = (float)std::exp(rp * g0), rr = (float)std::exp(rp * (g1 - g0) / 48.0);
                int m = std::min(48, n - s0);
                for (int t = 0; t < m; t++) {
                    A[s0 + t] *= e0;
                    e0 *= rr;
                }
            }
        }
        if (Pp.hmatch != 0) {
            float s = (float)(1.0 + Pp.hmatch * hx * ((k & 1) ? 1 : -1));
            for (auto& v : A) v *= s;
        }
        if (Pp.clog > 0 && (int)(k & 1) == hc) {
            double cg = std::min(1.0, Pp.clog);
            double slow = 0.6 + 0.25 * std::sin(TWO_PI * 0.17 * ts + cp[0]) + 0.15 * std::sin(TWO_PI * 0.61 * ts + cp[1]);
            int ng = n / 160 + 2;
            std::vector<double> g(ng), g2(ng);
            for (auto& v : g) v = rng.normal();
            for (int i = 0; i < ng; i++) g2[i] = 0.5 * g[i] + 0.5 * g[(i - 1 + ng) % ng];
            const float c1 = (float)(0.55 * cg * slow);
            const double c2 = 0.35 * cg;
            for (int s0 = 0; s0 < n; s0 += 160) {
                int i0 = s0 / 160;
                double ga = g2[std::min(i0, ng - 1)], gb = i0 + 1 < ng ? g2[i0 + 1] : g2[ng - 1];
                float e0 = (float)std::exp(c2 * ga), rr = (float)std::exp(c2 * (gb - ga) / 160.0);
                int m = std::min(160, n - s0);
                float* Ap = A.data() + s0;
                for (int t = 0; t < m; t++) {
                    float w = 1.0f - c1 * e0;
                    Ap[t] *= w < 0.05f ? 0.05f : (w > 1.0f ? 1.0f : w);
                    e0 *= rr;
                }
            }
        }
        {
            Rng rd({(int64_t)seed, gen, 5151, k & 0x7fffffff});
            for (int q = 0; q < nl; q++) {
                double s = nz[q];
                if (s < 0.003) continue;
                double sv = std::min(1.5, s);
                int64_t m = rd.poisson(14.0 * sv * (1.0 - 0.45 * std::min(1.0, Pp.sn_grain)));
                for (int64_t j = 0; j < m; j++) {
                    double ln = std::min(420.0, 6.0 + rd.lognormal(std::log(22.0), 0.85));
                    double dp = 1.0 - std::exp(-(1.2 + 3.8 * std::min(1.0, sv)) * (0.35 + 0.65 * rd.uniform()));
                    drops.push_back({(double)q * LINE + rd.uniform(0, LINE), ln, std::min(0.997, dp)});
                }
                int64_t mf = rd.poisson(1.5 * sv);
                for (int64_t j = 0; j < mf; j++)
                    drops.push_back({(double)q * LINE + rd.uniform(-100, LINE), rd.uniform(120, 520), std::min(0.9, sv * rd.uniform(0.25, 0.6))});
            }
        }
        for (const Drop& dr : drops) {
            int i0 = (int)(dr.p + MARG - lo);
            int ln = (int)dr.ln;
            if (i0 + ln <= 0 || i0 >= n || ln < 2) continue;
            int r_ = std::min(ln / 2, std::max(6, (int)(ln * 0.3)));
            int j0 = std::max(0, i0), j1 = std::min(n, i0 + ln);
            for (int j = j0; j < j1; j++) {
                int t = j - i0;
                float w = 1.0f;
                if (t < r_) w = r_ > 1 ? (float)t / (r_ - 1) : 0.0f;
                if (t >= ln - r_) w = std::min(w, r_ > 1 ? (float)(ln - 1 - t) / (r_ - 1) : 0.0f);
                A[j] *= 1.0f - (float)dr.dp * w;
            }
        }
        int hw = (int)Pp.hs_gap / 2;
        auto sw_c0 = [&](double c) {
            int idx = (int)std::min(std::max(c, 0.0), (double)(SPF - 1));
            return (int)(MARG + c + tf[idx] - lo);
        };
        for (double c : {sw0, sw1}) {
            int c0 = sw_c0(c);
            int j0 = std::max(0, c0 - hw), j1 = std::min(n, c0 + hw);
            if (hw >= 1 && j1 > j0) {
                float off = (float)std::max(0, hw - 30), den = (float)std::min(30, hw);
                for (int j = j0; j < j1; j++) {
                    float xx = std::fabs((float)(j - c0));
                    float v = std::min(1.0f, std::max(0.0f, (xx - off) / den));
                    A[j] *= std::max(v, 0.2f);
                }
            }
        }
        auto& r = SC.r;
        r.resize(n);
        const cf* fm = tr->fm.data() + lo;
        for (int i = 0; i < n; i++) r[i] = fm[i] * A[i];
        {
            int c0 = sw_c0(sw0);
            Rng rr({(int64_t)seed, gen, 92, k & 0x7fffffff});
            double th = rr.uniform(-M_PI, M_PI);
            if (c0 > 0) {
                cf ro((float)std::cos(th), (float)std::sin(th));
                for (int i = 0; i < std::min(n, c0); i++) r[i] *= ro;
            }
            int c1 = sw_c0(sw1);
            Rng rr1({(int64_t)seed, gen, 92, (k + 1) & 0x7fffffff});
            double th1 = rr1.uniform(-M_PI, M_PI);
            if (c1 < n) {
                cf ro((float)std::cos(th1), (float)-std::sin(th1));
                for (int i = std::max(0, c1); i < n; i++) r[i] *= ro;
            }
        }
        std::shared_ptr<const Track> ca, c2;
        const int ah = dirn * (int)std::lround(1.5 * LINE / sgm.sf / D) * D, NT = SPF + 2 * MARG;
        auto beside = [&](int64_t i, int o) { return (size_t)std::min<int64_t>(std::max<int64_t>(i + o, 0), NT - 1); };
        if (bmax > 0.01) {
            ca = tape->track(k + dirn);
            double bb[NL];
            for (int q = 0; q < nl; q++) bb[q] = b_[q] * spa[q] * Pp.adj;
            const cf* fa = ca->fm.data();
            auto& Bv = SC.Bv;
            Bv.resize(n);
            interp_fill(bb, (int64_t)lo - MARG, 1, n, Bv.data());
            for (int i = 0; i < n; i++) r[i] += fa[beside(lo + i, ah)] * Bv[i];
        }
        if (a2max > 0) {
            c2 = tape->track(k + 2 * dirn);
            double a2s[NL];
            for (int q = 0; q < nl; q++) a2s[q] = a2_[q] * spa[q];
            const cf* f2 = c2->fm.data();
            for (int i = 0; i < n; i++) {
                double pos = (double)(lo + i - MARG);
                float w = (float)interp_lines(a2s, pos);
                if (amax > 0) w *= std::min(A[i] / std::max((float)interp_lines(aspa, pos), 1e-3f), 1.5f);
                r[i] += f2[beside(lo + i, 2 * ah)] * w;
            }
        }
        {
            double gz[NL], gzmax = 0;
            for (int q = 0; q < nl; q++) {
                gz[q] = Pp.az * std::pow(b_[q], 1.5) * spa[q] + 0.012 * std::min(1.0, 8.0 * nz[q]) + Pp.sn_grain * Pp.sn_grain * Pp.sn_grain * nz[q];
                gzmax = std::max(gzmax, gz[q]);
            }
            if (gzmax > 0.004) {
                int qa = nl, qb = -1;
                for (int q = 0; q < nl; q++)
                    if (gz[q] > 0.003) {
                        qa = std::min(qa, q);
                        qb = q;
                    }
                int i0 = std::max(0, (int)((int64_t)(qa - 1) * LINE + MARG - lo));
                int i1 = std::min(n, (int)((int64_t)(qb + 2) * LINE + MARG - lo));
                int m = i1 - i0;
                if (m > 8) {
                    auto& gn = SC.gn;
                    auto& gs = SC.gs;
                    gn.resize(m);
                    gs.resize(m);
                    rng.fill_normal(reinterpret_cast<float*>(gn.data()), 2 * (size_t)m);
                    gauss1d(gn.data(), gs.data(), m, 1.0);
                    auto& gzv = SC.gzv;
                    gzv.resize(m);
                    interp_fill(gz, (int64_t)lo + i0 - MARG, 1, m, gzv.data());
                    for (int i = 0; i < m; i++) r[i0 + i] += gs[i] * (gzv[i] / 0.531f);
                }
            }
        }
        if (Pp.wear > 0) {
            int Nc = next_fast_len(n);
            std::vector<cf> buf(Nc, cf(0, 0));
            std::copy(r.begin(), r.end(), buf.begin());
            pocketfft::shape_t shp{(size_t)Nc};
            pocketfft::stride_t st{sizeof(cf)};
            pocketfft::c2c(shp, st, st, {0}, pocketfft::FORWARD, buf.data(), buf.data(), 1.0f, 1);
            double wr = std::min(1.0, Pp.wear), fc_ = 6.5e6 * (1 - 0.62 * wr);
            for (int i = 0; i < Nc; i++) {
                double fi = (i <= (Nc - 1) / 2 ? i : i - Nc) * FS / Nc;
                double f_ = std::fabs(FC + fi);
                double h = std::sqrt((1 + std::pow(FC / fc_, 6)) / (1 + std::pow(f_ / fc_, 6))) * (1 - 0.5 * wr);
                buf[i] *= (float)(h / Nc);
            }
            pocketfft::c2c(shp, st, st, {0}, pocketfft::BACKWARD, buf.data(), buf.data(), 1.0f, 1);
            std::copy(buf.begin(), buf.begin() + n, r.begin());
        }
        {
            auto& hn = SC.hn;
            hn.resize(n);
            rng.fill_normal(reinterpret_cast<float*>(hn.data()), 2 * (size_t)n);
            if (Pp.grain > 0) {
                double gq = std::min(1.0, Pp.grain), pole = 0.6 + 0.385 * gq, s1 = std::sqrt(1 - pole * pole);
                cf acc(0, 0);
                float a0 = (float)std::sqrt(1 - gq), a1 = (float)(std::sqrt(gq) * 1.6 * s1);
                for (int i = 0; i < n; i++) {
                    acc = hn[i] + (float)pole * acc;
                    hn[i] = a0 * hn[i] + a1 * acc;
                }
            }
            float hs = (float)(Pp.head_noise * (rfl < 1 ? std::pow(rfl, -2.0) : 1.0));
            for (int i = 0; i < n; i++) r[i] += hn[i] * hs;
        }
        auto& ire = SC.ire;
        auto& env = SC.env;
        auto& mag = SC.mag;
        ire.resize(n);
        env.resize(n);
        mag.resize(n);
        {
            PROF(7, "demod+env");
            const float sc = (float)(FS / TWO_PI * 140.0 / 1e6), of = (float)((FC - 3.4e6) * 140.0 / 1e6 - 40.0);
            for (int i = 1; i < n; i++) {
                cf z = r[i] * std::conj(r[i - 1]);
                ire[i] = std::min(250.0f, std::max(-60.0f, fast_atan2(z.imag(), z.real()) * sc + of));
            }
            ire[0] = ire[1];
            for (int i = 0; i < n; i++) mag[i] = std::abs(r[i]);
            uniform1d(mag.data(), env.data(), n, 24);
            if (Pp.snow != 0) {
                float sv = (float)(70.0 + Pp.snow);
                for (int i = 0; i < n; i++) {
                    float lost = std::min(1.0f, std::max(0.0f, (0.3f - env[i]) / 0.22f));
                    if (gap) lost *= (float)keep[std::min(NL - 1, std::max(0, (lo + i - MARG) / LINE))];
                    ire[i] = ire[i] * (1 - lost) + sv * lost;
                }
            }
        }
        auto& Y = SC.Y;
        Y.resize(n);
        fft_filter(ire.data(), n, Y.data(), 1, Pp, SC);
        NonLinEmph::deemphasize(Y.data(), n, (float)Pp.nlemph);
        {
            auto& drop = SC.drop;
            drop.resize(n);
            bool any = false;
            for (int i = 0; i < n; i++) any |= (drop[i] = env[i] < Pp.doc);
            if (any) doc(Y.data(), n, maxfilt(drop, 13), LINE, (int)Pp.doc_max, 100.0, &rng);
        }
        if (Pp.ynr > 0 && n > LINE) {
            PROF(19, "ynr");
            auto& lo_ = SC.lo;
            lo_.resize(n);
            gauss1d(Y.data(), lo_.data(), n, 1.6);
            auto& hp = SC.Y0;
            hp.resize(n);
            const float thr = (float)Pp.ynr;
            for (int i = 0; i < LINE; i++) hp[i] = Y[i] - lo_[i];
            for (int i = LINE; i < n; i++) {
                float h = Y[i] - lo_[i];
                float d = h - hp[i - LINE];
                d = d < -thr ? -thr : (d > thr ? thr : d);
                hp[i] = h - 0.5f * d;
                Y[i] = lo_[i] + hp[i];
            }
        }
        if (Pp.nr > 0) {
            auto& lo_ = SC.lo;
            lo_.resize(n);
            PROF(9, "nr");
            gauss1d(Y.data(), lo_.data(), n, 2.2);
            float nr = (float)Pp.nr;
            for (int i = 0; i < n; i++) {
                float hf = Y[i] - lo_[i];
                Y[i] = lo_[i] + hf - std::min(nr, std::max(-nr, hf));
            }
        }
        if (Pp.sharp > 0) {
            auto& Y0 = SC.Y0;
            Y0.assign(Y.begin(), Y.end());
            PROF(10, "sharp");
            float sh = (float)(Pp.sharp * 0.5 * 40.0);
            auto one = [&](int i, float pk) {
                if (pk > 1.5f)
                    Y[i] = Y0[i] + sh * fast_tanh((pk - 1.5f) / 40.0f);
                else if (pk < -1.5f)
                    Y[i] = Y0[i] + sh * fast_tanh((pk + 1.5f) / 40.0f);
            };
            for (int i = 0; i < std::min(3, n); i++) one(i, 2.0f * Y0[i] - Y0[(i - 3 + n) % n] - Y0[(i + 3) % n]);
            for (int i = 3; i < n - 3; i++) one(i, 2.0f * Y0[i] - Y0[i - 3] - Y0[i + 3]);
            for (int i = std::max(3, n - 3); i < n; i++) one(i, 2.0f * Y0[i] - Y0[(i - 3 + n) % n] - Y0[(i + 3) % n]);
        }
        if (Pp.v_con != 1.0 || Pp.v_bri != 0.0) {
            float vc = (float)Pp.v_con, vb = (float)(7.5 + 100.0 * Pp.v_bri);
            // for (int i = 0; i < n; i++) {
            //     int php = (lo + i - MARG) % LINE;
            //     if (php > ACT0 && php < ACT0 + ACTW) Y[i] = (Y[i] - 7.5f) * vc + vb;
            // }

            // ok that eats the sync on negative positions. wrap it properly
            // for (int i = 0; i < n; i++) {
            //     int64_t irv = (int64_t)lo + i - MARG;
            //     int64_t php = (irv % LINE + LINE) % LINE;
            //     if (php > ACT0 - 4 && php < ACT0 + ACTW + 4) Y[i] = std::max((Y[i] - 7.5f) * vc + vb, std::min(Y[i], 0.0f));
            // }

            // vblank gets brightened now and the tv loses vsync. skip the first 20 lines
            // for (int i = 0; i < n; i++) {
            //     int64_t irv = (int64_t)lo + i - MARG;
            //     int64_t php = (irv % LINE + LINE) % LINE;
            //     int64_t q2 = (irv % SPF + SPF) % SPF;
            //     if (php > ACT0 - 4 && php < ACT0 + ACTW + 4 && q2 > 20 * LINE)
            //         Y[i] = std::max((Y[i] - 7.5f) * vc + vb, std::min(Y[i], 0.0f));
            // }

            // fuck off.
            // counted from the head switch?? odd fields half a line off??? i dont know anymore
            // for (int i = 0; i < n; i++) {
            //     int64_t irv = (int64_t)lo + i - MARG;
            //     int64_t php = ((irv - (1 - (k & 1)) * HALF) % LINE + LINE) % LINE;
            //     int64_t q2 = ((irv - HSW) % SPF + SPF) % SPF;
            //     if (php > ACT0 - 4 && php < ACT0 + ACTW + 4 && q2 > 20 * LINE)
            //         Y[i] = std::max((Y[i] - 7.5f) * vc + vb, std::min(Y[i], 0.0f));
            // }
            const int64_t irv0 = (int64_t)lo - MARG;
            int php = (int)(((irv0 - (1 - (k & 1)) * HALF) % LINE + LINE) % LINE);
            int q2 = (int)(((irv0 - HSW) % SPF + SPF) % SPF);
            int i = 0;
            while (i < n) {
                int run = std::min(n - i, std::min(LINE - php, SPF - q2));
                if (q2 + run - 1 > 20 * LINE) {
                    int t0 = std::max(std::max(0, ACT0 - 3 - php), 20 * LINE + 1 - q2);
                    int t1 = std::min(run, ACT0 + ACTW + 4 - php);
                    float* Yp = Y.data() + i;
                    const float bl = (float)blind[std::min(nl - 1, std::max(0, (int)((irv0 + i) / LINE)))];
                    if (bl > 0.02f && q2 > 20 * LINE)
                        for (int t = 0; t < run; t++)
                            if (t < t0 || t >= t1) Yp[t] += bl * (std::max((Yp[t] - 7.5f) * vc + vb, std::min(Yp[t], 0.0f)) - Yp[t]);
                    for (int t = t0; t < t1; t++) Yp[t] = std::max((Yp[t] - 7.5f) * vc + vb, std::min(Yp[t], 0.0f));
                }
                i += run;
                php += run;
                if (php >= LINE) php -= LINE;
                q2 += run;
                if (q2 >= SPF) q2 -= SPF;
            }
        }
        auto out = std::make_shared<Chunk>();
        out->y.resize(SPF);
        for (int i = 0; i < SPF; i++) {
            double x0 = MARG + i + tf[i] - lo;
            int i0 = std::min(std::max((int)x0, 0), n - 2);
            float fr = (float)(x0 - i0);
            out->y[i] = Y[i0] * (1 - fr) + Y[i0 + 1] * fr;
        }

        int lo5 = lo / D, hi5 = (hi + D - 1) / D, nd = hi5 - lo5;
        PROF(11, "chroma_all");
        auto& c = SC.c;
        c.resize(nd);
        {
            double acx[NL], ac2[NL], acb[NL];
            for (int q = 0; q < nl; q++) {
                acx[q] = a_[q] * std::exp(-1.2 * sp[q] - xc[q]);
                ac2[q] = a2_[q] * std::exp(-1.2 * sp[q]);
                acb[q] = b_[q] * std::exp(-1.2 * sp[q]) * Pp.adj_c;
            }
            const cf* cu = tr->cu.data() + lo5;
            const cf* rb = leftover(k, Pp, sgm, lo5, nd, SC.rb) ? SC.rb.data() : nullptr;
            float vs = (float)Pp.v_sat;
            auto& q1 = SC.q1;
            auto& q2 = SC.q2;
            auto& q3 = SC.q3;
            q1.resize(nd);
            q2.resize(nd);
            q3.resize(nd);
            interp_fill(acx, (int64_t)lo5 * D - MARG, D, nd, q1.data());
            interp_fill(aspa, (int64_t)lo5 * D - MARG, D, nd, q2.data());
            if (ca) interp_fill(acb, (int64_t)lo5 * D - MARG, D, nd, q3.data());
            int vq = (int)((((int64_t)lo5 * D - MARG - (1 - (k & 1)) * HALF) % LINE + LINE) % LINE);
            for (int i = 0; i < nd; i++) {
                double ird = (double)(lo5 + i) * D - MARG;
                float Ac = q1[i];
                float Ad = A[std::min(i * D, n - 1)];
                float rat = Ad / std::max(q2[i], 1e-3f);
                if (rat < 0.999f) Ac *= std::exp(0.16f * std::log(std::max(1e-4f, rat)));
                cf v = cu[i] * Ac;
                if (rb) v += rb[i] * Ac;
                if (vs != 1.0f && vq > ACT0 - 12) v *= vs;
                vq += D;
                if (vq >= LINE) vq -= LINE;
                if (c2) v += c2->cu[beside((int64_t)(lo5 + i) * D, 2 * ah) / D] * (float)interp_lines(ac2, ird);
                if (ca) {
                    float alt = (fdiv((int64_t)ird + MARG, LINE) & 1) ? -1.0f : 1.0f;
                    v += ca->cu[beside((int64_t)(lo5 + i) * D, ah) / D] * (q3[i] * alt);
                }
                c[i] = v;
            }
            auto& cn = SC.cn;
            auto& cs = SC.cs;
            cn.resize(nd);
            cs.resize(nd);
            rng.fill_normal(reinterpret_cast<float*>(cn.data()), 2 * (size_t)nd);
            float cs0 = (float)(Pp.chroma_noise * 2.2);
            double nzmax = 0;
            for (double v : nz) nzmax = std::max(nzmax, v);
            bool boost = Pp.csnow > 0 || nzmax > 0;
            if (boost) {
                const float k30 = (float)(30.0 * Pp.csnow);
                const float kgr = (float)(1.5 + 12.5 * Pp.sn_grain);
                if (nzmax > 0) interp_fill(nz, (int64_t)lo5 * D - MARG, D, nd, q3.data());
                else std::fill(q3.begin(), q3.end(), 0.0f);
                for (int i = 0; i < nd; i++) {
                    float Ad = A[std::min(i * D, n - 1)];
                    float wk = std::min(1.0f, std::max(0.0f, 1.0f - Ad));
                    cn[i] *= cs0 * (1.0f + k30 * wk * wk + kgr * q3[i]);
                }
            } else {
                for (int i = 0; i < nd; i++) cn[i] *= cs0;
            }
            gauss1d(cn.data(), cs.data(), nd, 1.3);
            for (int i = 0; i < nd; i++) c[i] += cs[i];
        }
        {
            double tl[NL], acc = tau[0], phl[NL];
            for (int q = 0; q < nl; q++) {
                acc += std::max(-60.0, std::min(60.0, Pp.follow * (tau[q] - acc)));
                tl[q] = acc;
            }
            for (int q = 0; q < nl; q++) phl[q] = TWO_PI * (FSC / FS) * (tau[q] - tl[q]) + rng.normal(0, Pp.hue_jit) + dphi[q];
            cf rot[NL];
            for (int q = 0; q < nl; q++) rot[q] = cf((float)std::cos(phl[q]), (float)std::sin(phl[q]));
            for (int i = 0; i < nd; i++) {
                int64_t li = fdiv((int64_t)(lo5 + i) * D - MARG, LINE);
                li = std::min<int64_t>(std::max<int64_t>(li, 0), nl - 1);
                c[i] *= rot[li];
            }
        }
        {
            auto& cp_ = SC.cp;
            cp_.assign(c.begin(), c.end());
            for (int i = 0; i < nd; i++) {
                cf prev = i >= LD ? cp_[i - LD] : cp_[i];
                c[i] = 0.5f * (cp_[i] + prev);
            }
        }
        {
            auto& dd = SC.dd;
            dd.resize(nd);
            bool any = false;
            for (int i = 0; i < nd; i++) any |= (dd[i] = env[std::min(i * D, n - 1)] < Pp.doc);
            if (any) doc(c.data(), nd, maxfilt(dd, 4), LD, (int)Pp.doc_max, 0.0, nullptr);
        }
        SC.tmp.resize(nd);
        gauss1d(c.data(), SC.tmp.data(), nd, 0.9);
        c.swap(SC.tmp);
        if (Pp.cbleed > 0) {
            double pole = std::exp(-1.0 / (7.0 * Pp.cbleed)), vv = 0.8 * std::min(1.0, Pp.cbleed);
            std::complex<double> acc(0, 0);
            std::vector<std::complex<double>> t1(nd);
            for (int i = 0; i < nd; i++) {
                acc = (1 - pole) * std::complex<double>(c[i]) + pole * acc;
                t1[i] = acc;
            }
            std::vector<std::complex<double>> t2(nd);
            for (int i = 0; i < nd; i++) {
                t2[i] = (1 - vv) * t1[i] + (i >= LD ? vv * t2[i - LD] : 0.0);
                const int ph1 = (int)((((int64_t)(lo5 + i) * D - MARG - (int64_t)(1 - (k & 1)) * HALF) % LINE + LINE) % LINE);
                const cf sl((float)t2[i].real(), (float)t2[i].imag());
                c[i] = ph1 >= ACT0 - 12 ? sl : c[i] + (float)interp_lines(blind, (double)(lo5 + i) * D - MARG) * (sl - c[i]);
            }
        }
        out->env = (float)(envsum / nl);
        out->c.resize(SPFD);
        const int lp0 = (int)(1 - (k & 1)) * HALF;
        for (int i = 0; i < SPFD; i++) {
            const int ph1 = (i * D - lp0 + LINE) % LINE;
            const double near = ph1 < ACT0 - 12 ? 5.5 : std::min(Pp.cdelay, (double)(ph1 - 118));
            const double lag = near + blind[std::min(nl - 1, i * D / LINE)] * (Pp.cdelay - near);
            double xd = (MARG + (double)i * D + tf[(size_t)i * D] - lag) / D - lo5;
            int i0 = std::min(std::max((int)xd, 0), nd - 2);
            float fr = (float)(xd - i0);
            out->c[i] = c[i0] * (1 - fr) + c[i0 + 1] * fr;
        }
        return out;
    }

    std::shared_ptr<Tape> tape;
    Params* P;
    uint64_t seed;
    int gen;
    double ph[4], jp[3], cp[2], hx;
    int hc;
    double lp[NL], sg[NL];
    double manual = 0.0;
};

struct Pulse {
    int64_t pos;
    int w;
    int cl;
};

class TV {
public:
    explicit TV(Params* P) : P(P), rng({99}) {
        fb.assign((size_t)H * W * 3, 0);
        age.assign(H, 99.0);
        for (int i = 0; i < W; i++) xs[i] = CAP0 + i * ((double)CAPW / W);
        {
            const double sigma = 3.8;
            int r = (int)(4.0 * sigma + 0.5);
            std::vector<double> w(2 * r + 1);
            double sum = 0;
            for (int i = -r; i <= r; i++) sum += (w[i + r] = std::exp(-0.5 * (i / sigma) * (i / sigma)));
            gw.resize(r + 1);
            for (int k = 0; k <= r; k++) gw[k] = (float)(w[k + r] / sum);
        }
        out.assign((size_t)H * W * 3, 0);
    }

    void feed(const std::vector<float>& yy, const std::vector<cf>& cc) {
        PROF(12, "tv_feed");
        y.insert(y.end(), yy.begin(), yy.end());
        c.insert(c.end(), cc.begin(), cc.end());
        for (auto& a : age) a += 1;
        detect();
        flywheel();
        vsync();
        decode();
        {
            auto fin = [](double& v, double d0) {
                uint64_t b;
                std::memcpy(&b, &v, 8);
                if ((b & 0x7ff0000000000000ull) == 0x7ff0000000000000ull) {
                    v = d0;
                    return 1;
                }
                return 0;
            };
            resets += fin(acc_g, 1.0) + fin(clamp, 0.0) + fin(tip, -40.0) + fin(apc_phi, 0.0) + fin(vfree, 0.0) + fin(hfree, 0.0);
        }
        if (starve > 8 && !lines.empty()) {
            resets++;
            fields.clear();
            vlocked = false;
            vgood = 0;
            vbad = 0;
            vfree = 0.0;
            vmiss = 0;
            roll_hold = 0;
            starve = 0;
            add_field(lines[ld > 0 ? ld - 1 : 0].first - 22 * LINE, -1);
        }
        int64_t end = b0 + (int64_t)y.size();
        int64_t cut = end - 2 * SPF;
        if (ld < lines.size()) cut = std::min(cut, (int64_t)lines[ld].first - 2 * LINE);
        cut = std::max(b0, cut);
        cut -= (cut - b0) % D;
        if (cut > b0) {
            y.erase(y.begin(), y.begin() + (cut - b0));
            c.erase(c.begin(), c.begin() + (cut - b0) / D);
            b0 = cut;
        }
        int64_t lo = b0 - 4 * LINE;
        pulses.erase(std::remove_if(pulses.begin(), pulses.end(), [&](const Pulse& p) { return p.pos <= lo; }), pulses.end());
        if (ld > 4000) {
            lines.erase(lines.begin(), lines.begin() + (ld - 600));
            ld = 600;
        }
    }

    void detect() {
        PROF(14, "tv_detect");
        int64_t end = b0 + (int64_t)y.size();
        int64_t lo = std::max<int64_t>(0, scan - b0);
        if (end - b0 - lo < 2000) return;
        int n = (int)(y.size() - lo);
        const float* seg = y.data() + lo;
        int64_t off = b0 + lo;
        std::vector<float> sub;
        for (int i = 0; i < n; i += 7) sub.push_back(seg[i]);
        double pct;
        {
            double idx = 0.04 * (sub.size() - 1);
            size_t i0 = (size_t)std::floor(idx);
            std::nth_element(sub.begin(), sub.begin() + i0, sub.end());
            double v0 = sub[i0];
            double v1 = v0;
            if (i0 + 1 < sub.size()) v1 = *std::min_element(sub.begin() + i0 + 1, sub.end());
            pct = v0 + (v1 - v0) * (idx - i0);
        }
        tip = 0.85 * tip + 0.15 * pct;
        double thr = std::min(-7.0, std::max(-20.0, 0.5 * tip));
        std::vector<float> uf(n);
        uniform1d(seg, uf.data(), n, 15);
        std::vector<uint8_t> below(n);
        for (int i = 0; i < n; i++) below[i] = uf[i] < thr;
        std::vector<int> st, en;
        if (below[0]) st.push_back(0);
        for (int i = 1; i < n; i++) {
            if (below[i] && !below[i - 1]) st.push_back(i);
            if (!below[i] && below[i - 1]) en.push_back(i);
        }
        int64_t unfinished = -1;
        if (st.size() > en.size()) {
            unfinished = st.back();
            st.pop_back();
        }
        for (size_t i = 0; i < st.size(); i++) {
            int w = en[i] - st[i];
            if (w < 20) continue;
            int cl;
            if (w < 48)
                cl = 0;
            else if (w <= 130)
                cl = 1;
            else if (w >= 250 && w <= 460)
                cl = 2;
            else
                continue;
            pulses.push_back({off + st[i], w, cl});
        }
        scan = unfinished >= 0 ? off + unfinished : end - 1;
    }

    void flywheel() {
        std::vector<double> Hs, Vb;
        for (auto& p : pulses) {
            if (p.cl == 1) Hs.push_back((double)p.pos);
            if (p.cl == 2) Vb.push_back((double)p.pos);
        }
        while (true) {
            if (!hasT) {
                if (Hs.empty() && scan < b0 + 40 * LINE) break;
                T = Hs.empty() ? (double)b0 : Hs[0];
                hlocked = !Hs.empty();
                hasT = true;
                lines.push_back({T, lcount++});
                continue;
            }
            double nxt = T + LINE * (1.0 + hfree);
            if (!Vb.empty()) {
                size_t jv = std::lower_bound(Vb.begin(), Vb.end(), nxt) - Vb.begin();
                if (jv > 0 && nxt - Vb[jv - 1] < 2 * LINE) fast = 16;
            }
            double win = hlocked ? ((miss < 2 && !fast && !pull) ? 40 : ((miss < 3 && !pull) ? 320 : 454)) : 454;
            if (nxt + win > scan) break;
            size_t j = std::lower_bound(Hs.begin(), Hs.end(), nxt - win) - Hs.begin();
            if (j < Hs.size() && Hs[j] <= nxt + win) {
                double err = Hs[j] - nxt;
                if (miss >= 3 && std::fabs(err) > 60) pull = true;
                if (pull && std::fabs(err) < 12) pull = false;
                double g = hlocked ? (std::fabs(err) < 10 ? P->afc : 2.4 * P->afc) : 0.1;
                if (fast) g = std::max(g, 0.4);
                g *= 1 - 0.85 * (1 - afc_ok) * (1 - afc_ok);
                if (pull)
                    T = nxt + std::max(-9.0, std::min(9.0, 0.5 * err));
                else
                    T = nxt + g * err;
                miss = 0;
                if (!hlocked) {
                    hfree *= 0.75;
                    if (++hhits >= 12) {
                        hlocked = true;
                        hfree = 0.0;
                    }
                }
            } else {
                T = nxt;
                miss++;
                if (!hlocked)
                    hhits = 0;
                else if (miss >= 25) {
                    hlocked = false;
                    hhits = 0;
                    hfree = 0.002 * rng.sign() * rng.uniform(0.6, 1.4);
                }
            }
            {
                const bool hit = j < Hs.size() && std::fabs(Hs[j] - nxt) < 12;
                afc_ok += 0.04 * ((hit ? 1.0 : 0.0) - afc_ok);
                const double wk = (1 - afc_ok) * (1 - afc_ok);
                if (integrate(nxt) && wk > 1e-3) T += 0.15 * wk * afc_w * afc_err(T);
            }
            if (fast) fast--;
            lines.push_back({T, lcount++});
        }
    }

    static constexpr int FB = LINE / 7;

    bool integrate(double at) {
        const int64_t a = (int64_t)std::ceil(at / LINE) * LINE - LINE, o = a - b0;
        if (a <= afc_at || o < 0 || o + LINE > (int64_t)y.size()) return false;
        afc_at = a;
        const float* p = y.data() + o;
        double m = 0, v = 0;
        for (int i = 0; i < FB; i++) {
            float t = 0;
            for (int j = 0; j < 7; j++) t += p[i * 7 + j];
            t /= 7;
            m += t;
            v += t * t;
            fold[i] += (t - fold[i]) / 60;
        }
        m /= FB;
        afc_var += (std::max(0.0, v / FB - m * m) - afc_var) / 60;
        double sum = 0, tot = 0, lo = 1e9;
        for (int i = 0; i < FB; i++) tot += fold[i];
        for (int i = 0; i < 9; i++) sum += fold[i];
        for (int i = 0; i < FB; i++) {
            if (sum < lo) {
                lo = sum;
                afc_ph = i * 7.0;
            }
            sum += fold[(i + 9) % FB] - fold[i];
        }
        const double z = (tot / FB - lo / 9) / (0.04 * std::sqrt(afc_var) + 0.5), z4 = z * z * z * z;
        afc_w = z4 / (z4 + 625.0);
        return true;
    }

    double afc_err(double at) const {
        double e = std::fmod(afc_ph - at, (double)LINE);
        if (e < -LINE / 2.0) e += LINE;
        if (e > LINE / 2.0) e -= LINE;
        return e;
    }

    int parity(double Tv) {
        int f = 1 - vf;
        size_t s0 = lines.size() > 700 ? lines.size() - 700 : 0;
        double best = 1e300, bp = 0;
        for (size_t i = s0; i < lines.size(); i++) {
            double d = std::fabs(lines[i].first - Tv);
            if (d < best) {
                best = d;
                bp = lines[i].first;
            }
        }
        if (s0 < lines.size() && best < 5 * LINE) {
            double m = std::fmod(bp - Tv, (double)LINE);
            if (m < 0) m += LINE;
            f = ((int)std::nearbyint(m / HALF)) % 2;
        }
        return f;
    }

    void vsync() {
        std::vector<std::vector<int64_t>> groups;
        for (auto& p : pulses) {
            if (p.cl != 2 || p.pos <= vsd) continue;
            if (!groups.empty() && p.pos - groups.back().back() > 380 && p.pos - groups.back().back() < 540)
                groups.back().push_back(p.pos);
            else
                groups.push_back({p.pos});
        }
        for (auto& g : groups) {
            int64_t last = g.back();
            if (last + 4000 > scan) break;
            vsd = last;
            if (g.size() < 3) continue;
            double Tm = (double)g[0] - 6 * HALF;
            vmiss = 0;
            if (!hasVs) {
                add_field(Tm, -1);
                continue;
            }
            int f = parity(Tm);
            double dd = Tm - vs;
            bool nudge;
            double base, err;
            if (std::fabs(dd) < SPF / 2.0) {
                nudge = true;
                base = vs;
                err = dd;
            } else {
                nudge = false;
                base = vs + SPF * (1.0 + vfree);
                err = std::fmod(Tm - base + SPF / 2.0, (double)SPF);
                if (err < 0) err += SPF;
                err -= SPF / 2.0;
            }
            double gg;
            if (vlocked) {
                if (std::fabs(err) > 10 * LINE) {
                    if (++vbad < 2) continue;
                    vlocked = false;
                    vgood = 0;
                    vfree = 0.006 * rng.sign() * rng.uniform(0.6, 1.4);
                    gg = 0.06;
                } else {
                    vbad = 0;
                    gg = 1.0;
                }
            } else {
                gg = 0.06;
                vfree *= 0.85;
                vgood = std::fabs(err) < 3 * LINE ? vgood + 1 : 0;
                if (vgood >= 4) {
                    vlocked = true;
                    vfree = 0.0;
                    vbad = 0;
                }
            }
            if (roll_hold > 0) {
                roll_hold--;
                gg = 0.0;
                vlocked = false;
                vgood = 0;
                roll_ramp = std::min(1.0, roll_ramp + 0.12);
                vfree = roll_vfree * roll_ramp;
            }
            double nw = base + gg * err;
            if (!vlocked && roll_hold <= 0) nw += rng.normal(0, 1.5 * LINE * (0.3 + std::min(1.0, std::fabs(err) / (40 * LINE))));
            if (nudge) {
                fields.back() = {nw, vf};
                vs = nw;
            } else {
                add_field(nw, f);
            }
        }
        if (!hasVs && lcount > 600 && !lines.empty()) {
            add_field(lines.back().first - SPF, 0);
            vlocked = false;
            vgood = 0;
            vfree = 0.006 * rng.sign() * rng.uniform(0.6, 1.4);
        }
        while (hasVs && !lines.empty()) {
            double pred = vs + SPF * (1.0 + vfree);
            if (lines.back().first <= pred + 16 * LINE) break;
            add_field(pred, 1 - vf);
            if (roll_hold > 0) roll_hold--;
            vmiss++;
            if (vmiss >= 3 && vlocked) {
                vlocked = false;
                vgood = 0;
                vfree = 0.006 * rng.sign() * rng.uniform(0.6, 1.4);
            }
        }
    }

    void start_roll(Rng& r) {
        roll_hold = (int)r.uniform(70, 150);
        roll_vfree = r.sign() * r.uniform(0.004, 0.009);
        roll_ramp = 0.0;
        vlocked = false;
        vgood = 0;
        vbad = 0;
        vfree = 0.0;
    }

    void add_field(double Tv, int f) {
        if (f < 0) f = parity(Tv);
        fields.push_back({Tv, f});
        if (fields.size() > 12) fields.pop_front();
        vs = Tv;
        hasVs = true;
        vf = f;
        starve++;
    }

    inline float gy(double idx) const {
        int64_t i0 = (int64_t)std::floor(idx);
        i0 = std::min<int64_t>(std::max<int64_t>(i0, 0), (int64_t)y.size() - 2);
        float fr = (float)(idx - i0);
        return y[i0] * (1 - fr) + y[i0 + 1] * fr;
    }
    inline cf gc(double idx) const {
        idx /= D;
        int64_t i0 = (int64_t)std::floor(idx);
        i0 = std::min<int64_t>(std::max<int64_t>(i0, 0), (int64_t)c.size() - 2);
        float fr = (float)(idx - i0);
        return c[i0] * (1 - fr) + c[i0 + 1] * fr;
    }

    void decode() {
        PROF(13, "tv_decode");
        const Params& Pp = *P;
        int64_t end = b0 + (int64_t)y.size();
        std::vector<std::pair<double, int64_t>> todo;
        while (ld < lines.size() && lines[ld].first + LINE + 16 <= end) todo.push_back(lines[ld++]);
        if (todo.empty() || fields.empty()) return;
        std::vector<double> Tvs;
        for (auto& f : fields) Tvs.push_back(f.first);
        std::vector<double> ps;
        std::vector<int> rows;
        for (auto& ln : todo) {
            double p = ln.first;
            int q = (int)(std::upper_bound(Tvs.begin(), Tvs.end(), p + 2 * LINE) - Tvs.begin()) - 1;
            if (q < 0) continue;
            double Tv = fields[q].first;
            int f = fields[q].second;
            int h = (int)std::nearbyint((p - Tv - f * HALF) / LINE);
            int i = h - 20;
            if (0 <= i && i < 240) {
                ps.push_back(p);
                rows.push_back(2 * i + f);
            }
        }
        if (ps.empty()) return;
        int n = (int)ps.size();
        std::vector<double> hs;
        for (auto& p : pulses)
            if (p.cl == 1) hs.push_back((double)p.pos);
        auto& Y = dY;
        auto& C = dC;
        Y.resize((size_t)n * W);
        C.resize((size_t)n * W);
        dCr.resize((size_t)n * W);
        dCi.resize((size_t)n * W);
        std::vector<double> key(n, 0.0), bp(n), lm(n);
        std::vector<cf> z(n);
        for (int q = 0; q < n; q++) {
            double bi = ps[q] - b0;
            float* yr = &Y[(size_t)q * W];
            double sm = 0, sq = 0;
            const bool inside = bi + xs[0] >= 1 && bi + xs[W - 1] < (double)y.size() - 2 && (bi + xs[W - 1]) / D < (double)c.size() - 2;
            if (inside) {
                const float* yb = y.data();
                for (int x = 0; x < W; x++) {
                    double idx = bi + xs[x];
                    int i0 = (int)idx;
                    float fr = (float)(idx - i0);
                    yr[x] = yb[i0] + (yb[i0 + 1] - yb[i0]) * fr;
                }
            } else {
                for (int x = 0; x < W; x++) yr[x] = gy(bi + xs[x]);
            }
            {
                float fs = 0, fq = 0;
                for (int x = 0; x < W; x++) {
                    fs += yr[x];
                    fq += yr[x] * yr[x];
                }
                sm = fs;
                sq = fq;
            }
            double mean = sm / W;
            lm[q] = mean - std::sqrt(std::max(0.0, sq / W - mean * mean));
            if (!hs.empty()) {
                double d;
                if (hs.size() == 1) {
                    d = hs[0] - ps[q];
                } else {
                    size_t j = std::lower_bound(hs.begin(), hs.end(), ps[q]) - hs.begin();
                    j = std::min(std::max<size_t>(j, 1), hs.size() - 1);
                    double d0 = hs[j - 1] - ps[q], d1 = hs[j] - ps[q];
                    d = std::fabs(d0) < std::fabs(d1) ? d0 : d1;
                }
                key[q] = std::fabs(d) < 160 ? d : 0.0;
            }
            double s = 0;
            for (int o = 116; o < 144; o++) s += gy(bi + key[q] + o);
            bp[q] = s / 28.0;
            cf zz(0, 0);
            for (int o = 80; o < 110; o += 5) zz += gc(bi + key[q] + o);
            z[q] = zz / 6.0f;
            cf* cr = &C[(size_t)q * W];
            if (inside) {
                const cf* cb = c.data();
                for (int x = 0; x < W; x++) {
                    double idx = (bi + xs[x]) * (1.0 / D);
                    int i0 = (int)idx;
                    float fr = (float)(idx - i0);
                    cr[x] = cb[i0] + (cb[i0 + 1] - cb[i0]) * fr;
                }
            } else {
                for (int x = 0; x < W; x++) cr[x] = gc(bi + xs[x]);
            }
        }
        double cl = clamp;
        for (int q = 0; q < n; q++) {
            if (key[q] != 0)
                cl = 0.4 * cl + 0.6 * bp[q];
            else
                cl += 0.09 * (lm[q] - cl);
            bp[q] = cl;
        }
        clamp = cl;
        double phi = apc_phi, acc = acc_g;
        for (int q = 0; q < n; q++) {
            double a = std::abs(z[q]);
            double meas = std::atan2(-z[q].imag(), -z[q].real());
            bool ok;
            if (a >= Pp.kill) {
                double err = std::fmod(meas - phi + M_PI, TWO_PI);
                if (err < 0) err += TWO_PI;
                err -= M_PI;
                phi += Pp.apc * std::min(1.0, a / 10.0) * err;
                acc += (std::min(8.0, 20.0 / a) - acc) * 0.08;
                ok = std::fabs(err) < 1.4;
            } else {
                acc += (8.0 - acc) * 0.02;
                ok = false;
            }
            if (!ok) phi += rng.normal(0, 0.12);
            kill_cnt = ok ? std::min(kill_cnt + 1, 24) : std::max(kill_cnt - 2, 0);
            if (!kill_en && kill_cnt >= 5)
                kill_en = true;
            else if (kill_en && kill_cnt == 0) {
                kill_en = false;
                phi = rng.uniform(-M_PI, M_PI);
            }
            double gain = (kill_en && a >= Pp.kill) ? acc : 0.0;
            cf rot((float)(std::cos(phi) * gain), (float)(-std::sin(phi) * gain));
            cf* cr = &C[(size_t)q * W];
            const int R_ = (int)gw.size() - 1;
            float pr[W + 64], pi[W + 64];
            for (int x = 0; x < W; x++) {
                cf v = cr[x] * rot;
                pr[x + R_] = v.real();
                pi[x + R_] = v.imag();
            }
            for (int k = 1; k <= R_; k++) {
                pr[R_ - k] = pr[R_ + k - 1];
                pi[R_ - k] = pi[R_ + k - 1];
                pr[R_ + W - 1 + k] = pr[R_ + W - k];
                pi[R_ + W - 1 + k] = pi[R_ + W - k];
            }
            float* orr = &dCr[(size_t)q * W];
            float* oii = &dCi[(size_t)q * W];
            for (int x = 0; x < W; x++) {
                orr[x] = gw[0] * pr[x + R_];
                oii[x] = gw[0] * pi[x + R_];
            }
            for (int k = 1; k <= R_; k++) {
                const float wk = gw[k];
                const float* a0 = pr + R_ - k;
                const float* a1 = pr + R_ + k;
                const float* b0 = pi + R_ - k;
                const float* b1 = pi + R_ + k;
                for (int x = 0; x < W; x++) {
                    orr[x] += wk * (a0[x] + a1[x]);
                    oii[x] += wk * (b0[x] + b1[x]);
                }
            }
        }
        apc_phi = phi;
        acc_g = acc;
        const float k = (float)Pp.knee, satf = (float)Pp.sat, hld = (float)Pp.hl_desat;
        const float tc = (float)std::cos(Pp.v_tint * M_PI / 180), ts = (float)std::sin(Pp.v_tint * M_PI / 180);
        for (int q = 0; q < n; q++) {
            uint8_t* fr = &fb[(size_t)rows[q] * W * 3];
            const float* yr = &Y[(size_t)q * W];
            const float* crr = &dCr[(size_t)q * W];
            const float* cri = &dCi[(size_t)q * W];
            float b = (float)bp[q];
            for (int x = 0; x < W; x++) {
                float yy = ((yr[x] - b) - 7.5f) / 92.5f;
                yy = (float)Pp.contrast * yy + (float)Pp.bright;
                if (yy > k) yy = k + (1 - k) * fast_tanh((yy - k) / (1 - k));
                if (yy < 0.05f) yy = 0.05f * std::pow((float)smoothstep(yy / 0.05f), 1.3f);
                float sd = (yy - 0.72f) * (1.0f / 0.3f);
                sd = sd < 0 ? 0.0f : (sd > 1 ? 1.0f : sd);
                float cg = satf * (1 - hld * (sd * sd * (3 - 2 * sd)));
                float U = (crr[x] * tc - cri[x] * ts) / 92.5f * cg - (float)Pp.warm;
                float V = (cri[x] * tc + crr[x] * ts) / 92.5f * cg + 0.3f * (float)Pp.warm;
                float R = yy + V / 0.877f, B = yy + U / 0.492f;
                float G = (yy - .299f * R - .114f * B) / .587f;
                fr[x * 3] = (uint8_t)(std::min(1.0f, std::max(0.0f, B)) * 255.0f + 0.5f);
                fr[x * 3 + 1] = (uint8_t)(std::min(1.0f, std::max(0.0f, G)) * 255.0f + 0.5f);
                fr[x * 3 + 2] = (uint8_t)(std::min(1.0f, std::max(0.0f, R)) * 255.0f + 0.5f);
            }
            age[rows[q]] = 0;
        }
        starve = 0;
        rows_last = n;
    }

    const std::vector<uint8_t>& frame() {
        for (int r = 0; r < H; r++) {
            uint8_t* o = &out[(size_t)r * W * 3];
            if (age[r] > 3) {
                int nb = r + 1 < H && age[r + 1] <= 3 ? r + 1 : r > 0 && age[r - 1] <= 3 ? r - 1 : -1;
                if (nb < 0)
                    std::memset(o, 0, W * 3);
                else
                    std::memcpy(o, &fb[(size_t)nb * W * 3], W * 3);
                continue;
            }
            std::memcpy(o, &fb[(size_t)r * W * 3], W * 3);
        }
        return out;
    }

    Params* P;
    Rng rng;
    std::vector<float> y;
    std::vector<cf> c;
    int64_t b0 = 0, scan = 0;
    std::vector<Pulse> pulses;
    double T = 0;
    bool hasT = false;
    int miss = 0;
    std::vector<std::pair<double, int64_t>> lines;
    int64_t lcount = 0;
    size_t ld = 0;
    std::deque<std::pair<double, int>> fields;
    double vs = 0;
    bool hasVs = false;
    int vf = 0;
    int64_t vsd = -1;
    bool hlocked = true;
    double hfree = 0.0;
    int hhits = 0;
    bool vlocked = true;
    double vfree = 0.0;
    int vbad = 0, vgood = 0, vmiss = 0;
    int roll_hold = 0;
    double roll_vfree = 0.0, roll_ramp = 1.0;
    double apc_phi = 0.0;
    int kill_cnt = 24;
    bool kill_en = true;
    double acc_g = 1.0, clamp = 0.0;
    int fast = 0;
    bool pull = false;
    double fold[LINE / 7] = {0}, afc_var = 0, afc_ph = 0, afc_w = 0, afc_ok = 1;
    int64_t afc_at = -1;
    double tip = -40.0;
    std::vector<uint8_t> fb;
    std::vector<float> gw, dY, dCr, dCi;
    std::vector<cf> dC;
    std::vector<double> age;
    double xs[W];
    std::vector<uint8_t> out;

public:
    int starve = 0;
    int64_t resets = 0, rows_last = 0;
    std::string diag() const {
        char b[160];
        std::snprintf(b, sizeof b, "tv rows %lld fields %d lock %d resets %lld", (long long)rows_last, (int)fields.size(), (int)vlocked, (long long)resets);
        return b;
    }
};

}

#define VCR_FIELDS(X)                                                                                                   \
    X(head_noise) X(grain) X(adj) X(adj_c) X(az) X(track) X(track_wander) X(track_curve) X(drop_rate) X(drop_len_lo)    \
    X(drop_len_hi) X(jitter) X(hs_skew) X(hs_pos) X(hs_gap) X(wear) X(cbleed) X(rec_mhz) X(luma_mhz) X(white_clip)     \
    X(nr) X(sharp) X(doc) X(doc_max) X(snow) X(ripple) X(chroma_noise) X(hue_jit) X(follow) X(cdelay) X(afc) X(kill)    \
    X(apc) X(contrast) X(bright) X(knee) X(sat) X(warm) X(hl_desat) \
    X(sm_bend) X(sm_trail) X(hmatch) X(clog) X(sm_snow) X(sm_size) X(sm_white) X(csnow) X(tbc) X(rf) X(cr_white)          \
    X(cr_snow) X(cr_size) X(v_con) X(v_bri) X(v_sat) X(v_tint) X(a_rip) X(a_hiss) X(a_wow) X(a_muffle) X(a_drive) X(nlemph) X(ynr) X(autotrack) X(sn_grain) X(comp_in) X(tv_dec) X(tape_speed) X(heads) \
    X(ov_left) X(ov_col) X(ov_slip) X(ov_wow) X(ov_turn) X(ov_dist)                                          \
    X(pc1) X(pc1_y) X(pc1_size) X(pc1_white) X(pc1_snow) X(pc1_speed) X(pc2) X(pc2_y) X(pc2_size) X(pc2_white) X(pc2_snow) X(pc2_speed) X(pc3) X(pc3_y) X(pc3_size) X(pc3_white) X(pc3_snow) X(pc3_speed) X(pc4) X(pc4_y) X(pc4_size) X(pc4_white) X(pc4_snow) X(pc4_speed) X(pc5) X(pc5_y) X(pc5_size) X(pc5_white) X(pc5_snow) X(pc5_speed)

SpeedGeom speed_geom(const Params& P) {
    SpeedGeom g;
    int sp = (int)std::lround(std::min(2.0, std::max(0.0, P.tape_speed)));
    g.sf = sp + 1.0;
    double pitch = 58.0 / g.sf;
    bool four = P.heads >= 3.0;
    double hw = four ? (sp > 0 ? 29.0 : 58.0) : 40.0;
    double rd = std::min(hw, pitch);
    g.overhang = std::max(0.0, (hw - pitch) * 0.5) / pitch;
    g.noise = std::pow(58.0 / rd, 0.6);
    g.cnoise = std::pow(58.0 / rd, 0.85);
    return g;
}

void set_macrovision(bool on) { g_mv = on; }
bool macrovision() { return g_mv; }

bool Params::set(const std::string& key, double v) {
#define X(n)          \
    if (key == #n) {  \
        n = v;        \
        return true;  \
    }
    VCR_FIELDS(X)
#undef X
    return false;
}

bool Params::get(const std::string& key, double& v) const {
#define X(n)          \
    if (key == #n) {  \
        v = n;        \
        return true;  \
    }
    VCR_FIELDS(X)
#undef X
    return false;
}

std::vector<std::string> Params::keys() {
    std::vector<std::string> k;
#define X(n) k.push_back(#n);
    VCR_FIELDS(X)
#undef X
    return k;
}

std::vector<std::pair<std::string, double>> DPSP::roll() {
    static const std::vector<std::vector<std::pair<std::string, double>>> presets = {
        {{"head_noise", 0.011001755}, {"track", 0.044482539}, {"hs_pos", 2.0052722}, {"hs_gap", 178.00232},
         {"hs_skew", 39.13972}, {"wear", 0}, {"drop_rate", 0.15724367}, {"jitter", 0.091040447},
         {"chroma_noise", 4.6065237}, {"cbleed", 1}, {"cdelay", -22.975834}, {"sharp", 1.008}, {"tape_speed", 0},
         {"heads", 4}, {"doc", 0.15}, {"doc_max", 9.4498284}, {"snow", 147.29624}, {"sm_bend", 1.656411},
         {"sm_trail", 1.0826877}, {"nr", 0.95242222}, {"luma_mhz", 3.2439774}, {"afc", 0.048027337}, {"kill", 3},
         {"adj", 0.10325289}, {"hmatch", 0.1177899}, {"clog", 0.16471294}, {"nlemph", 0.57790401}, {"ynr", 0},
         {"autotrack", 0}, {"sm_snow", 0.73696614}, {"sm_size", 2.944706}, {"sm_white", 0.84261437},
         {"csnow", 0.28924297}, {"rf", 1}, {"tbc", 0}, {"cr_white", 1}, {"cr_snow", 0}, {"cr_size", 1},
         {"v_con", 0.93662927}, {"v_bri", -0.02160646}, {"v_sat", 0.98213571}, {"v_tint", 13.160993},
         {"sn_grain", 0.54080268}, {"comp_in", 1}, {"tv_dec", 1}, {"a_rip", 0.16009988}, {"a_hiss", 1.7293251},
         {"a_wow", 0.54045894}, {"a_muffle", 0.1238734}, {"a_drive", 1.3540913}},
        {{"head_noise", 0.05856}, {"track", -0.029879122}, {"hs_pos", 3.24}, {"hs_gap", 147.6},
         {"hs_skew", 139.08064}, {"wear", 0}, {"drop_rate", 0.040487958}, {"jitter", 0.28605597},
         {"chroma_noise", 4.7135396}, {"cbleed", 0.20245766}, {"cdelay", -2.28}, {"sharp", 0.32634138},
         {"tape_speed", 0}, {"heads", 4}, {"doc", 0.15}, {"doc_max", 8.1849074}, {"snow", 148.20612},
         {"sm_bend", 0.64692068}, {"sm_trail", 2.1060567}, {"nr", 9.9561118}, {"luma_mhz", 1.4342343},
         {"afc", 0.032602085}, {"kill", 3}, {"adj", 0.17634529}, {"hmatch", 0.027738234}, {"clog", 0.31553598},
         {"nlemph", 1.2855381}, {"ynr", 0}, {"autotrack", 0}, {"sm_snow", 0.47536237}, {"sm_size", 4.3915184},
         {"sm_white", 0.59149355}, {"csnow", 0}, {"rf", 1.0576}, {"tbc", 0.644}, {"cr_white", 0.448},
         {"cr_snow", 0.676}, {"cr_size", 4.1532}, {"v_con", 0.81}, {"v_bri", 0.096}, {"v_sat", 1.212},
         {"v_tint", 8.6001538}, {"sn_grain", 0.508}, {"comp_in", 1}, {"tv_dec", 2}, {"a_rip", 0.11813196},
         {"a_hiss", 1.2023001}, {"a_wow", 2.1588961}, {"a_muffle", 0.19948486}, {"a_drive", 1.4022364}},
        {{"head_noise", 0.018190137}, {"track", -0.032031366}, {"hs_pos", 3.6}, {"hs_gap", 45.208809},
         {"hs_skew", 30.6}, {"wear", 0}, {"drop_rate", 0.24956283}, {"jitter", 0}, {"chroma_noise", 1.2922507},
         {"cbleed", 0}, {"cdelay", 19.32}, {"sharp", 0}, {"tape_speed", 0}, {"heads", 2}, {"doc", 0.2472},
         {"doc_max", 7.9603082}, {"snow", 125.84}, {"sm_bend", 2.184}, {"sm_trail", 1.656}, {"nr", 0},
         {"luma_mhz", 1}, {"afc", 0.14536}, {"kill", 3}, {"adj", 0.086616319}, {"hmatch", 0.10752903},
         {"clog", 0.16664876}, {"nlemph", 0.204}, {"ynr", 0}, {"autotrack", 0}, {"sm_snow", 1}, {"sm_size", 3.1044},
         {"sm_white", 0.832}, {"csnow", 0.42103686}, {"rf", 1}, {"tbc", 1}, {"cr_white", 0.776}, {"cr_snow", 0.576},
         {"cr_size", 3.2412}, {"v_con", 1.2373223}, {"v_bri", 0.076}, {"v_sat", 1.236}, {"v_tint", 29.16},
         {"sn_grain", 0.364}, {"comp_in", 1}, {"tv_dec", 1}, {"a_rip", 0.062233528}, {"a_hiss", 0.65730245},
         {"a_wow", 1.81296}, {"a_muffle", 0.21321245}, {"a_drive", 1.7824362}},
        {{"head_noise", 0.01633866}, {"track", 0.024481046}, {"hs_pos", 1.1818723}, {"hs_gap", 86.413303},
         {"hs_skew", 50.355281}, {"wear", 0}, {"drop_rate", 0.11700373}, {"jitter", 0.656}, {"chroma_noise", 1.4},
         {"cbleed", 0.244}, {"cdelay", -2.64}, {"sharp", 1.26}, {"tape_speed", 1}, {"heads", 4}, {"doc", 0.15},
         {"doc_max", 15.986363}, {"snow", 175.59567}, {"sm_bend", 1.7829943}, {"sm_trail", 1.7355967},
         {"nr", 2.169404}, {"luma_mhz", 3.1195474}, {"afc", 0.033871357}, {"kill", 3}, {"adj", 0.17375723},
         {"hmatch", 0.18962362}, {"clog", 0.26262287}, {"nlemph", 1.0868006}, {"ynr", 0}, {"autotrack", 0},
         {"sm_snow", 0.212}, {"sm_size", 3.1666362}, {"sm_white", 0.61903755}, {"csnow", 0.47835567}, {"rf", 1},
         {"tbc", 0.256}, {"cr_white", 1}, {"cr_snow", 0}, {"cr_size", 2.6256}, {"v_con", 1.19}, {"v_bri", -0.028},
         {"v_sat", 1.164}, {"v_tint", -3.6}, {"sn_grain", 0.60326103}, {"comp_in", 1}, {"tv_dec", 2},
         {"a_rip", 0.17810378}, {"a_hiss", 0.68013741}, {"a_wow", 2.6659208}, {"a_muffle", 0.009087413},
         {"a_drive", 0.84532734}}};
    static std::atomic<int64_t> n{0};
    Rng r({(int64_t)std::chrono::system_clock::now().time_since_epoch().count(), n++, 1987});
    return presets[(size_t)r.integers((int64_t)presets.size())];

    // static std::atomic<int64_t> n{0};
    // Rng r({(int64_t)std::chrono::system_clock::now().time_since_epoch().count(), n++, 1987});
    // std::vector<std::pair<std::string, double>> out;
    // auto put = [&](const char* k, double v) {
    //     for (auto& o : out)
    //         if (o.first == k) {
    //             o.second = v;
    //             return;
    //         }
    //     out.push_back({k, v});
    // };
    // auto any = [&](const char* k, double a, double b) { put(k, r.uniform(a, b)); };
    //
    // any("head_noise", 0.006, 0.02);
    // any("track", -0.1, 0.12);
    // any("hs_pos", 0.3, 3);
    // any("hs_gap", 40, 420);
    // any("hs_skew", 8, 55);
    // put("wear", 0);
    // any("drop_rate", 0.002, 0.3);
    // any("jitter", 0.05, 0.3);
    // any("chroma_noise", 0.6, 2.2);
    // any("cbleed", 0, 0.3);
    // any("cdelay", 0, 13);
    // any("sharp", 1, 2.3);
    // put("doc", 0.15);
    // any("doc_max", 6, 16);
    // any("snow", 110, 190);
    // any("sm_bend", 0.4, 2.2);
    // any("sm_trail", 0.4, 2.2);
    // any("nr", 0.8, 4);
    // any("luma_mhz", 1.8, 2.8);
    // any("afc", 0.025, 0.09);
    // put("kill", 3);
    // any("adj", 0.05, 0.25);
    // any("hmatch", 0.01, 0.2);
    // any("clog", 0, 0.45);
    // any("sm_snow", 0.45, 0.95);
    // any("sm_size", 1.5, 5);
    // any("sm_white", 0.4, 1.3);
    // any("csnow", 0.1, 0.65);
    // put("rf", 1);
    // put("tbc", 0);
    // // any("cr_white", 0.25, 0.7);
    // // any("cr_snow", 0.42, 0.9);
    // // any("cr_size", 1.5, 5.5);
    // any("sn_grain", 0.35, 0.7);
    // any("nlemph", 0.4, 1.5);
    // any("a_rip", 0.03, 0.35);
    // any("a_hiss", 0.3, 2.6);
    // any("a_wow", 0.3, 3);
    // any("a_muffle", 0, 0.35);
    // any("a_drive", 0.7, 2);
    //
    // const double con = r.uniform(0.82, 1.5);
    // put("v_con", con);
    // put("v_bri", r.uniform(-0.09, 0.07) - 0.08 * (con - 1.1));
    // put("v_sat", 0.7 * std::pow(3.2, r.uniform()));
    // any("v_tint", -16, 16);
    // put("tv_dec", (double)r.integers(3));
    //
    // const int64_t speed = r.uniform() < 0.4 ? 1 + r.integers(2) : 0;
    // put("tape_speed", (double)speed);
    // if (speed) any("track", -0.04, 0.05);
    // put("heads", r.uniform() < 0.35 ? 2 : 4);
    //
    // int deck[11];
    // for (int i = 0; i < 11; i++) deck[i] = i;
    // for (int i = 10; i > 0; i--) std::swap(deck[i], deck[r.integers(i + 1)]);
    // int faults = 2 + (int)r.integers(3);
    // bool rough = false;
    // for (int i = 0; i < 11 && faults > 0; i++) {
    //     const int d = deck[i];
    //     if (d == 0 || d == 5 || d == 8 || d == 9) {
    //         if (rough) continue;
    //         rough = true;
    //     }
    //     faults--;
    //     switch (d) {
    //         case 0: {
    //             const double q = speed ? 0.6 : 1.0;
    //             const int64_t w = speed ? 2 * r.integers(2) : r.integers(3);
    //             if (w == 0) put("head_noise", q * r.uniform(0.028, 0.05));
    //             if (w == 1) put("track", r.sign() * r.uniform(0.2, 0.35));
    //             if (w == 2) put("rf", r.uniform(0.6, 0.72) + (speed ? 0.14 : 0));
    //             break;
    //         }
    //         case 1:
    //             any("sharp", 0.1, 0.6);
    //             any("luma_mhz", 1.2, 1.6);
    //             any("nr", 4, 10);
    //             break;
    //         case 2:
    //             any("sharp", 2.6, 3);
    //             any("luma_mhz", 2.6, 3.3);
    //             break;
    //         case 3:
    //             any("cbleed", 0.55, 1);
    //             break;
    //         case 4:
    //             put("cdelay", r.uniform() < 0.75 ? r.uniform(20, 42) : r.uniform(-24, -12));
    //             break;
    //         case 5:
    //             any("chroma_noise", 2.6, speed ? 3.6 : 5.5);
    //             break;
    //         case 6:
    //             any("jitter", 0.55, 1.4);
    //             break;
    //         case 7:
    //             any("hs_gap", 420, 900);
    //             any("hs_skew", 60, 140);
    //             break;
    //         case 8:
    //             put(r.uniform() < 0.5 ? "wear" : "clog", r.uniform(0.7, 0.92));
    //             break;
    //         case 9:
    //             any("drop_rate", 1, 5);
    //             break;
    //         case 10:
    //             faults++;
    //             // any("pc1", 0.45, 0.9);
    //             // put("pc1_y", r.uniform() < 0.7 ? r.uniform(0.84, 0.97) : r.uniform(0.07, 0.16));
    //             // any("pc1_size", 0.6, 2);
    //             // any("pc1_white", 0.25, 0.7);
    //             // any("pc1_snow", 0.42, 0.9);
    //             break;
    //     }
    // }
    // return out;
}

struct Engine::Impl {
    std::shared_ptr<FrameSource> src;
    Params P;
    uint64_t seed;
    int gen_ = 1;
    Rng rng;
    std::shared_ptr<Tape> tape;
    std::shared_ptr<Deck> deck;
    std::vector<std::shared_ptr<Deck>> decks;
    std::unique_ptr<TV> tv;
    std::shared_ptr<OldTape> old = std::make_shared<OldTape>(), below = std::make_shared<OldTape>();
    struct Take {
        std::shared_ptr<FrameSource> s;
        int64_t j0;
        std::shared_ptr<std::atomic<int64_t>> end;
    };
    std::vector<Take> takes;
    std::vector<std::shared_ptr<FrameSource>> pending;
    mutable std::mutex tmu;
    int64_t k = 0;
    int pref = std::max(AHEAD, std::min(4, (int)std::thread::hardware_concurrency() - 1));
    std::map<int64_t, std::future<std::shared_ptr<const Chunk>>> fut;
    std::mutex qmu;
    std::vector<std::pair<std::string, int>> q;
    std::unique_ptr<Pool> pool;

    Impl(std::shared_ptr<FrameSource> s, int gen, uint64_t seed_)
        : src(std::move(s)), seed(seed_), rng({(int64_t)seed_ + 5}) {
        build(gen);
        tv.reset(new TV(&P));
    }

    std::shared_ptr<const std::vector<uint8_t>> on_tape(int64_t j) {
        std::vector<Take> ts;
        {
            std::lock_guard<std::mutex> lk(tmu);
            ts = takes;
        }
        auto top = src->frame_for_field(j);
        const int64_t n = src->length();
        bool any = n < 0 || j < n;
        std::shared_ptr<const std::vector<uint8_t>> under;
        for (auto& t : ts) {
            if (j < t.j0) continue;
            auto f = t.s->frame_for_field(j - t.j0);
            const int64_t m = t.s->length();
            if (m >= 0) t.end->store(t.j0 + m);
            if (m >= 0 && j - t.j0 >= m) continue;
            under = any ? top : nullptr;
            top = f;
            any = true;
        }
        if (under) below->put_rgb(*under, j);
        return top;
    }

    void build(int g) {
        for (auto& f : fut) f.second.wait();
        fut.clear();
        gen_ = std::max(1, std::min(8, g));
        std::vector<Event> old_events;
        double manual = 0;
        if (tape) {
            std::lock_guard<std::mutex> lk(tape->emu);
            old_events = tape->events;
            manual = deck->manual;
        }
        auto st = std::make_shared<Stream>(
            [this](int64_t j) -> std::shared_ptr<const Chunk> {
                auto fr = on_tape(j);
                auto ch = encode_field(*fr, (int)(j & 1), j);
                composite_path(ch->y, ch->c, j * (int64_t)SPF, false, (float)std::min(1.0, P.comp_in), 5.4, 2.0, nullptr);
                old->put(ch->c, j);
                return ch;
            },
            0);
        decks.clear();
        std::shared_ptr<Tape> tp;
        std::shared_ptr<Deck> dk;
        for (int gg = 1; gg <= gen_; gg++) {
            tp = std::make_shared<Tape>(st, &P, seed, gg);
            tp->last = gg == gen_;
            dk = std::make_shared<Deck>(tp, &P, seed, gg);
            dk->old = old;
            dk->below = below;
            decks.push_back(dk);
            Deck* raw = dk.get();
            Params* pp = &P;
            st = std::make_shared<Stream>(
                [raw, pp](int64_t j) -> std::shared_ptr<const Chunk> {
                    auto pl = raw->play(j);
                    if (pp->comp_in <= 0) return pl;
                    auto ch = std::make_shared<Chunk>(*pl);
                    composite_path(ch->y, ch->c, j * (int64_t)SPF - HSW, false, (float)std::min(1.0, pp->comp_in), 5.4, 2.0, nullptr);
                    return ch;
                },
                -HSW);
        }
        tp->events = old_events;
        dk->manual = manual;
        tape = tp;
        deck = dk;
    }

    void apply() {
        std::vector<std::pair<std::string, int>> qq;
        {
            std::lock_guard<std::mutex> lk(qmu);
            qq.swap(q);
        }
        std::vector<std::shared_ptr<FrameSource>> pd;
        {
            std::lock_guard<std::mutex> lk(tmu);
            pd.swap(pending);
        }
        for (auto& s : pd) {
            const int64_t j0 = (k + pref + 3 + 2 * gen_) & ~(int64_t)1;
            auto end = std::make_shared<std::atomic<int64_t>>(INT64_MAX);
            {
                std::lock_guard<std::mutex> lk(tmu);
                takes.push_back({s, j0, end});
            }
            deck->splice(j0, rng, false, end);
            if (rough && sk.uniform() < 0.3) tape->add_event("mistrack", j0, sk, true);
        }
        for (auto& it : qq) {
            if (it.first == "gen") {
                if (it.second != gen_) build(it.second);
            } else if (it.first == "roll") {
                tv->start_roll(rng);
            } else if (it.first == "splice" || it.first == "over" || it.first == "cut") {
                deck->splice(k + pref + 2, rng, it.first == "cut");
            } else if (it.first == "track+") {
                deck->manual += 0.05;
            } else if (it.first == "track-") {
                deck->manual -= 0.05;
            } else {
                tape->add_event(it.first, k + pref + 2 + rng.integers(3), rng);
            }
        }
    }

    void field() {
        Deck* dk = deck.get();
        static const bool sync = getenv("VCR_SYNC") != nullptr;
        for (int64_t j = k; j <= k + pref + 1; j++)
            if (!fut.count(j) && !(held && held_k == j)) {
                dk->servo_set(j, sv_pos);
                if (sync) {
                    fut[j] = std::async(std::launch::deferred, [dk, j] { return dk->play(j); });
                } else {
                    if (!pool) pool.reset(new Pool(pref + 1));
                    fut[j] = pool->submit([dk, j] { return dk->play(j); });
                }
            }
        auto take = [&](int64_t j) {
            auto it = fut.find(j);
            PROF(17, "wait_field");
            std::shared_ptr<const Chunk> r = it->second.get();
            fut.erase(it);
            return r;
        };
        std::shared_ptr<const Chunk> ch;
        int off = 0;
        if (held && held_k == k) {
            ch = held;
            off = held_off;
        } else {
            ch = take(k);
        }
        std::shared_ptr<const Chunk> nx = take(k + 1);
        servo(ch->env);
        int n = (int)ch->y.size(), n2 = (int)nx->y.size();
        int head = std::min(n2 - n2 % D, 20 * LINE);
        fy.assign(ch->y.begin() + off, ch->y.end());
        fy.insert(fy.end(), nx->y.begin(), nx->y.begin() + head);
        fc.assign(ch->c.begin() + off / D, ch->c.end());
        fc.insert(fc.end(), nx->c.begin(), nx->c.begin() + head / D);
        (void)n;
        nonfinite_ += scrub(fy.data(), fy.size()) + scrub((float*)fc.data(), fc.size() * 2);
        if (overlay) overlay->pass(fy, fc, k * (int64_t)SPF - HSW + off, P.track + dk->manual, sv_pos);
        double es = 0;
        for (size_t i = 0; i < fy.size(); i += 997) es += fy[i];
        last_lvl_ = es / std::max<size_t>(1, fy.size() / 997);
        last_env_ = ch->env;
        {
            int mode = (int)std::lround(P.tv_dec);
            if (mode >= 1) composite_path(fy, fc, tv_pos, mode >= 2, 1.0f, mode >= 2 ? 2.6 : 3.2, 2.0, &tv_hist);
            if (!tv_hist.empty()) nonfinite_ += scrub(tv_hist.data(), tv_hist.size());
            tv_pos += (int64_t)fy.size();
        }
        tv->feed(fy, fc);
        held = nx;
        held_k = k + 1;
        held_off = head;
        k++;
    }

    std::shared_ptr<Overlay> overlay;
    double sv_pos = 0, sv_dir = 1, sv_prev = -1, sv_acc = 0;
    int sv_n = 0, sv_hold = 0;

    bool seek = false, rough = false;
    Rng sk{{(int64_t)std::chrono::system_clock::now().time_since_epoch().count(), 733}};
    int64_t sk_n = 0, sk_at = 0, sk_t0 = 0, sk_t1 = 0;
    int sk_left = 0;
    bool sk_done = false;
    double sk_pos = 0, sk_sum = 0, sk_best = -1, sk_best_pos = 0;
    int sk_cnt = 0;

    bool hunt(float env) {
        if (!seek || P.autotrack <= 0) {
            sk_n = sk_at = 0;
            sk_done = false;
            return false;
        }
        if (sk_done) return false;
        const double knob = P.track + deck->manual;
        if (sk_at == 0) {
            sk_at = (int64_t)(sk.uniform(3, 7) * FR);
            sk_left = 4 + (int)sk.integers(4);
            sk_t1 = 0;
            sk_best = -1;
            sk_pos = knob - sv_pos;
        }
        if (++sk_n < sk_at) return false;
        if (sk_n >= sk_t1) {
            if (sk_cnt > 0 && sk_sum / sk_cnt > sk_best) {
                sk_best = sk_sum / sk_cnt;
                sk_best_pos = sk_pos;
            }
            sk_sum = sk_cnt = 0;
            if (sk_t1 > 0) sk_left--;
            if ((sk_left <= 0 && sk_best > 0.75) || sk_left < -12) {
                sv_pos = knob - sk_best_pos;
                sv_prev = -1;
                sv_acc = 0;
                sv_n = 0;
                sv_hold = 30;
                sk_done = true;
                return true;
            }
            double p = sk_pos;
            while (std::fabs(p - sk_pos) < 0.15) p = sk.uniform(-0.65, 0.65);
            sk_pos = p;
            sk_t0 = sk_n;
            sk_t1 = sk_n + (int64_t)((sk.uniform() < 0.5 ? 0.6 : 0.9) * FR);
        }
        sv_pos += 0.35 * (knob - sk_pos - sv_pos);
        if (env >= 0 && sk_n - sk_t0 > 24) {
            sk_sum += env;
            sk_cnt++;
        }
        return true;
    }

    void servo(float env) {
        if (hunt(env)) return;
        double g = P.autotrack;
        if (g <= 0) {
            sv_pos *= 0.9;
            sv_prev = -1;
            sv_acc = 0;
            sv_n = 0;
            return;
        }
        if (env < 0) return;
        sv_acc += env;
        if (++sv_n < 2) return;
        double m = sv_acc / sv_n;
        sv_acc = 0;
        sv_n = 0;
        if (sv_hold > 0) {
            sv_hold--;
            sv_prev = m;
            return;
        }
        if (sv_prev >= 0 && m < sv_prev - 0.002) sv_dir = -sv_dir;
        double step = g * (0.012 + 0.09 * std::max(0.0, 0.85 - m));
        step *= std::min(1.0, 8.0 * std::max(0.0, 1.0 - m)) * std::min(1.0, 8.0 * std::max(0.0, 1.0 - m));
        sv_prev = m;
        sv_pos = std::max(-1.5, std::min(1.5, sv_pos + sv_dir * step));
        if (m > 0.9) sv_hold = 3;
    }

    static int64_t scrub(float* p, size_t n) {
        int64_t bad = 0;
        for (size_t i = 0; i < n; i++) {
            uint32_t b;
            std::memcpy(&b, p + i, 4);
            if ((b & 0x7f800000u) == 0x7f800000u || std::fabs(p[i]) > 1e4f) {
                p[i] = 0.0f;
                bad++;
            }
        }
        return bad;
    }

    int64_t nonfinite_ = 0;
    double last_lvl_ = 0, last_env_ = 0;
    std::vector<float> fy;
    std::vector<cf> fc;
    std::vector<float> tv_hist;
    int64_t tv_pos = 0;
    std::shared_ptr<const Chunk> held;
    int64_t held_k = 0;
    int held_off = 0;

};

Engine::Engine(std::shared_ptr<FrameSource> src, int gen, uint64_t seed, int preroll)
    : d(new Impl(std::move(src), gen, seed)) {
    prime(preroll);
}

void Engine::prime(int preroll) {
    if (preroll <= 0 || d->k != 0 || d->tv_pos != 0) return;
    if (d->rough) d->tape->add_event("mistrack", -preroll, d->sk, true);
    d->k = -preroll;
    while (d->k < 0) d->field();
}

Engine::~Engine() {
    for (auto& f : d->fut) f.second.wait();
}

Params& Engine::params() { return d->P; }

void Engine::event(const std::string& kind) {
    std::lock_guard<std::mutex> lk(d->qmu);
    d->q.push_back({kind, 0});
}

void Engine::record_over(std::shared_ptr<FrameSource> s) {
    std::lock_guard<std::mutex> lk(d->tmu);
    d->pending.push_back(std::move(s));
}

std::vector<int64_t> Engine::overs() const {
    std::lock_guard<std::mutex> lk(d->tmu);
    std::vector<int64_t> v;
    for (auto& t : d->takes) v.push_back(t.j0);
    return v;
}

int64_t Engine::over_end() const {
    std::lock_guard<std::mutex> lk(d->tmu);
    if (d->takes.empty()) return -1;
    const int64_t e = d->takes.back().end->load();
    return e == INT64_MAX ? -1 : e;
}

void Engine::set_overlay(std::shared_ptr<Overlay> o) { d->overlay = std::move(o); }

void Engine::set_rough_start(bool on) { d->rough = on; }
void Engine::set_seek(bool on) { d->seek = on; }

void Engine::set_gen(int g) {
    std::lock_guard<std::mutex> lk(d->qmu);
    d->q.push_back({"gen", g});
}

int Engine::gen() const { return d->gen_; }

uint64_t Engine::seed() const { return d->seed; }

int64_t Engine::field_index() const { return d->k; }

std::string Engine::diag() const {
    char b[200];
    std::snprintf(b, sizeof b, "lvl %.1f env %.2f bad %lld ", d->last_lvl_, d->last_env_, (long long)d->nonfinite_);
    return std::string(b) + d->tv->diag();
}

std::vector<AudioEvent> Engine::audio_events() {
    std::vector<AudioEvent> out;
    std::lock_guard<std::mutex> lk(d->tape->emu);
    for (const auto& e : d->tape->events) {
        AudioEvent a;
        a.kind = e.kind;
        a.k0 = e.k0;
        a.L = e.L;
        a.sd = e.sd;
        a.w = e.w;
        a.sc = e.sc;
        a.fin = e.fin;
        a.fout = e.fout;
        a.amp = e.amp;
        a.rate = e.rate;
        a.peak = e.peak;
        a.from = e.from;
        out.push_back(a);
    }
    return out;
}

const std::vector<uint8_t>& Engine::next_frame() {
    d->apply();
    d->field();
    d->field();
    return d->tv->frame();
}

}
