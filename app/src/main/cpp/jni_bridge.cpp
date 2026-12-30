#include <atomic>
#include <jni.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <unwind.h>

#include <chrono>
#include <exception>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "vcr_core.h"

using namespace vcr;

namespace {

class JavaSource : public FrameSource {
public:
    JavaSource() { blank_ = std::make_shared<std::vector<uint8_t>>((size_t)W * H * 3, 0); }

    std::shared_ptr<const std::vector<uint8_t>> frame_for_field(int64_t j) override {
        double t = j / (2 * FPS);
        std::unique_lock<std::mutex> lk(mu_);
        if (live_) {
            cv_.wait(lk, [&] { return closed_ || !frames_.empty(); });
            if (frames_.empty()) return blank_;
            double newest = frames_.rbegin()->first;
            if (!live_init_) {
                live_off_ = newest - t;
                live_init_ = true;
            }
            double want = t + live_off_;
            if (newest - want > 0.2) {
                live_off_ += newest - want - 0.05;
                want = t + live_off_;
                skips_++;
            }
            cv_.wait_for(lk, std::chrono::milliseconds(250), [&] { return closed_ || frames_.rbegin()->first >= want - 1e-4; });
            if (frames_.empty()) return blank_;
            auto it = frames_.upper_bound(want + 1e-4);
            if (it != frames_.begin()) --it;
            return it->second;
        }
        if (t > last_req_) {
            last_req_ = t;
            cv_.notify_all();
        }
        cv_.wait(lk, [&] { return closed_ || eof_ || (!frames_.empty() && frames_.rbegin()->first > t + 1e-6); });
        if (frames_.empty()) return blank_;
        auto it = frames_.upper_bound(t + 1e-6);
        if (it != frames_.begin()) --it;
        return it->second;
    }

    struct Stamp {
        int x = 0, y = 0, w = 0, h = 0;
        std::vector<uint8_t> px;
    };
    std::mutex smu_;
    std::shared_ptr<const Stamp> stamp_;

    void set_stamp(std::shared_ptr<const Stamp> s) {
        std::lock_guard<std::mutex> lk(smu_);
        stamp_ = std::move(s);
    }

    void burn(std::vector<uint8_t>& f) {
        std::shared_ptr<const Stamp> s;
        {
            std::lock_guard<std::mutex> lk(smu_);
            s = stamp_;
        }
        if (!s || f.size() < (size_t)W * H * 3) return;
        for (int j = 0; j < s->h; j++) {
            int yy = s->y + j;
            if (yy < 0 || yy >= H) continue;
            const uint8_t* q = s->px.data() + (size_t)j * s->w * 4;
            uint8_t* d = f.data() + ((size_t)yy * W + s->x) * 3;
            for (int i = 0; i < s->w; i++, q += 4, d += 3) {
                int xx = s->x + i;
                int a = q[3];
                if (a == 0 || xx < 0 || xx >= W) continue;
                d[0] = (uint8_t)((d[0] * (255 - a) + q[0] * a + 127) / 255);
                d[1] = (uint8_t)((d[1] * (255 - a) + q[1] * a + 127) / 255);
                d[2] = (uint8_t)((d[2] * (255 - a) + q[2] * a + 127) / 255);
            }
        }
    }

    bool push(double pts, std::shared_ptr<std::vector<uint8_t>> f) {
        if (f) {
            burn(*f);
            double a = 0;
            int n = 0;
            for (size_t i = 0; i < f->size(); i += 4099, n++) a += (*f)[i];
            lvl_ = n ? a / n : 0;
        }
        std::unique_lock<std::mutex> lk(mu_);
        if (live_) {
            if (closed_) return false;
            frames_[pts] = std::move(f);
            pushed_++;
            while (frames_.size() > 2 && frames_.begin()->first < pts - 0.6) frames_.erase(frames_.begin());
            cv_.notify_all();
            return true;
        }
        cv_.wait(lk, [&] { return closed_ || pts < last_req_ + 0.35; });
        if (closed_) return false;
        if (last_pts_ >= 0 && pts > last_pts_) step_ = std::min(0.2, pts - last_pts_);
        last_pts_ = std::max(last_pts_, pts);
        frames_[pts] = std::move(f);
        while (frames_.size() > 2) {
            auto it = frames_.begin();
            auto nx = std::next(it);
            if (nx->first < last_req_ - 0.3)
                frames_.erase(it);
            else
                break;
        }
        cv_.notify_all();
        return true;
    }

    void set_live(bool on) {
        std::lock_guard<std::mutex> lk(mu_);
        live_ = on;
    }

    void end() {
        std::lock_guard<std::mutex> lk(mu_);
        eof_ = true;
        len_ = std::max<int64_t>(1, (int64_t)std::ceil((last_pts_ + step_) * 2 * FPS));
        cv_.notify_all();
    }

    int64_t length() const override { return len_; }

    void close() {
        std::lock_guard<std::mutex> lk(mu_);
        closed_ = true;
        cv_.notify_all();
    }

    void stats(int64_t& pushed, int64_t& skips) {
        std::lock_guard<std::mutex> lk(mu_);
        pushed = pushed_;
        skips = skips_;
    }

    std::atomic<double> lvl_{-1};

    std::shared_ptr<std::vector<uint8_t>> buffer() {
        std::lock_guard<std::mutex> lk(pool_mu_);
        for (auto& b : pool_)
            if (b.use_count() == 1) return b;
        if (pool_.size() < 64) {
            pool_.push_back(std::make_shared<std::vector<uint8_t>>((size_t)W * H * 3, 0));
            return pool_.back();
        }
        return std::make_shared<std::vector<uint8_t>>((size_t)W * H * 3, 0);
    }

private:
    std::mutex mu_, pool_mu_;
    std::condition_variable cv_;
    std::map<double, std::shared_ptr<const std::vector<uint8_t>>> frames_;
    std::vector<std::shared_ptr<std::vector<uint8_t>>> pool_;
    bool eof_ = false, closed_ = false, live_ = false, live_init_ = false;
    double live_off_ = 0;
    double last_req_ = -1e9, last_pts_ = -1, step_ = 1 / 30.0;
    std::atomic<int64_t> len_{-1};
    int64_t pushed_ = 0, skips_ = 0;
    std::shared_ptr<const std::vector<uint8_t>> blank_;
};

char g_crash_path[512] = {0};
char g_crumb[256] = {0};

void crumb(const char* s) {
    strncpy(g_crumb, s, sizeof(g_crumb) - 1);
}

void wr(int fd, const char* s) {
    if (s) write(fd, s, strlen(s));
}

void wr_hex(int fd, uintptr_t v) {
    char b[19];
    b[0] = '0';
    b[1] = 'x';
    for (int i = 0; i < 16; i++) b[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 15];
    b[18] = 0;
    wr(fd, b);
}

struct BtState {
    uintptr_t pcs[32];
    int n;
};

_Unwind_Reason_Code bt_cb(struct _Unwind_Context* ctx, void* arg) {
    BtState* st = (BtState*)arg;
    uintptr_t pc = _Unwind_GetIP(ctx);
    if (pc && st->n < 32) st->pcs[st->n++] = pc;
    return st->n < 32 ? _URC_NO_REASON : _URC_END_OF_STACK;
}

void dump(const char* what, const char* detail) {
    if (!g_crash_path[0]) return;
    int fd = open(g_crash_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    wr(fd, "native crash: ");
    wr(fd, what);
    wr(fd, "\n");
    if (detail) {
        wr(fd, detail);
        wr(fd, "\n");
    }
    wr(fd, "last step: ");
    wr(fd, g_crumb);
    wr(fd, "\n");
    BtState st{{0}, 0};
    _Unwind_Backtrace(bt_cb, &st);
    for (int i = 0; i < st.n; i++) {
        Dl_info di;
        wr(fd, "  ");
        if (dladdr((void*)st.pcs[i], &di) && di.dli_fname) {
            const char* f = strrchr(di.dli_fname, '/');
            wr(fd, f ? f + 1 : di.dli_fname);
            wr(fd, " +");
            wr_hex(fd, st.pcs[i] - (uintptr_t)di.dli_fbase);
            if (di.dli_sname) {
                wr(fd, " ");
                wr(fd, di.dli_sname);
            }
        } else {
            wr_hex(fd, st.pcs[i]);
        }
        wr(fd, "\n");
    }
    close(fd);
}

struct sigaction g_old[32];

void on_signal(int sig, siginfo_t* si, void* uc) {
    const char* name = sig == SIGSEGV ? "SIGSEGV (bad memory access)" : sig == SIGABRT ? "SIGABRT (abort)" : sig == SIGBUS ? "SIGBUS" : sig == SIGFPE ? "SIGFPE" : sig == SIGILL ? "SIGILL (bad instruction)" : "signal";
    dump(name, nullptr);
    sigaction(sig, &g_old[sig], nullptr);
    raise(sig);
}

void on_terminate() {
    const char* msg = "unknown exception";
    std::string m;
    if (auto e = std::current_exception()) {
        try {
            std::rethrow_exception(e);
        } catch (const std::exception& ex) {
            m = ex.what();
            msg = m.c_str();
        } catch (...) {
        }
    }
    dump("uncaught c++ exception", msg);
    abort();
}

struct Holder {
    std::shared_ptr<JavaSource> src = std::make_shared<JavaSource>();
    std::unique_ptr<Engine> eng;
    std::mutex fmu;
    std::vector<uint8_t> bgr = std::vector<uint8_t>((size_t)W * H * 3, 0);
};

Holder* H_(jlong h) { return reinterpret_cast<Holder*>(h); }

std::string jstr(JNIEnv* env, jstring s) {
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string r(c);
    env->ReleaseStringUTFChars(s, c);
    return r;
}

inline float clamp255(float v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

}

#define GUARD_BEGIN try {
#define GUARD_END(ret)                                                       \
    }                                                                        \
    catch (const std::exception& ex) {                                       \
        env->ThrowNew(env->FindClass("java/lang/RuntimeException"), ex.what()); \
    }                                                                        \
    catch (...) {                                                            \
        env->ThrowNew(env->FindClass("java/lang/RuntimeException"), "native error"); \
    }                                                                        \
    return ret;

extern "C" {

JNIEXPORT void JNICALL Java_com_vcrsim_app_Native_init(JNIEnv* env, jclass, jstring crashPath) {
    std::string p = jstr(env, crashPath);
    strncpy(g_crash_path, p.c_str(), sizeof(g_crash_path) - 1);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (int sig : {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL}) sigaction(sig, &sa, &g_old[sig]);
    std::set_terminate(on_terminate);
}

JNIEXPORT void JNICALL Java_com_vcrsim_app_Native_crumb(JNIEnv* env, jclass, jstring s) { crumb(jstr(env, s).c_str()); }

JNIEXPORT jlong JNICALL Java_com_vcrsim_app_Native_create(JNIEnv*, jclass) { return reinterpret_cast<jlong>(new Holder()); }

JNIEXPORT void JNICALL Java_com_vcrsim_app_Native_start(JNIEnv* env, jclass, jlong h, jint gen, jlong seed, jobjectArray keys,
                                                        jdoubleArray vals) {
    GUARD_BEGIN
    crumb("engine start");
    Holder* o = H_(h);
    std::unique_ptr<Engine> e(new Engine(o->src, gen, (uint64_t)seed, 0));
    if (keys && vals) {
        jsize n = std::min(env->GetArrayLength(keys), env->GetArrayLength(vals));
        std::vector<jdouble> v(n);
        if (n > 0) env->GetDoubleArrayRegion(vals, 0, n, v.data());
        for (jsize i = 0; i < n; i++) {
            jstring ks = (jstring)env->GetObjectArrayElement(keys, i);
            e->params().set(jstr(env, ks), v[i]);
            env->DeleteLocalRef(ks);
        }
    }
    e->prime();
    o->eng = std::move(e);
    crumb("engine running");
    GUARD_END()
}

JNIEXPORT void JNICALL Java_com_vcrsim_app_Native_closeSource(JNIEnv*, jclass, jlong h) { H_(h)->src->close(); }

JNIEXPORT void JNICALL Java_com_vcrsim_app_Native_destroy(JNIEnv*, jclass, jlong h) {
    Holder* o = H_(h);
    o->src->close();
    o->eng.reset();
    delete o;
}

JNIEXPORT void JNICALL Java_com_vcrsim_app_Native_endOfStream(JNIEnv*, jclass, jlong h) { H_(h)->src->end(); }

JNIEXPORT void JNICALL Java_com_vcrsim_app_Native_setLive(JNIEnv*, jclass, jlong h, jboolean on) { H_(h)->src->set_live(on == JNI_TRUE); }

JNIEXPORT jlongArray JNICALL Java_com_vcrsim_app_Native_liveStats(JNIEnv* env, jclass, jlong h) {
    int64_t p = 0, sk = 0;
    H_(h)->src->stats(p, sk);
    jlong v[2] = {(jlong)p, (jlong)sk};
    jlongArray arr = env->NewLongArray(2);
    env->SetLongArrayRegion(arr, 0, 2, v);
    return arr;
}

JNIEXPORT jstring JNICALL Java_com_vcrsim_app_Native_diag(JNIEnv* env, jclass, jlong h) {
    Holder* o = H_(h);
    char b[64];
    std::snprintf(b, sizeof b, "src %.0f ", o->src ? o->src->lvl_.load() : -1.0);
    std::string s = b;
    if (o->eng) s += o->eng->diag();
    return env->NewStringUTF(s.c_str());
}

JNIEXPORT jlong JNICALL Java_com_vcrsim_app_Native_fieldIndex(JNIEnv*, jclass, jlong h) {
    Holder* o = H_(h);
    return o->eng ? (jlong)o->eng->field_index() : 0;
}

JNIEXPORT jboolean JNICALL Java_com_vcrsim_app_Native_pushYUV(JNIEnv* env, jclass, jlong h, jobject yb, jobject ub, jobject vb, jint yRow,
                                                             jint uvRow, jint uvPix, jint cl, jint ct, jint cr, jint cb, jint rot,
                                                             jint mode, jboolean hd, jdouble pts) {
    GUARD_BEGIN
    const uint8_t* Y = (const uint8_t*)env->GetDirectBufferAddress(yb);
    const uint8_t* U = (const uint8_t*)env->GetDirectBufferAddress(ub);
    const uint8_t* V = (const uint8_t*)env->GetDirectBufferAddress(vb);
    jlong ycap = env->GetDirectBufferCapacity(yb), ucap = env->GetDirectBufferCapacity(ub), vcap = env->GetDirectBufferCapacity(vb);
    if (!Y || !U || !V) return JNI_FALSE;
    int cw = cr - cl, ch = cb - ct;
    if (cw <= 0 || ch <= 0) return JNI_FALSE;
    rot = ((rot % 360) + 360) % 360;
    bool sw = rot == 90 || rot == 270;
    double dw = sw ? ch : cw, dh = sw ? cw : ch;
    double rx = 0, ry = 0, rw = W, rh = H;
    if (mode != 0) {
        double A = dw / dh, F = 4.0 / 3.0;
        if ((A > F) == (mode == 1)) {
            rh = H * F / A;
            ry = (H - rh) / 2;
        } else {
            rw = W * A / F;
            rx = (W - rw) / 2;
        }
    }
    int kr, kgu, kgv, kb;
    if (hd) {
        kr = 7345;
        kgu = 872;
        kgv = 2183;
        kb = 8651;
    } else {
        kr = 6537;
        kgu = 1606;
        kgv = 3330;
        kb = 8262;
    }
    Holder* o = H_(h);
    auto f = o->src->buffer();
    int nsx = std::max(1, std::min(4, (int)std::ceil(dw / rw))), nsy = std::max(1, std::min(4, (int)std::ceil(dh / rh)));
    int x0 = std::max(0, (int)std::ceil(rx - 0.5)), x1 = std::min(W - 1, (int)std::floor(rx + rw - 0.5));
    int y0 = std::max(0, (int)std::ceil(ry - 0.5)), y1 = std::min(H - 1, (int)std::floor(ry + rh - 0.5));
    if (x0 > 0 || y0 > 0 || x1 < W - 1 || y1 < H - 1) std::fill(f->begin(), f->end(), 0);
    int nx = x1 - x0 + 1, ny = y1 - y0 + 1;
    if (nx <= 0 || ny <= 0) return o->src->push(pts, f) ? JNI_TRUE : JNI_FALSE;
    std::vector<int> A1((size_t)nx * nsx), A2((size_t)ny * nsy), C1u(nx), C2u(ny);
    auto srcx = [&](double t) { return std::min(cw - 1, std::max(0, (int)(t * cw))) + cl; };
    auto srcy = [&](double t) { return std::min(ch - 1, std::max(0, (int)(t * ch))) + ct; };
    int64_t maxY = 0, maxC = 0;
    for (int i = 0; i < nx; i++) {
        for (int b = 0; b < nsx; b++) {
            double u = (x0 + i - rx + (b + 0.5) / nsx) / rw;
            int v;
            if (rot == 0) v = srcx(u);
            else if (rot == 180) v = srcx(1 - u);
            else if (rot == 90) v = srcy(1 - u) * yRow;
            else v = srcy(u) * yRow;
            A1[(size_t)i * nsx + b] = v;
        }
        double u = (x0 + i - rx + 0.5) / rw;
        if (rot == 0) C1u[i] = (srcx(u) / 2) * uvPix;
        else if (rot == 180) C1u[i] = (srcx(1 - u) / 2) * uvPix;
        else if (rot == 90) C1u[i] = (srcy(1 - u) / 2) * uvRow;
        else C1u[i] = (srcy(u) / 2) * uvRow;
    }
    for (int i = 0; i < ny; i++) {
        for (int a = 0; a < nsy; a++) {
            double v = (y0 + i - ry + (a + 0.5) / nsy) / rh;
            int w;
            if (rot == 0) w = srcy(v) * yRow;
            else if (rot == 180) w = srcy(1 - v) * yRow;
            else if (rot == 90) w = srcx(v);
            else w = srcx(1 - v);
            A2[(size_t)i * nsy + a] = w;
        }
        double v = (y0 + i - ry + 0.5) / rh;
        if (rot == 0) C2u[i] = (srcy(v) / 2) * uvRow;
        else if (rot == 180) C2u[i] = (srcy(1 - v) / 2) * uvRow;
        else if (rot == 90) C2u[i] = (srcx(v) / 2) * uvPix;
        else C2u[i] = (srcx(1 - v) / 2) * uvPix;
    }
    {
        int m1 = 0, m2 = 0, c1 = 0, c2 = 0;
        for (int v : A1) m1 = std::max(m1, v);
        for (int v : A2) m2 = std::max(m2, v);
        for (int v : C1u) c1 = std::max(c1, v);
        for (int v : C2u) c2 = std::max(c2, v);
        maxY = (int64_t)m1 + m2;
        maxC = (int64_t)c1 + c2;
    }
    if (maxY >= ycap || maxC >= ucap || maxC >= vcap) return JNI_FALSE;
    const int ns = nsx * nsy;
    const int rnd = ns / 2;
    for (int i = 0; i < ny; i++) {
        uint8_t* row = f->data() + ((size_t)(y0 + i) * W + x0) * 3;
        const int* a2 = &A2[(size_t)i * nsy];
        const int c2 = C2u[i];
        for (int k = 0; k < nx; k++) {
            const int* a1 = &A1[(size_t)k * nsx];
            int ys = 0;
            for (int a = 0; a < nsy; a++) {
                const uint8_t* yr = Y + a2[a];
                for (int b = 0; b < nsx; b++) ys += yr[a1[b]];
            }
            int yy = ((ys + rnd) / ns - 16) * 4769;
            int ci = C1u[k] + c2;
            int uu = U[ci] - 128, vv = V[ci] - 128;
            int R = (yy + kr * vv + 2048) >> 12;
            int G = (yy - kgu * uu - kgv * vv + 2048) >> 12;
            int B = (yy + kb * uu + 2048) >> 12;
            row[k * 3] = (uint8_t)(R < 0 ? 0 : (R > 255 ? 255 : R));
            row[k * 3 + 1] = (uint8_t)(G < 0 ? 0 : (G > 255 ? 255 : G));
            row[k * 3 + 2] = (uint8_t)(B < 0 ? 0 : (B > 255 ? 255 : B));
        }
    }
    return o->src->push(pts, f) ? JNI_TRUE : JNI_FALSE;
    GUARD_END(JNI_FALSE)
}

JNIEXPORT void JNICALL Java_com_vcrsim_app_Native_nextFrame(JNIEnv* env, jclass, jlong h, jintArray argb) {
    GUARD_BEGIN
    Holder* o = H_(h);
    if (!o->eng) return;
    const auto& img = o->eng->next_frame();
    {
        std::lock_guard<std::mutex> lk(o->fmu);
        o->bgr = img;
    }
    if (argb && env->GetArrayLength(argb) >= W * H) {
        jint* px = (jint*)env->GetPrimitiveArrayCritical(argb, nullptr);
        if (px) {
            const uint8_t* s = img.data();
            for (int i = 0; i < W * H; i++) px[i] = (jint)(0xFF000000u | ((uint32_t)s[i * 3 + 2] << 16) | ((uint32_t)s[i * 3 + 1] << 8) | s[i * 3]);
            env->ReleasePrimitiveArrayCritical(argb, px, 0);
        }
    }
    GUARD_END()
}

JNIEXPORT void JNICALL Java_com_vcrsim_app_Native_fillYUV(JNIEnv* env, jclass, jlong h, jint field, jobject yb, jobject ub, jobject vb,
                                                         jint yRow, jint uvRow, jint uvPix) {
    Holder* o = H_(h);
    uint8_t* Y = (uint8_t*)env->GetDirectBufferAddress(yb);
    uint8_t* U = (uint8_t*)env->GetDirectBufferAddress(ub);
    uint8_t* V = (uint8_t*)env->GetDirectBufferAddress(vb);
    if (!Y || !U || !V) return;
    static thread_local std::vector<uint8_t> src;
    {
        std::lock_guard<std::mutex> lk(o->fmu);
        src = o->bgr;
    }
    if (field >= 0) {
        for (int r = 0; r < H; r++) {
            if ((r & 1) == field) continue;
            int a = r - 1, b = r + 1;
            if (a < 0) a = b;
            if (b >= H) b = a;
            uint8_t* d = &src[(size_t)r * W * 3];
            const uint8_t* pa = &src[(size_t)a * W * 3];
            const uint8_t* pb = &src[(size_t)b * W * 3];
            for (int i = 0; i < W * 3; i++) d[i] = (uint8_t)((pa[i] + pb[i] + 1) >> 1);
        }
    }
    for (int r = 0; r < H; r++) {
        const uint8_t* p = &src[(size_t)r * W * 3];
        uint8_t* yo = Y + (size_t)r * yRow;
        for (int c = 0; c < W; c++) yo[c] = (uint8_t)(((66 * p[c * 3 + 2] + 129 * p[c * 3 + 1] + 25 * p[c * 3] + 128) >> 8) + 16);
    }
    for (int r = 0; r < H / 2; r++) {
        const uint8_t* p0 = &src[(size_t)(2 * r) * W * 3];
        const uint8_t* p1 = p0 + (size_t)W * 3;
        for (int c = 0; c < W / 2; c++) {
            const uint8_t* q0 = p0 + c * 6;
            const uint8_t* q1 = p1 + c * 6;
            int B = (q0[0] + q0[3] + q1[0] + q1[3] + 2) >> 2;
            int G = (q0[1] + q0[4] + q1[1] + q1[4] + 2) >> 2;
            int R = (q0[2] + q0[5] + q1[2] + q1[5] + 2) >> 2;
            size_t ci = (size_t)r * uvRow + (size_t)c * uvPix;
            U[ci] = (uint8_t)(((-38 * R - 74 * G + 112 * B + 128) >> 8) + 128);
            V[ci] = (uint8_t)(((112 * R - 94 * G - 18 * B + 128) >> 8) + 128);
        }
    }
}

JNIEXPORT void JNICALL Java_com_vcrsim_app_Native_setParam(JNIEnv* env, jclass, jlong h, jstring key, jdouble v) {
    Holder* o = H_(h);
    if (o->eng) o->eng->params().set(jstr(env, key), v);
}

JNIEXPORT jdouble JNICALL Java_com_vcrsim_app_Native_baseValue(JNIEnv* env, jclass, jstring key) {
    double v = 0;
    Params().get(jstr(env, key), v);
    return v;
}

JNIEXPORT jstring JNICALL Java_com_vcrsim_app_Native_dpsp(JNIEnv* env, jclass) {
    std::string s;
    char b[32];
    for (auto& kv : DPSP::roll()) {
        std::snprintf(b, sizeof b, "%.5g", kv.second);
        s += (s.empty() ? "" : ",") + kv.first + "=" + b;
    }
    return env->NewStringUTF(s.c_str());
}

JNIEXPORT void JNICALL Java_com_vcrsim_app_Native_event(JNIEnv* env, jclass, jlong h, jstring kind) {
    Holder* o = H_(h);
    if (o->eng) o->eng->event(jstr(env, kind));
}

JNIEXPORT void JNICALL Java_com_vcrsim_app_Native_setGen(JNIEnv*, jclass, jlong h, jint g) {
    Holder* o = H_(h);
    if (o->eng) o->eng->set_gen(g);
}

JNIEXPORT void JNICALL Java_com_vcrsim_app_Native_recordOver(JNIEnv*, jclass, jlong h, jlong take) {
    if (H_(h)->eng) H_(h)->eng->record_over(H_(take)->src);
}

JNIEXPORT jlong JNICALL Java_com_vcrsim_app_Native_overStart(JNIEnv*, jclass, jlong h, jint i) {
    if (!H_(h)->eng) return -1;
    auto v = H_(h)->eng->overs();
    return i >= 0 && i < (jint)v.size() ? (jlong)v[i] : -1;
}

JNIEXPORT jlong JNICALL Java_com_vcrsim_app_Native_overEnd(JNIEnv*, jclass, jlong h) {
    return H_(h)->eng ? (jlong)H_(h)->eng->over_end() : -1;
}

JNIEXPORT jfloatArray JNICALL Java_com_vcrsim_app_Native_overAudio(JNIEnv* env, jclass, jlong h, jfloatArray xa, jfloatArray ta, jdouble t0,
                                                                  jdouble len) {
    GUARD_BEGIN
    std::vector<float> x(xa ? env->GetArrayLength(xa) : 0), t(ta ? env->GetArrayLength(ta) : 0);
    if (!x.empty()) env->GetFloatArrayRegion(xa, 0, (jsize)x.size(), x.data());
    if (!t.empty()) env->GetFloatArrayRegion(ta, 0, (jsize)t.size(), t.data());
    over_audio(x, t, t0, len, H_(h)->eng ? H_(h)->eng->params() : Params());
    jfloatArray r = env->NewFloatArray((jsize)x.size());
    if (r) env->SetFloatArrayRegion(r, 0, (jsize)x.size(), x.data());
    return r;
    GUARD_END(nullptr)
}

JNIEXPORT void JNICALL Java_com_vcrsim_app_Native_setMacrovision(JNIEnv*, jclass, jboolean on) { set_macrovision(on == JNI_TRUE); }

JNIEXPORT void JNICALL Java_com_vcrsim_app_Native_setStamp(JNIEnv* env, jclass, jlong h, jintArray argb, jint x, jint y, jint w, jint hh) {
    Holder* o = H_(h);
    if (!argb || w <= 0 || hh <= 0 || env->GetArrayLength(argb) < w * hh) {
        o->src->set_stamp(nullptr);
        return;
    }
    auto s = std::make_shared<JavaSource::Stamp>();
    s->x = x;
    s->y = y;
    s->w = w;
    s->h = hh;
    s->px.resize((size_t)w * hh * 4);
    std::vector<jint> tmp((size_t)w * hh);
    env->GetIntArrayRegion(argb, 0, w * hh, tmp.data());
    for (size_t i = 0; i < tmp.size(); i++) {
        uint32_t c = (uint32_t)tmp[i];
        s->px[i * 4] = (c >> 16) & 255;
        s->px[i * 4 + 1] = (c >> 8) & 255;
        s->px[i * 4 + 2] = c & 255;
        s->px[i * 4 + 3] = (c >> 24) & 255;
    }
    o->src->set_stamp(s);
}

static std::atomic<float> g_audio_prog{0.f};

JNIEXPORT jfloat JNICALL Java_com_vcrsim_app_Native_audioProgress(JNIEnv*, jclass) {
    return g_audio_prog.load();
}

JNIEXPORT jfloatArray JNICALL Java_com_vcrsim_app_Native_audio(JNIEnv* env, jclass, jlong h, jfloatArray in, jlong k0) {
    GUARD_BEGIN
    crumb("audio sim");
    Holder* o = H_(h);
    jsize n = env->GetArrayLength(in);
    std::vector<float> x(n);
    env->GetFloatArrayRegion(in, 0, n, x.data());
    auto evs = o->eng->audio_events();
    for (auto& e : evs) e.k0 -= k0;
    Params P = o->eng->params();
    g_audio_prog = 0.f;
    std::vector<float> y = vcr_audio(x, P, evs, o->eng->gen(), o->eng->seed(), [](float f) { g_audio_prog = f; });
    g_audio_prog = 1.f;
    jfloatArray out = env->NewFloatArray((jsize)y.size());
    env->SetFloatArrayRegion(out, 0, (jsize)y.size(), y.data());
    return out;
    GUARD_END(nullptr)
}

}
