#pragma once
#include <complex>
#include <cstdint>
#include <memory>
#include <functional>
#include <string>
#include <vector>

namespace vcr {

using cf = std::complex<float>;

constexpr double FSC = 315e6 / 88.0;
constexpr double FS = 4 * FSC;
constexpr int LINE = 910;
constexpr int HALF = 455;
constexpr int SPF = 525 * HALF;
constexpr int D = 5;
constexpr int LD = LINE / D;
constexpr int SPFD = SPF / D;
constexpr int HSW = 13 * HALF;
constexpr int MARG = 6 * LINE;
constexpr int ACT0 = 150;
constexpr int ACTW = 754;
constexpr int CAP0 = 146;
constexpr int CAPW = 762;
constexpr double FC = 3.9e6;
constexpr int W = 720;
constexpr int H = 480;
constexpr double FPS = 30000.0 / 1001.0;
constexpr double FR = 2 * FPS;
constexpr double TWO_PI = 6.283185307179586;
constexpr int AHEAD = 2;
constexpr int NL = 264;

struct Params {
    double head_noise = 0.012, grain = 0.0, adj = 0.08, adj_c = 0.6, az = 0.16;
    double track = 0.03, track_wander = 0.03, track_curve = 0.06;
    double drop_rate = 0.004, drop_len_lo = 30.0, drop_len_hi = 420.0;
    double jitter = 0.10, hs_skew = 2.0, hs_pos = 6.5, hs_gap = 60.0, wear = 0.0, cbleed = 0.0;
    double rec_mhz = 3.0, luma_mhz = 2.25, white_clip = 138.0;
    double nr = 2.0, sharp = 0.32, doc = 0.15, doc_max = 11, snow = 150.0, ripple = 0.35;
    double chroma_noise = 0.9, hue_jit = 0.035, follow = 0.85, cdelay = 5.5;
    double afc = 0.045, kill = 3.0, apc = 0.18;
    double contrast = 1.25, bright = -0.055, knee = 0.86, sat = 1.12, warm = 0.0, hl_desat = 0.55;
    double sm_bend = 1.0, sm_trail = 1.0, hmatch = 0.04, clog = 0.0;
    double sm_snow = 0.0, sm_size = 1.0, sm_white = 1.0, csnow = 0.0, tbc = 0.0, rf = 1.0;
    double cr_white = 1.0, cr_snow = 0.0, cr_size = 1.0, v_con = 1.0, v_bri = 0.0, v_sat = 1.0, v_tint = 0.0;
    double a_rip = 0.0, a_hiss = 1.0, a_wow = 1.0, a_muffle = 0.0, a_drive = 1.0;
    double ov_left = 1.0, ov_col = 1.14, ov_slip = 0.18, ov_wow = 1.1, ov_turn = 1.94, ov_dist = 150.0;
    double nlemph = 1.0, ynr = 0.0, autotrack = 0.0, sn_grain = 0.4, comp_in = 1.0, tv_dec = 1.0, tape_speed = 0.0, heads = 4.0;
    double pc1 = 0.0, pc1_y = 0.92, pc1_size = 1.0, pc1_white = 1.0, pc1_snow = 0.0, pc1_speed = 0.0;
    double pc2 = 0.0, pc2_y = 0.06, pc2_size = 1.0, pc2_white = 1.0, pc2_snow = 0.0, pc2_speed = 0.0;
    double pc3 = 0.0, pc3_y = 0.5, pc3_size = 1.0, pc3_white = 1.0, pc3_snow = 0.0, pc3_speed = 0.0;
    double pc4 = 0.0, pc4_y = 0.3, pc4_size = 1.0, pc4_white = 1.0, pc4_snow = 0.0, pc4_speed = 0.0;
    double pc5 = 0.0, pc5_y = 0.7, pc5_size = 1.0, pc5_white = 1.0, pc5_snow = 0.0, pc5_speed = 0.0;

    bool set(const std::string& key, double v);
    bool get(const std::string& key, double& v) const;
    static std::vector<std::string> keys();
};

#define DPSP DefaultPresetSyndromePrevention
struct DPSP {
    static std::vector<std::pair<std::string, double>> roll();
};

struct AudioEvent {
    std::string kind;
    int64_t k0 = 0;
    double L = 1;
    int64_t sd = 0;
    double w = 0, sc = 0, fin = 1, fout = 1, amp = 0, rate = 0, peak = 0;
    int64_t from = INT64_MIN;
};

struct SpeedGeom {
    double sf = 1, overhang = 0, noise = 1, cnoise = 1;
};
SpeedGeom speed_geom(const Params& P);

std::vector<float> vcr_audio(const std::vector<float>& x, const Params& P, const std::vector<AudioEvent>& events, int gen,
                             uint64_t seed, const std::function<void(float)>& progress = nullptr);

void over_audio(std::vector<float>& x, const std::vector<float>& take, double t0, double len, const Params& P);

void set_macrovision(bool on);
bool macrovision();

class FrameSource {
public:
    virtual ~FrameSource() = default;
    virtual std::shared_ptr<const std::vector<uint8_t>> frame_for_field(int64_t j) = 0;
    virtual int64_t length() const { return -1; }
};

class Overlay {
public:
    virtual ~Overlay() = default;
    virtual void pass(std::vector<float>& y, std::vector<std::complex<float>>& c, int64_t at, double knob, double servo) = 0;
};

class Engine {
public:
    Engine(std::shared_ptr<FrameSource> src, int gen = 1, uint64_t seed = 1, int preroll = 8);
    ~Engine();
    Params& params();
    void event(const std::string& kind);
    void record_over(std::shared_ptr<FrameSource> s);
    std::vector<int64_t> overs() const;
    int64_t over_end() const;
    void set_overlay(std::shared_ptr<Overlay> o);
    void set_seek(bool on);
    void set_rough_start(bool on);
    void set_gen(int g);
    void prime(int preroll = 8);
    const std::vector<uint8_t>& next_frame();
    int gen() const;
    uint64_t seed() const;
    int64_t field_index() const;
    std::string diag() const;
    std::vector<AudioEvent> audio_events();

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

}
