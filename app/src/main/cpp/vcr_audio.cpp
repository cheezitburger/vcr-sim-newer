#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <random>
#include <vector>

#include "pocketfft_hdronly.h"
#include "vcr_core.h"

namespace vcr {

namespace {

constexpr int A_SR = 48000;
thread_local double A_V = 33350.0;
constexpr double A_HEAD_MM = 40.0;
constexpr double DRUM_MM = 97.0;
constexpr double A_GAP = 2.0, A_COAT = 2.5, A_D0 = 0.12;

struct R {
    std::mt19937_64 g;
    explicit R(std::initializer_list<int64_t> k) {
        std::seed_seq s(k.begin(), k.end());
        g.seed(s);
    }
    double uni() { return std::uniform_real_distribution<double>(0, 1)(g); }
    double uni(double a, double b) { return a + (b - a) * uni(); }
    double expo(double sc) { return -sc * std::log(1 - uni()); }
    int64_t pois(double lam) {
        if (lam <= 0) return 0;
        return std::poisson_distribution<int64_t>(lam)(g);
    }
    void normals(float* o, size_t n) {
        std::normal_distribution<float> d(0.0f, 1.0f);
        for (size_t i = 0; i < n; i++) o[i] = d(g);
    }
};

inline double ss(double x) {
    x = std::min(1.0, std::max(0.0, x));
    return x * x * (3 - 2 * x);
}

int fast_len(int n) {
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
int fl2(int n) {
    n = fast_len(n);
    while (n & 1) n = fast_len(n + 1);
    return n;
}

using cfl = std::complex<float>;

std::vector<cfl> rfft(const float* x, int len, int N) {
    std::vector<float> b(N, 0.0f);
    std::copy(x, x + std::min(len, N), b.begin());
    std::vector<cfl> X(N / 2 + 1);
    pocketfft::r2c({(size_t)N}, {sizeof(float)}, {sizeof(cfl)}, 0, pocketfft::FORWARD, b.data(), X.data(), 1.0f, 1);
    return X;
}

std::vector<float> irfft(const std::vector<cfl>& X, int N) {
    std::vector<cfl> b(N / 2 + 1, cfl(0, 0));
    std::copy(X.begin(), X.begin() + std::min(X.size(), b.size()), b.begin());
    std::vector<float> y(N);
    pocketfft::c2r({(size_t)N}, {sizeof(cfl)}, {sizeof(float)}, 0, pocketfft::BACKWARD, b.data(), y.data(), 1.0f / N, 1);
    return y;
}

struct Flake {
    double t, du, dp, lift;
};

struct Cont {
    std::string kind;
    double t0 = 0, TL = 1, th = 0, sig = 1, pk = 0, ox = 0, lag = 0, fa[3] = {0, 0, 0}, ff[3] = {1, 1, 1}, fp[3] = {0, 0, 0};
    double fin = 1, fout = 1, amp = 0, prox = 0, ph3[3] = {0, 0, 0}, a = 0, f = 1, ph = 0, from = -1e300;
    double rf = 60, rm[3] = {3, 5, 7}, rq[7] = {0}, rg[2] = {5, 9};
};

void audio_plan(const Params& P, const std::vector<AudioEvent>& events, double dur, int64_t seed, std::vector<Flake>& drops,
                std::vector<Cont>& cont) {
    R r({seed, 4242});
    const double um = 5.8e6 / FS, mm_s = A_V / 1000.0;
    auto flake = [&](double t, R& q) {
        double size = (q.expo(250) + 30) * um;
        drops.push_back({t, size / A_V, std::min(0.95, std::max(0.15, size / 300.0)) * q.uni(0.6, 1.0), size / 25.0});
    };
    int64_t nd = r.pois(P.drop_rate * FR * dur / 12.65);
    for (int64_t i = 0; i < nd; i++) flake(r.uni(0, dur), r);
    for (const auto& ev : events) {
        double t0 = ev.k0 / FR, TL = ev.L / FR;
        R q({ev.sd, 9});
        Cont c;
        c.kind = ev.kind;
        if (ev.from != INT64_MIN) c.from = ev.from / FR;
        if (ev.kind == "dropouts") {
            int64_t m = q.pois(ev.rate * ev.L * (2 / M_PI) / 12.65);
            for (int64_t i = 0; i < m; i++) {
                double u = std::acos(1 - 2 * q.uni()) / M_PI;
                flake(t0 + u * TL + (A_HEAD_MM + q.uni() * DRUM_MM) / mm_s, q);
            }
            c.t0 = t0 + (A_HEAD_MM + 0.5 * DRUM_MM) / mm_s;
            c.TL = TL;
        } else if (ev.kind == "smear") {
            double wid = (P.doc_max + ev.w * P.sm_size + 1 + 24 * P.sm_snow * P.sm_size) / 262.5 * DRUM_MM / mm_s;
            c.t0 = t0;
            c.TL = TL;
            c.th = t0 + TL + A_HEAD_MM / mm_s;
            c.sig = wid / 2.355;
            c.pk = q.uni(5, 12);
            c.ox = q.uni(0.25, 0.5);
            c.lag = q.uni(0.004, 0.012);
            for (auto& v : c.fa) v = q.uni(0.012, 0.03);
            for (auto& v : c.ff) v = q.uni(14, 48);
            for (auto& v : c.fp) v = q.uni(0, TWO_PI);
        } else if (ev.kind == "crease") {
            double prox = std::exp(-std::pow((1 - ev.sc) / 0.15, 2));
            c.t0 = t0 + (A_HEAD_MM + (1 - ev.sc) * DRUM_MM) / mm_s;
            c.TL = TL;
            c.fin = ev.fin;
            c.fout = ev.fout;
            c.amp = ev.amp * (0.06 + 0.94 * prox);
            c.prox = prox;
            for (auto& v : c.ph3) v = q.uni(0, TWO_PI);
        } else if (ev.kind == "mistrack") {
            c.t0 = t0;
            c.TL = TL;
            c.a = std::fabs(ev.peak) * q.uni(0.003, 0.007);
            c.f = q.uni(0.8, 1.6);
            c.ph = q.uni(0, TWO_PI);
        } else {
            continue;
        }
        cont.push_back(c);
    }
    for (size_t i = 0; i < cont.size(); i++) {
        R q({seed, 808, (int64_t)i});
        auto& c = cont[i];
        c.rf = q.uni(45, 120);
        for (auto& v : c.rm) v = q.uni(2.5, 11);
        for (auto& v : c.rq) v = q.uni(0, TWO_PI);
        for (auto& v : c.rg) v = q.uni(3, 17);
    }
    std::sort(drops.begin(), drops.end(), [](const Flake& a, const Flake& b) { return a.t < b.t; });
}

struct Wow {
    double f, a, p;
};

void audio_ctl(const std::vector<double>& t, const std::vector<Cont>& cont, double wf, const std::vector<Wow>& wow, double rip,
               std::vector<double>& dl, std::vector<double>& sp, std::vector<double>& ox, std::vector<double>& rp,
               std::vector<double>& rn) {
    size_t n = t.size();
    dl.assign(n, 0);
    sp.assign(n, 0);
    ox.assign(n, 1);
    rp.assign(n, 0);
    rn.assign(n, 0);
    for (size_t i = 0; i < wow.size(); i++) {
        const auto& w = wow[i];
        for (size_t j = 0; j < n; j++) {
            dl[j] += wf * w.a / (TWO_PI * w.f) * std::sin(TWO_PI * w.f * t[j] + w.p);
            if (i < 4) sp[j] += 0.04 * wf * (1 + std::sin(TWO_PI * (3.1 + 2.7 * i) * t[j] + 2 * w.p));
        }
    }
    std::vector<double> dm(n);
    for (const auto& c : cont) {
        bool has = false;
        double dmmax = 0;
        for (size_t j = 0; j < n; j++) {
            double u = (t[j] - c.t0) / c.TL;
            double on = (u >= 0 && u <= 1 && t[j] >= c.from) ? 1.0 : 0.0;
            double d = 0;
            if (c.kind == "dropouts") {
                d = 0.5 * std::sin(M_PI * std::min(1.0, std::max(0.0, u))) * on;
                has = true;
            } else if (c.kind == "smear") {
                double env = ss(u / 0.12) * ss((1 - u) / 0.2) * on;
                for (int q = 0; q < 3; q++) dl[j] += env * c.fa[q] / (TWO_PI * c.ff[q]) * std::sin(TWO_PI * c.ff[q] * t[j] + c.fp[q]);
                dl[j] -= c.lag * env;
                sp[j] += 0.4 * env;
                double z = (t[j] - c.th) / c.sig;
                double g = std::exp(-0.5 * z * z);
                sp[j] += c.pk * g;
                ox[j] *= 1 - c.ox * g;
                double z3 = (t[j] - c.th) / (3.0 * c.sig);
                d = std::max(std::exp(-0.5 * z3 * z3), 0.45 * env);
                has = true;
            } else if (c.kind == "crease") {
                double env = ss(u / c.fin) * ss((1 - u) / c.fout) * on;
                double fk = (0.5 + 0.5 * std::sin(TWO_PI * 2.9 * t[j] + c.ph3[0])) * (0.5 + 0.5 * std::sin(TWO_PI * 0.83 * t[j] + c.ph3[1]));
                sp[j] += 9.0 * c.amp * env * (0.35 + 0.65 * fk);
                ox[j] *= 1 - 0.55 * c.amp * c.prox * env * fk;
                dl[j] += env * c.amp * 3e-4 * std::sin(TWO_PI * 2.1 * t[j] + c.ph3[2]);
                d = env * (0.3 + 0.7 * std::min(1.0, c.amp)) * (0.4 + 0.6 * fk);
                has = true;
            } else if (c.kind == "mistrack") {
                double env = ss(u / 0.3) * ss((1 - u) / 0.3) * on;
                dl[j] += env * c.a / (TWO_PI * c.f) * std::sin(TWO_PI * c.f * t[j] + c.ph);
                d = 0.6 * env;
                has = true;
            }
            dm[j] = d;
            dmmax = std::max(dmmax, d);
        }
        if (rip > 0 && has && dmmax > 1e-3) {
            for (size_t j = 0; j < n; j++) {
                double ph = c.rf * t[j];
                for (int q = 0; q < 3; q++) ph += 0.45 * c.rf / (TWO_PI * c.rm[q]) * std::sin(TWO_PI * c.rm[q] * t[j] + c.rq[q]);
                double saw = ph - std::floor(ph);
                double s2 = 1.618 * ph + 0.3;
                double saw2 = s2 - std::floor(s2);
                double gt = (std::sin(TWO_PI * c.rg[0] * t[j] + c.rq[3]) + std::sin(TWO_PI * c.rg[1] * t[j] + c.rq[4]) > -0.5) ? 1.0 : 0.2;
                double a = std::min(1.6, 2.0 * rip * dm[j]) * gt;
                double slip = saw > 0.62 ? 1.0 : 0.0;
                dl[j] += a * (0.0026 * (saw - 0.5) + 0.0009 * (saw2 - 0.5));
                sp[j] += a * 10.0 * slip;
                ox[j] *= 1 - 0.92 * std::min(1.0, a) * slip;
                rp[j] += a;
                rn[j] += a * (slip + 0.5 * (saw2 > 0.8 ? 1.0 : 0.0));
            }
        }
    }
}

std::vector<float> audio_alc(const std::vector<float>& x) {
    const int hop = 240;
    int n = (int)x.size(), nb = n / hop + 1;
    std::vector<double> pk(nb, 0.0);
    for (int i = 0; i < n; i++) pk[i / hop] = std::max(pk[i / hop], (double)std::fabs(x[i]));
    double rel = std::exp(-hop / (A_SR * 1.8));
    double e = 0;
    for (int i = 0; i < std::min(nb, 400); i++) e = std::max(e, pk[i]);
    std::vector<double> g(nb), gs(nb);
    for (int i = 0; i < nb; i++) {
        double v = pk[i];
        e = v > e ? v : e * rel;
        g[i] = std::min(2.5, 0.6 / std::max(e, 1e-4));
    }
    int rr = (int)(4.0 * 2.0 + 0.5);
    std::vector<double> w(2 * rr + 1);
    double sw = 0;
    for (int k = -rr; k <= rr; k++) sw += (w[k + rr] = std::exp(-0.5 * (k / 2.0) * (k / 2.0)));
    for (auto& v : w) v /= sw;
    for (int i = 0; i < nb; i++) {
        double acc = 0;
        for (int k = -rr; k <= rr; k++) {
            int j = i + k;
            while (j < 0 || j >= nb) {
                if (j < 0) j = -j - 1;
                if (j >= nb) j = 2 * nb - j - 1;
            }
            acc += w[k + rr] * g[j];
        }
        gs[i] = acc;
    }
    std::vector<float> out(n);
    for (int i = 0; i < n; i++) {
        double p = (i - hop / 2.0) / hop;
        double gv;
        if (p <= 0)
            gv = gs[0];
        else if (p >= nb - 1)
            gv = gs[nb - 1];
        else {
            int k = (int)p;
            double f = p - k;
            gv = gs[k] * (1 - f) + gs[k + 1] * f;
        }
        out[i] = (float)(x[i] * gv);
    }
    return out;
}

void audio_eq(double f, double d0, double& loss, double& eq) {
    double xs = A_GAP * f / A_V;
    double gap = xs == 0 ? 1.0 : std::fabs(std::sin(M_PI * xs) / (M_PI * xs));
    double kk = std::max(TWO_PI * A_COAT * f / A_V, 1e-9);
    loss = std::max(gap * (1 - std::exp(-kk)) / kk * std::exp(-TWO_PI * d0 * f / A_V), 1e-4);
    eq = std::min(1.0 / loss, 5.0);
}

}

std::vector<float> vcr_audio(const std::vector<float>& xin, const Params& P, const std::vector<AudioEvent>& events, int gen,
                             uint64_t seed, const std::function<void(float)>& progress) {
    std::vector<float> x = xin;
    int n = (int)x.size();
    if (n == 0) return x;
    const double sfa = speed_geom(P).sf;
    A_V = 33350.0 / std::pow(sfa, 0.65);
    double dur = (double)n / A_SR;
    double nf = std::pow(P.head_noise / 0.012, 0.7);
    double wf = std::pow(std::max(P.jitter, 0.0) / 0.10, 1.5) * std::max(P.a_wow, 0.0) * std::pow(sfa, 0.7);
    double d0 = A_D0 + 0.25 * std::max(0.0, nf - 1);
    nf = std::max(nf * P.a_hiss, 1e-3);
    double npart = 2.5e4 / (nf * nf);
    double drive = std::max(P.a_drive, 0.05);
    const int B = 20 * A_SR, mg = A_SR / 2;
    double fc[16];
    for (int i = 0; i < 16; i++) fc[i] = 80.0 * std::pow(2.0, i / 2.0);
    int nblocks = (n + B - 1) / B;
    for (int g = 1; g <= gen; g++) {
        R rg({(int64_t)seed, g, 606});
        std::vector<Wow> wow = {{0.55, 0.0010, 0}, {1.3, 0.0006, 0}, {4.7, 0.0005, 0}, {9.4, 0.0004, 0}};
        for (int i = 0; i < 10; i++) wow.push_back({rg.uni(12, 70), 0.00025, 0});
        for (auto& w : wow) w.p = rg.uni(0, TWO_PI);
        std::vector<Flake> drops;
        std::vector<Cont> cont;
        static const std::vector<AudioEvent> none;
        audio_plan(P, g == gen ? events : none, dur, (int64_t)seed + 31 * g, drops, cont);
        std::vector<float> xa = audio_alc(x);
        std::vector<float> xp((size_t)mg + n + mg + B, 0.0f);
        std::copy(xa.begin(), xa.end(), xp.begin() + mg);
        std::vector<float> out(n);
        for (int b = 0; b < nblocks; b++) {
            int s0 = b * B, s1 = std::min(n, s0 + B);
            int L = s1 - s0 + 2 * mg;
            int N = fl2(L), N2 = 2 * N;
            R rb({(int64_t)seed, g, 77, b});
            auto X1 = rfft(xp.data() + s0, L, N);
            for (int i = 0; i <= N / 2; i++) {
                double lo, eq;
                audio_eq((double)i * A_SR / N, d0, lo, eq);
                X1[i] *= (float)std::pow(eq, 0.4);
            }
            std::vector<cfl> X(N + 1, cfl(0, 0));
            std::copy(X1.begin(), X1.end(), X.begin());
            std::vector<float> h = irfft(X, N2);
            for (auto& v : h) v *= (float)(2.0 * drive);
            std::vector<float> nz(N2);
            rb.normals(nz.data(), N2);
            double a = std::exp(-TWO_PI * 300.0 / (2 * A_SR));
            double dsc = 0.015 * nf / std::sqrt((1 - a) / (1 + a));
            std::vector<float> nz2(N2);
            rb.normals(nz2.data(), N2);
            std::vector<float> M(N2);
            double acc = 0;
            for (int i = 0; i < N2; i++) {
                acc = (1 - a) * nz[i] + a * acc;
                double m = std::tanh((double)h[i]);
                M[i] = (float)(m * (1 + acc * dsc) + std::sqrt(std::min(1.0, std::max(0.0, 1 - m * m)) / npart) * nz2[i]);
            }
            double tA = (double)(s0 - mg) / A_SR;
            double tEnd = tA + (N2 - 1) / (2.0 * A_SR);
            std::vector<double> tc;
            for (double tt = tA; tt < tEnd + 2e-3; tt += 5e-4) tc.push_back(tt);
            std::vector<double> cdl, csp, cox, crp, crn;
            audio_ctl(tc, cont, wf, wow, P.a_rip, cdl, csp, cox, crp, crn);
            std::vector<float> dl(N2), sp(N2), ox(N2), rp(N2), rn(N2);
            for (int i = 0; i < N2; i++) {
                double p = (i / (2.0 * A_SR)) / 5e-4;
                int k = std::min((int)p, (int)tc.size() - 2);
                double f = p - k;
                dl[i] = (float)(cdl[k] * (1 - f) + cdl[k + 1] * f);
                sp[i] = (float)(csp[k] * (1 - f) + csp[k + 1] * f);
                ox[i] = (float)(cox[k] * (1 - f) + cox[k + 1] * f);
                rp[i] = (float)(crp[k] * (1 - f) + crp[k + 1] * f);
                rn[i] = (float)(crn[k] * (1 - f) + crn[k + 1] * f);
            }
            for (const auto& d : drops) {
                if (d.t < tA - 0.1 || d.t > tEnd + 0.1) continue;
                int w = std::max(6, (int)(d.du * 2 * A_SR));
                for (int pass = 0; pass < 2; pass++) {
                    int ww = pass == 0 ? w : 4 * w;
                    double amt = pass == 0 ? -d.dp : d.lift;
                    int j0 = (int)((d.t - tA) * 2 * A_SR) - ww / 2;
                    int k0 = std::max(0, j0), k1 = std::min(N2, j0 + ww);
                    for (int kx = k0; kx < k1; kx++) {
                        int idx = kx - j0;
                        double win = ww > 1 ? 0.5 - 0.5 * std::cos(TWO_PI * idx / (ww - 1)) : 1.0;
                        if (amt < 0)
                            ox[kx] *= (float)(1 + amt * win);
                        else
                            sp[kx] += (float)(amt * win);
                    }
                }
            }
            for (int i = 0; i < N2; i++) M[i] *= ox[i];
            std::vector<float> Mw(N2);
            for (int i = 0; i < N2; i++) {
                double pos = std::min((double)N2 - 2, std::max(0.0, i + dl[i] * (2.0 * A_SR)));
                int ip = (int)pos;
                float fr = (float)(pos - ip);
                Mw[i] = M[ip] * (1 - fr) + M[ip + 1] * fr;
            }
            std::vector<float> H2(N + 1), Hn(N + 1);
            for (int i = 0; i <= N; i++) {
                double f2 = (double)i * (2.0 * A_SR) / N2;
                double lo, eq;
                audio_eq(f2, d0, lo, eq);
                double hp = (f2 / 45.0) * (f2 / 45.0) / std::sqrt(1 + std::pow(f2 / 45.0, 4));
                Hn[i] = (float)(std::pow(eq, 0.6) * hp);
                H2[i] = (float)(lo * std::exp(-TWO_PI * 2.0 * P.a_muffle * f2 / A_V) * Hn[i]);
            }
            auto F = rfft(Mw.data(), N2, N2);
            for (int i = 0; i <= N; i++) F[i] *= H2[i];
            float spmax = 0;
            for (float v : sp) spmax = std::max(spmax, v);
            std::vector<float> y(N2, 0.0f);
            if (spmax < 0.02f) {
                y = irfft(F, N2);
            } else {
                std::vector<cfl> Fk(N + 1);
                for (int k = 0; k < 16; k++) {
                    bool any = false;
                    for (int i = 0; i <= N; i++) {
                        double f2 = (double)i * (2.0 * A_SR) / N2;
                        double lf = std::log2(std::max(f2, 1e-3) / fc[0]) * 2.0;
                        double wk = std::min(1.0, std::max(0.0, 1 - std::fabs(lf - k)));
                        if (k == 0 && lf < 0) wk = 1.0;
                        if (k == 15 && lf > k) wk = 1.0;
                        Fk[i] = F[i] * (float)wk;
                        any |= wk > 0;
                    }
                    if (!any) continue;
                    auto yk = irfft(Fk, N2);
                    float kf = (float)(-TWO_PI * fc[k] / A_V);
                    for (int i = 0; i < N2; i++) y[i] += yk[i] * std::exp(kf * sp[i]);
                }
            }
            {
                std::vector<float> wn(N2);
                rb.normals(wn.data(), N2);
                auto W = rfft(wn.data(), N2, N2);
                for (int i = 0; i <= N; i++) W[i] *= Hn[i];
                auto wy = irfft(W, N2);
                for (int i = 0; i < N2; i++) y[i] += wy[i] * (float)(0.0006 * nf);
            }
            for (int i = 0; i < N2; i++) {
                double t = tA + i / (2.0 * A_SR);
                double fp_ = t * FR - std::floor(t * FR);
                y[i] += (float)(0.0012 * std::sin(TWO_PI * 60 * t) + 0.0006 * std::sin(TWO_PI * 120 * t + 1.0) +
                                0.0009 * std::sin(TWO_PI * 180 * t + 2.2) + 0.0005 * std::exp(-fp_ * 40.0) +
                                rp[i] * (0.5 * std::exp(-fp_ * 12.0) - 0.04 + 0.1 * (2.0 * fp_ - 1.0)));
            }
            float rnmax = 0;
            for (float v : rn) rnmax = std::max(rnmax, v);
            if (rnmax > 1e-4f) {
                std::vector<float> wn(N2);
                rb.normals(wn.data(), N2);
                for (int i = 0; i < N2; i++) wn[i] *= rn[i];
                auto W = rfft(wn.data(), N2, N2);
                for (int i = 0; i <= N; i++) W[i] *= Hn[i];
                auto wy = irfft(W, N2);
                for (int i = 0; i < N2; i++) y[i] += wy[i] * 0.06f;
            }
            if (drive > 1) {
                float dv = (float)std::pow(drive, 0.35);
                for (auto& v : y) v /= dv;
            }
            auto Y = rfft(y.data(), N2, N2);
            Y.resize(N / 2 + 1);
            auto o = irfft(Y, N);
            for (int i = 0; i < s1 - s0; i++) out[s0 + i] = (float)(std::tanh(o[mg + i] * 0.5 * (0.7 / 0.6) * 1.1) / 1.1);
            if (progress) progress((float)((g - 1) * nblocks + b + 1) / (gen * nblocks));
        }
        x.swap(out);
    }
    return x;
}

void over_audio(std::vector<float>& x, const std::vector<float>& take, double t0, double len, const Params& P) {
    const double R = 48000;
    const size_t a = (size_t)std::max(0.0, t0 * R), n = (size_t)std::max(0.0, len * R), b = a + n;
    const size_t e = b + (size_t)((P.ov_dist + 96.3) * speed_geom(P).sf / 33.35 * R);
    if (x.size() < b) x.resize(b, 0.0f);
    for (size_t i = a; i < b; i++) {
        const float g = std::min(1.0f, std::min(i - a, b - 1 - i) / 240.0f);
        x[i] = i - a < take.size() ? g * take[i - a] : 0.0f;
    }
    for (size_t i = b; i < std::min(e, x.size()); i++) x[i] = 0.0f;
}

}
