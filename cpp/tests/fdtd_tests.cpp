// Headless checks + benchmark for the FDTD core.
//   fdtd_tests            → run all tests (exit code 0 = pass)
//   fdtd_tests --bench    → also run the steps/s benchmark
//   fdtd_tests --part k/n → a share of them; --speed → the tests that compare times
//   fdtd_tests --snap DIR / --simsnap DIR MODE [minphase] / --pml / --trace FILE [minphase]  → wavefield snapshots (PGM) and CPML absorption check
#include <glad/glad.h>
#include <GLFW/glfw3.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <vector>
#include "core/Cpml.hpp"
#include "core/CpuSolver.hpp"
#include "core/Eikonal.hpp"
#include "core/Geology.hpp"
#include "core/GpuSolver.hpp"
#include "core/ParamsIO.hpp"
#include "core/Segy.hpp"
#include "core/Simulation.hpp"
#include "core/Wavelet.hpp"
#include "core/ImageModel.hpp"
#include "core/ModelCanvas.hpp"
#include "core/Colormap.hpp"
#include "core/Dispersion.hpp"
#include "core/Report.hpp"

static int failures = 0;
// In the names of temporary folders: parts of the suite run at the same time
static int processId() { return _getpid(); }
#define CHECK(cond, ...)                                              \
    do {                                                              \
        if (!(cond)) { std::printf("  FAIL: " __VA_ARGS__); std::printf("\n"); failures++; } \
    } while (0)

struct Setup {
    int W, H, nRec = 57, nObs = 24;
    double SCALE, dt = 0.5, oceanY = 80, domW, domH;
    std::vector<float> vsq, bx, ax, bz, az, obsX, obsY;
};

// Solver material for a test setup: density from the velocity (Gardner), as the app does
static Material materialOf(const Setup& s) {
    std::vector<float> rho;
    densityFromVsq(s.vsq, rho);
    return makeMaterial(s.vsq, rho, s.W, s.H);
}

static Setup makeSetup(double domW, double domH, double scale, int npml = 40) {
    Setup s;
    s.domW = domW; s.domH = domH; s.SCALE = scale;
    s.W = (int)std::floor(domW / scale) + 1;
    s.H = (int)std::floor(domH / scale) + 1;
    s.oceanY = domH * 0.166;
    fillVsq(s.vsq, s.W, s.H, scale, GeologyModel::Salt, domW, domH);
    cpmlX(s.W, npml, s.dt, s.bx, s.ax);
    cpmlZ(s.H, npml, s.dt, s.oceanY, scale, true, s.bz, s.az);
    s.nObs = (int)std::floor(s.W * scale / 50.0);
    for (int i = 0; i < s.nObs; i++) {
        double rx = (i + 1) * 50.0;
        s.obsX.push_back((float)rx);
        s.obsY.push_back((float)(obsSeafloorDepth(GeologyModel::Salt, rx, domW, domH) + 4.0));
    }
    return s;
}

// Ricker shot at the domain centre, streamer recording, full-domain box. gSrcBetween: the
// source between the nodes (0.37 cell right, 5.3 m below the surface: its windowed-sinc
// spread reaches above the free surface and is mirrored there)
static bool gSrcBetween = false;
static std::vector<StepData> makeSteps(const Setup& s, int start, int steps, double T_sismo) {
    std::vector<StepData> v(steps);
    const double dt_phy = s.SCALE / 6000.0 * s.dt, f = 50.0;
    for (int k = 0; k < steps; k++) {
        StepData& d = v[k];
        std::memset(&d, 0, sizeof(d));
        const double cyc = start + k + 1;
        const double el = cyc * dt_phy;
        if (el < 3.0 / f) {
            double t = el - 1.5 / f, fp = M_PI * M_PI * f * f * t * t;
            d.val0 = (float)((1 - 2 * fp) * std::exp(-fp) * 2.0 * s.dt * 0.4);
            d.act0 = d.val0 != 0 ? 1.f : 0.f;
        }
        d.si0 = (float)(s.W / 2) + (gSrcBetween ? 0.37f : 0.0f);
        d.sj0 = gSrcBetween ? (float)((std::floor(s.oceanY / s.SCALE) * s.SCALE + 5.3) / s.SCALE) : (float)std::floor((s.oceanY + 8) / s.SCALE);
        int gy = (int)std::floor(cyc / T_sismo * 550);
        d.rec_valid = (cyc <= T_sismo && gy < 550) ? 1.f : 0.f;
        d.gy_pix = (float)gy;
        d.ry_head = d.ry_tail = (float)(s.oceanY + 10);
        d.cable_head_x = (float)(s.domW * 0.5 + 200);
    }
    return v;
}

static BatchJob makeJob(const Setup& s, const std::vector<StepData>& st, int order) {
    BatchJob J;
    J.steps = (int)st.size(); J.dt = (float)s.dt; J.fd_order = order; J.freeSurface = true;
    J.sj_surf = (int)std::floor(s.oceanY / s.SCALE);
    J.bxmin = 0; J.bxmax = s.W - 1; J.bymin = 0; J.bymax = s.H - 1;
    J.stepData = st.data();
    J.N_REC = s.nRec; J.N_OBS = s.nObs; J.cable_len = 350; J.SCALE = (float)s.SCALE;
    J.obsX = s.obsX.data(); J.obsY = s.obsY.data();
    J.renderPixels = false;
    return J;
}

// Re-created GPU solvers must start from zero, and clearFields / clearPsi / clearSismo must
// zero their buffers. On Intel Graphics glClearBufferData was ignored on the GPU-only
// buffers: every second new solver had Vz holding the previous velocity model, and the
// CPU/GPU parity cases after the first two failed.
static void testGpuReinit(bool haveGpu) {
    std::printf("[gpu reinit] new solvers start from zero, clears zero the buffers\n");
    if (!haveGpu) { std::printf("  SKIP: no OpenGL 4.3 context\n"); return; }
    Setup s = makeSetup(1200, 480, 4);
    const size_t N = (size_t)s.W * s.H;
    const int fields[] = {0, 1, 2, 4, 5, 6, 7};   // P, Vx, Vz, psi x4 (Binding in GpuSolver.cpp)
    double worstInit = 0, worstClear = 0, ran = 0, again = 0;
    std::vector<float> first;
    for (int inst = 0; inst < 4; inst++) {
        GpuSolver gpu;
        std::string err;
        const bool ok = gpu.init(s.W, s.H, s.nRec, s.nObs, err) && gpu.ensurePrograms(6, err);
        CHECK(ok, "GPU init: %s", err.c_str());
        if (!ok) return;
        gpu.setMaterial(materialOf(s));
        gpu.setCpml(s.bx, s.ax, s.bz, s.az);
        gpu.setObs(s.obsX, s.obsY);
        std::vector<float> v;
        auto maxOf = [&](int b, size_t n) { gpu.readBuf(b, n, v); double m = 0; for (float x : v) m = std::max(m, (double)std::fabs(x)); return m; };
        for (int b : fields) worstInit = std::max(worstInit, maxOf(b, N));
        auto st = makeSteps(s, 0, 100, 3000);
        gpu.submit(makeJob(s, st, 6), 0);
        gpu.wait();
        ran = std::max(ran, maxOf(0, N));
        gpu.clearFields(); gpu.clearPsi(); gpu.clearSismo();
        for (int b : fields) worstClear = std::max(worstClear, maxOf(b, N));
        for (float x : gpu.sismo()) worstClear = std::max(worstClear, (double)std::fabs(x));
        // The same batch on the cleared solver records the same: nothing is left of the last one
        for (int run = 0; run < 2; run++) {
            gpu.clearFields(); gpu.clearPsi(); gpu.clearSismo();
            gpu.submit(makeJob(s, st, 6), 0);
            gpu.wait();
            if (first.empty()) first = gpu.sismo();
            for (size_t i = 0; i < first.size(); i++) again = std::max(again, (double)std::fabs(first[i] - gpu.sismo()[i]));
        }
        gpu.destroy();
    }
    std::printf("  4 solvers: max |field| after init %.3g, after a batch %.3g, after clear %.3g\n", worstInit, ran, worstClear);
    CHECK(ran > 1e-3, "the batch did not move the wavefield");
    CHECK(worstInit == 0, "a new GPU solver started with non-zero fields (%.3g)", worstInit);
    CHECK(again == 0, "the same batch after a clear records something else (%.3g)", again);
    CHECK(worstClear == 0, "GPU clears left non-zero values (%.3g)", worstClear);
}

static void testParity(bool haveGpu) {
    std::printf("[parity] CPU vs GPU, 1200x480 m, 500 steps\n");
    if (!haveGpu) { std::printf("  SKIP: no OpenGL 4.3 context\n"); return; }
    struct Case { int order; bool fs; double scale; bool between = false; };
    const Case cases[] = {{2, true, 4}, {4, true, 4}, {6, true, 4}, {8, true, 4}, {10, true, 4},
                          {10, false, 4}, {4, false, 4}, {10, false, 1},   // free surface off: top CPML
                          {10, true, 4, true}, {10, false, 4, true}};      // source between nodes, near the surface
    for (const Case& cs : cases) {
        const int order = cs.order;
        gSrcBetween = cs.between;
        if (cs.between) std::printf("  source between nodes (0.37 cell, 5.3 m deep), free surface %s:\n", cs.fs ? "on" : "off");
        Setup s = makeSetup(1200, 480, cs.scale);
        if (!cs.fs) cpmlZ(s.H, 40, s.dt, s.oceanY, s.SCALE, false, s.bz, s.az);
        const size_t sismoSize = (size_t)(s.nRec * 2 + s.nObs) * kSismoStride;
        CpuSolver cpu;
        cpu.init(s.W, s.H, 4, sismoSize);
        cpu.setMaterial(materialOf(s));
        cpu.setCpml(s.bx, s.ax, s.bz, s.az);
        GpuSolver gpu;
        std::string err;
        bool ok = gpu.init(s.W, s.H, s.nRec, s.nObs, err) && gpu.ensurePrograms(order, err);
        CHECK(ok, "GPU init order %d: %s", order, err.c_str());
        if (!ok) continue;
        gpu.setMaterial(materialOf(s));
        gpu.setCpml(s.bx, s.ax, s.bz, s.az);
        gpu.setObs(s.obsX, s.obsY);
        const int perBatch = cs.scale < 2 ? 400 : 100;   // same physical time at 1 m
        for (int b = 0; b < 5; b++) {
            auto st = makeSteps(s, b * perBatch, perBatch, 3000 * 4 / cs.scale);
            BatchJob J = makeJob(s, st, order);
            J.freeSurface = cs.fs;
            cpu.submit(J);
            gpu.submit(J, 0);
            cpu.wait();
            gpu.wait();
        }
        std::vector<float> gp;
        gpu.readP(gp);
        const auto& cp = cpu.P();
        double maxAbs = 0, maxDiff = 0;
        for (size_t i = 0; i < cp.size(); i++) {
            maxAbs = std::max(maxAbs, (double)std::fabs(cp[i]));
            maxDiff = std::max(maxDiff, (double)std::fabs(cp[i] - gp[i]));
        }
        double sMax = 0, sDiff = 0;
        for (size_t i = 0; i < sismoSize; i++) {
            sMax = std::max(sMax, (double)std::fabs(cpu.sismo()[i]));
            sDiff = std::max(sDiff, (double)std::fabs(cpu.sismo()[i] - gpu.sismo()[i]));
        }
        const double rel = maxAbs > 0 ? maxDiff / maxAbs : 1, srel = sMax > 0 ? sDiff / sMax : 1;
        std::printf("  O%-2d fs=%d dh=%g  max|P|=%.4g  P rel diff=%.2e  sismo max=%.4g rel diff=%.2e\n", order, cs.fs, cs.scale,
                    maxAbs, rel, sMax, srel);
        CHECK(maxAbs > 1e-6 && std::isfinite(maxAbs), "wavefield empty or non-finite (O%d)", order);
        CHECK(rel < 1e-4, "P mismatch O%d fs=%d (%.2e)", order, cs.fs, rel);
        CHECK(srel < 1e-4, "sismo mismatch O%d fs=%d (%.2e)", order, cs.fs, srel);
        gpu.destroy();
    }
    gSrcBetween = false;
}

// A source between the nodes: the whole setup moved by a fraction of a cell (source, streamer
// and the uniform medium around them) must record the same traces. The source used to be put
// on the node below / left of it: moved by 1 m on a 4 m grid it stayed on the same node while
// the receivers moved, and the direct arrival came up to 2.7 ms early or late.
static void testSourceBetweenNodes() {
    std::printf("[source position] source between grid nodes: a shift of the whole setup leaves the record unchanged\n");
    auto run = [](double shift, double dz, bool fs) {
        Simulation sim;
        sim.engine = Engine::Cpu;
        sim.p.dh = 4;
        sim.p.free_surface = fs;
        sim.p.ship_speed_knots = 0;
        sim.p.expanding_box = false;
        sim.p.freq = 40;
        sim.p.sismo_ms = 500;
        sim.p.source_depth = (float)(12 + dz);
        sim.p.cable_head_depth = sim.p.cable_tail_depth = (float)(20 + dz);
        sim.p.receiver_spacing = 12.5f;
        sim.p.cable_len = 400;
        sim.p.src_rec_dist = 50;
        sim.init(false);
        GrayImage g;
        g.w = 401; g.h = 201;
        g.gray.assign((size_t)g.w * g.h, 0);
        std::array<float, 256> vel{};
        vel[0] = 1500;
        std::string err;
        sim.loadModel(modelFromGray(g, vel, 1600, 800, "uniform"), GridModel{}, err);
        sim.alerts.clear();
        sim.p.obs_enabled = false;
        sim.onShipX(1100 + shift);
        sim.startMode(Mode::Trad);
        double now = 0;
        while (sim.cycle_t < sim.sismoSteps()) { now += 1.0 / 60; sim.update(now, 1.0 / 60); sim.cpuSolver().wait(); }
        for (int i = 0; i < 3; i++) { now += 1.0 / 60; sim.update(now, 1.0 / 60); sim.cpuSolver().wait(); }
        std::vector<float> g2((size_t)sim.N_REC * sim.sismoSamples());
        for (int r = 0; r < sim.N_REC; r++)
            for (int s = 0; s < sim.sismoSamples(); s++) g2[(size_t)r * sim.sismoSamples() + s] = sim.sismo[(size_t)r * sim.sismoStride() + s];
        return g2;
    };
    auto rel = [](const std::vector<float>& a, const std::vector<float>& b) {
        double d = 0, n = 0;
        for (size_t i = 0; i < a.size(); i++) { d += (double)(a[i] - b[i]) * (a[i] - b[i]); n += (double)b[i] * b[i]; }
        return std::sqrt(d / n);
    };
    struct C { double dx, dz; bool fs; const char* what; };
    for (const C c : {C{1.0, 0, false, "1 m along x"}, C{2.0, 0, true, "2 m along x (free surface)"}, C{0, 1.0, false, "1 m deeper"},
                      C{1.3, 1.7, false, "1.3 m along x, 1.7 m deeper"}}) {
        const std::vector<float> a = run(0, 0, c.fs), b = run(c.dx, c.dz, c.fs);
        const double r = rel(b, a);
        std::printf("  moved %s: record differs by %.2f %% (rms)\n", c.what, 100 * r);
        CHECK(r < 0.03, "record changed by %.2f %% when the setup moved %s", 100 * r, c.what);
    }
}

static void testPixels() {
    std::printf("[pixels] CPU colormap pass produces visible wavefield\n");
    Setup s = makeSetup(1200, 480, 4.0);
    const size_t sismoSize = (size_t)(s.nRec * 2 + s.nObs) * kSismoStride;
    CpuSolver cpu;
    cpu.init(s.W, s.H, 4, sismoSize);
    cpu.setMaterial(materialOf(s));
    cpu.setCpml(s.bx, s.ax, s.bz, s.az);
    auto st = makeSteps(s, 0, 300, 3000);
    BatchJob J = makeJob(s, st, 10);
    J.renderPixels = true;
    J.gainNorm = 1.0f;
    J.drawMinJ = J.sj_surf; J.drawMaxJ = s.H - 1;
    J.clearMinJ = 0; J.clearMaxJ = s.H - 1;
    J.dirtyX0 = 0; J.dirtyX1 = s.W - 1;
    cpu.submit(J);
    cpu.wait();
    size_t visible = 0;
    uint32_t maxA = 0;
    for (uint32_t px : cpu.pixels()) { uint32_t a = px >> 24; if (a > 20) visible++; maxA = std::max(maxA, a); }
    float pmax = 0;
    for (float v : cpu.P()) pmax = std::max(pmax, std::fabs(v));
    std::printf("  max|P|=%.4f  visible pixels=%zu  max alpha=%u\n", pmax, visible, maxA);
    CHECK(visible > 100, "wavefield colormap empty");
}

static void testInstability(bool haveGpu) {
    std::printf("[instability] probe row flags a CFL blow-up without pixels or recording\n");
    Setup s = makeSetup(1200, 480, 4.0);
    s.dt = 1.5;   // far above dt_max = 0.79 for O10
    cpmlX(s.W, 40, s.dt, s.bx, s.ax);
    cpmlZ(s.H, 40, s.dt, s.oceanY, s.SCALE, true, s.bz, s.az);
    const size_t sismoSize = (size_t)(s.nRec * 2 + s.nObs) * kSismoStride;
    auto st = makeSteps(s, 0, 600, 1e9);
    for (auto& d : st) d.rec_valid = 0;   // recording window over: sismo check alone would miss it
    BatchJob J = makeJob(s, st, 10);
    J.probeRow = (int)st[0].sj0;
    CpuSolver cpu;
    cpu.init(s.W, s.H, 4, sismoSize);
    cpu.setMaterial(materialOf(s));
    cpu.setCpml(s.bx, s.ax, s.bz, s.az);
    cpu.submit(J); cpu.wait();
    CHECK(cpu.instabilityDetected(), "CPU blow-up not detected");
    J.dt = 0.5f;   // stable run must stay clean
    for (auto& d : st) d.val0 *= 0.5f / 1.5f;
    cpu.clearFields(); cpu.clearPsi();
    cpmlX(s.W, 40, 0.5, s.bx, s.ax);
    cpmlZ(s.H, 40, 0.5, s.oceanY, s.SCALE, true, s.bz, s.az);
    cpu.setCpml(s.bx, s.ax, s.bz, s.az);
    cpu.submit(J); cpu.wait();
    CHECK(!cpu.instabilityDetected(), "false alarm on a stable CPU run");
    if (!haveGpu) return;
    GpuSolver gpu;
    std::string err;
    if (!gpu.init(s.W, s.H, s.nRec, s.nObs, err) || !gpu.ensurePrograms(10, err)) { CHECK(false, "GPU init: %s", err.c_str()); return; }
    gpu.setMaterial(materialOf(s));
    gpu.setCpml(s.bx, s.ax, s.bz, s.az);
    gpu.setObs(s.obsX, s.obsY);
    gpu.submit(J, 0); gpu.wait();
    CHECK(!gpu.instabilityDetected(), "false alarm on a stable GPU run");
    J.dt = 1.5f;
    gpu.clearFields(); gpu.clearPsi();
    gpu.submit(J, 0); gpu.wait();
    CHECK(gpu.instabilityDetected(), "GPU blow-up not detected");
}

static void testEikonal() {
    std::printf("[eikonal] expanding box grows monotonically and contains the source\n");
    Setup s = makeSetup(1200, 480, 4.0);
    Eikonal e;
    const int si = 100, sj = (int)std::floor((s.oceanY + 8) / s.SCALE);
    e.compute(s.vsq, s.W, s.H, s.SCALE, s.dt, {{si, sj}});
    CHECK(e.valid(), "eikonal not valid");
    EikBox prev, box;
    const double dt_phy = s.SCALE / 6000.0 * s.dt;
    bool mono = true, contains = true;
    e.getBox(0, 10, true, (int)(s.oceanY / s.SCALE), prev);
    for (int step = 50; step <= 5000; step += 50) {
        e.getBox(step * dt_phy, 10, true, (int)(s.oceanY / s.SCALE), box);
        if (box.min_i > prev.min_i || box.max_i < prev.max_i || box.max_j < prev.max_j) mono = false;
        if (!(box.min_i <= si && si <= box.max_i && box.min_j <= sj && sj <= box.max_j)) contains = false;
        prev = box;
    }
    CHECK(mono, "box shrank");
    CHECK(contains, "box lost the source");
    std::printf("  final box i[%d,%d] j[%d,%d] of %dx%d\n", box.min_i, box.max_i, box.min_j, box.max_j, s.W, s.H);
}

static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }

// Target pulse value at time t (linear interpolation of the kPulseRate-per-period table)
static double pulseAt(const std::vector<double>& tp, double f, double t) {
    const double u = t * f * kPulseRate;
    const size_t i = (size_t)u;
    if (t < 0 || i + 1 >= tp.size()) return 0.0;
    return tp[i] + (tp[i + 1] - tp[i]) * (u - (double)i);
}

static const Wavelet kAllWavelets[] = {Wavelet::Ricker, Wavelet::MinPhase, Wavelet::Gauss, Wavelet::GaussDeriv};
static const char* waveletName(Wavelet w) {
    return w == Wavelet::Ricker ? "ricker" : w == Wavelet::MinPhase ? "minphase" : w == Wavelet::Gauss ? "gauss" : "gaussder";
}
static Wavelet waveletFromArg(const std::string& a) {
    return a == "minphase" ? Wavelet::MinPhase : a == "gauss" ? Wavelet::Gauss : a == "gaussder" ? Wavelet::GaussDeriv : Wavelet::Ricker;
}

// Every wavelet except the Gaussian: zero area (no static pressure left at the source), unit peak, spectrum
// peaking at the dominant frequency, and band-limited enough for the grid.
static void testWavelets() {
    std::printf("[wavelet] unit peak; zero DC and spectral peak at f (all but the Gaussian)\n");
    for (Wavelet w : kAllWavelets)
        for (double f : {10.0, 50.0, 120.0}) {
            const double dt = 1e-5;
            std::vector<double> v;
            const std::vector<double> tp = targetPulse(w, 3 * kPulseRate);
            for (double t = 0; t < 3.0 / f; t += dt) v.push_back(pulseAt(tp, f, t));
            double area = 0, peak = 0;
            for (double x : v) { area += x * dt; peak = std::max(peak, std::fabs(x)); }
            // Amplitude spectrum by direct DFT on a frequency grid
            double best = 0, fBest = 0, e95 = 0, eTot = 0;
            std::vector<double> spec;
            for (double fr = 0; fr <= 8 * f; fr += f / 50) {
                double re = 0, im = 0;
                for (size_t k = 0; k < v.size(); k++) {
                    const double ph = 2 * M_PI * fr * k * dt;
                    re += v[k] * std::cos(ph); im -= v[k] * std::sin(ph);
                }
                const double a = std::hypot(re, im);
                spec.push_back(a * a);
                eTot += a * a;
                if (a > best) { best = a; fBest = fr; }
            }
            double acc = 0; int k95 = 0;
            for (; k95 < (int)spec.size() && acc < 0.95 * eTot; k95++) acc += spec[k95];
            e95 = k95 * f / 50;
            const char* name = waveletName(w);
            const bool gauss = w == Wavelet::Gauss;   // single peak: spectrum peaks at DC, area != 0
            std::printf("  %-8s f=%5.1f  peak=%.3f  area*f=%.1e  spectral peak=%.1f Hz  f95=%.0f Hz\n", name, f, peak,
                        area * f, fBest, e95);
            CHECK(std::fabs(peak - 1.0) < 1e-3, "%s f=%g: peak %.4f", name, f, peak);
            if (!gauss) CHECK(std::fabs(area * f) < 1e-3, "%s f=%g: non-zero area %.2e", name, f, area * f);
            if (!gauss) CHECK(std::fabs(fBest - f) <= 0.05 * f, "%s f=%g: spectral peak at %.1f Hz", name, f, fBest);
            CHECK(e95 < 3.0 * f, "%s f=%g: too broadband (95%% energy below %.0f Hz)", name, f, e95);
            {   // lobe structure: Gauss = one positive lobe, GaussDeriv = peak then equal trough
                double mn = 0, mx = 0; size_t imn = 0, imx = 0;
                for (size_t k = 0; k < v.size(); k++) { if (v[k] > mx) { mx = v[k]; imx = k; } if (v[k] < mn) { mn = v[k]; imn = k; } }
                if (gauss) CHECK(mn > -1e-6, "gauss f=%g: negative lobe %.3g", f, mn);
                if (w == Wavelet::GaussDeriv)
                    CHECK(imx < imn && std::fabs(mn + mx) < 1e-3, "gaussder f=%g: not peak-then-trough (%.3f / %.3f)", f, mx, mn);
            }
            // Shape: the minimum-phase pulse is front-loaded, the others are centred at 1.5/f
            double eAll = 0, eHalf = 0;
            for (size_t k = 0; k < v.size(); k++) { eAll += v[k] * v[k]; if (k * dt < 0.5 / f) eHalf += v[k] * v[k]; }
            const double frac = eHalf / eAll;
            std::printf("           energy in the first half period: %.0f%%\n", 100 * frac);
            if (w == Wavelet::MinPhase) CHECK(frac > 0.2, "minphase f=%g: not front-loaded (%.0f%% in 0.5/f)", f, 100 * frac);
            else CHECK(frac < 0.01, "%s f=%g: energy before 0.5/f (%.0f%%)", name, f, 100 * frac);
        }
}

// Temporal blocking must not change a single bit: pipelined vs barrier scheme, same batches
// (moving source, expanding-box rows, free surface, recording).
static void testPipelineMatchesBarrier() {
    std::printf("[pipeline] temporally blocked CPU scheme == barrier scheme\n");
    for (bool fs : {true, false}) {
        Setup s = makeSetup(1200, 480, 4.0);
        if (!fs) cpmlZ(s.H, 40, s.dt, s.oceanY, s.SCALE, false, s.bz, s.az);
        const size_t sismoSize = (size_t)(s.nRec * 2 + s.nObs) * kSismoStride;
        CpuSolver a, b;
        for (CpuSolver* c : {&a, &b}) {
            c->init(s.W, s.H, 6, sismoSize);
            c->setMaterial(materialOf(s));
            c->setCpml(s.bx, s.ax, s.bz, s.az);
        }
        a.setPipelined(false);
        b.setPipelined(true);
        for (int batch = 0; batch < 6; batch++) {
            auto st = makeSteps(s, batch * 97, 97, 3000);   // odd batch size: steps % threads != 0
            BatchJob J = makeJob(s, st, 10);
            J.freeSurface = fs;
            J.bymin = 3 + batch; J.bymax = s.H - 2;          // band narrower than the grid
            a.submit(J); a.wait();
            b.submit(J); b.wait();
        }
        double maxP = 0, dP = 0, dS = 0;
        for (size_t i = 0; i < a.P().size(); i++) {
            maxP = std::max(maxP, (double)std::fabs(a.P()[i]));
            dP = std::max(dP, (double)std::fabs(a.P()[i] - b.P()[i]));
        }
        for (size_t i = 0; i < sismoSize; i++) dS = std::max(dS, (double)std::fabs(a.sismo()[i] - b.sismo()[i]));
        std::printf("  fs=%d  max|P|=%.4g  |P diff|=%.3g  |sismo diff|=%.3g\n", fs, maxP, dP, dS);
        CHECK(maxP > 1e-6, "pipeline test: empty wavefield");
        CHECK(dP == 0.0 && dS == 0.0, "pipelined result differs from the barrier scheme (fs=%d)", fs);
    }
}

// Source wavelet through the whole controller (Simulation: wavelet table, half-integral
// compensation, point source, expanding box / eikonal, free surface, seismogram recording):
// Ricker and minimum phase x expanding box on/off x free surface on/off.
//   free surface off: the recorded pulse is the target wavelet (one arrival)
//   free surface on : direct pulse minus its surface ghost (image source mirrored about the
//                     Dirichlet row), each with 2D far-field spreading 1/sqrt(r)
//   expanding box on/off: identical traces
static void testSourceWaveletController() {
    std::printf("[source] wavelet shape through the controller: eikonal box x free surface\n");
    const double f = 50.0;
    for (Wavelet w : kAllWavelets) {
        const char* name = waveletName(w);
        for (bool fs : {false, true}) {
            std::vector<double> traces[2];
            double corr = 0, fPeak = 0;
            for (int box = 0; box < 2; box++) {
                Simulation sim;
                SimParams& p = sim.p;
                p.domain_W = 1200; p.domain_H = 2000; p.dh = 4; p.dt = 0.5f; p.fd_order = 10;
                p.geology = GeologyModel::Flat;          // seafloor at 1040 m: its echo arrives after 0.8 s
                p.wavelet = w; p.freq = (float)f; p.amp = 2;
                p.free_surface = fs; p.expanding_box = box == 1;
                p.ship_speed_knots = 0;                  // one shot, stationary geometry
                p.sismo_ms = 300; p.cable_len = 100; p.receiver_spacing = 12.5f;
                p.cable_head_depth = p.cable_tail_depth = 150; p.source_depth = 8;
                p.ship_src_dist = 50; p.src_rec_dist = 100;
                sim.OCEAN_Y = p.domain_H * 0.166;
                sim.init(false);
                sim.onShipX(750);                        // source at x = 700 m, head receiver at 600 m
                sim.startMode(Mode::Trad);
                const double T_sismo = std::floor((p.sismo_ms * 6.0) / (sim.SCALE * p.dt));
                double now = 0;
                while (sim.cycle_t < T_sismo + 5) { now += 1.0 / 60; sim.update(now, 1.0 / 60); }
                sim.cpuSolver().wait();
                const int head = sim.N_REC - 1;
                const int NSm = sim.sismoSamples();
                traces[box].assign(sim.sismo.begin() + (size_t)head * sim.sismoStride(), sim.sismo.begin() + (size_t)head * sim.sismoStride() + NSm);

                if (box == 0) {
                    // Expected trace from the grid positions of source, receiver and mirror plane
                    const double S = sim.SCALE, dtp = sim.dtPhy();
                    const int si = (int)std::floor((750.0 - 50.0) / S), sj = (int)std::floor((sim.OCEAN_Y + 8.0) / S);
                    const int ri = (int)std::floor((750.0 - 50.0 - 100.0) / S), rj = (int)std::floor((sim.OCEAN_Y + 150.0) / S);
                    const int sjImg = 2 * sim.sjSurf() - sj;
                    const double r1 = S * std::hypot(si - ri, sj - rj), r2 = S * std::hypot(si - ri, sjImg - rj);
                    const std::vector<double> tp = targetPulse(w, 3 * kPulseRate);
                    std::vector<double> e(NSm);
                    for (int g = 0; g < NSm; g++) {
                        const int KS = sim.sismoStepsPerSample();   // sample centre: mean of its steps
                        const double t = 0.5 * (std::max(1, g * KS) + std::min((int)T_sismo, g * KS + KS - 1)) * dtp;
                        e[g] = pulseAt(tp, f, t - r1 / 1500.0) / std::sqrt(r1);
                        if (fs) e[g] -= pulseAt(tp, f, t - r2 / 1500.0) / std::sqrt(r2);
                    }
                    const std::vector<double>& m = traces[0];
                    double ne = 0, nm = 0;
                    for (int g = 0; g < NSm; g++) { ne += e[g] * e[g]; nm += m[g] * m[g]; }
                    for (int lag = -40; lag <= 40; lag++) {   // small global timing offset allowed
                        double c = 0;
                        for (int g = 0; g < NSm; g++) if (g + lag >= 0 && g + lag < NSm) c += e[g] * m[g + lag];
                        corr = std::max(corr, c / std::sqrt(ne * nm + 1e-300));
                    }
                    // Spectral peak of the recorded trace (free surface off: should be f)
                    const double dts = sim.sismoStepsPerSample() * dtp;
                    double best = 0;
                    for (double fr = 5; fr <= 150; fr += 0.5) {
                        double re = 0, im = 0;
                        for (int g = 0; g < NSm; g++) { re += m[g] * std::cos(2 * M_PI * fr * g * dts); im -= m[g] * std::sin(2 * M_PI * fr * g * dts); }
                        if (std::hypot(re, im) > best) { best = std::hypot(re, im); fPeak = fr; }
                    }
                }
            }
            double mx = 0, d = 0;
            for (int g = 0; g < (int)traces[0].size(); g++) { mx = std::max(mx, std::fabs(traces[0][g])); d = std::max(d, std::fabs(traces[0][g] - traces[1][g])); }
            std::printf("  %-8s fs=%d  corr with expected=%.4f  peak=%.1f Hz  box on/off diff=%.2e (of %.3g)\n", name, fs, corr,
                        fPeak, d / std::max(mx, 1e-30), mx);
            CHECK(mx > 1e-6, "%s fs=%d: nothing recorded", name, fs);
            CHECK(corr > (w == Wavelet::Gauss ? 0.90 : 0.98), "%s fs=%d: recorded pulse does not match the expected shape (%.4f)", name, fs, corr);
            CHECK(d <= 1e-5 * mx, "%s fs=%d: expanding box changes the trace (%.2e)", name, fs, d / mx);
            if (!fs && w != Wavelet::Gauss) CHECK(std::fabs(fPeak - f) <= 0.06 * f, "%s: recorded dominant frequency %.1f Hz", name, fPeak);
        }
    }
}

// A streamer whose spacing (6.25 m) is not a multiple of the grid (4 m) must still record an
// even direct-arrival moveout and a smooth amplitude decay: receivers are interpolated, not
// snapped to the nearest node. Two geometries: horizontal (cable at the source depth, no
// free surface: time linear in offset, amplitude ~ offset^-1/2) and the default marine one
// (free surface, source 8 m, cable 10 m: the ghost shapes the decay, so only trace-to-trace
// jumps are checked there - the second difference along the cable).
static void testReceiverInterpolation() {
    std::printf("[receivers] direct arrival on a 6.25 m streamer over a 4 m grid (CPU; testParity covers the GPU)\n");
    for (bool marine : {false, true}) {
        Simulation sim;
        SimParams& p = sim.p;
        p.domain_W = 1600; p.domain_H = 2000; p.dh = 4; p.dt = 0.5f; p.fd_order = 10;
        p.geology = GeologyModel::Flat; p.wavelet = Wavelet::Ricker; p.freq = 50; p.amp = 2;
        p.free_surface = marine; p.expanding_box = false; p.ship_speed_knots = 0;
        // The default 4000 ms record: with one sample per panel pixel (7.3 ms) the 50 Hz
        // arrival changed shape and amplitude from trace to trace
        p.sismo_ms = 4000; p.cable_len = 350; p.receiver_spacing = 6.25f;
        p.cable_head_depth = p.cable_tail_depth = marine ? 10.0f : 8.0f; p.source_depth = 8;
        p.ship_src_dist = 50; p.src_rec_dist = 100;
        sim.OCEAN_Y = p.domain_H * 0.166;
        sim.init(false);
        sim.onShipX(1300);                       // source at 1250 m, receivers 900..1150 m
        sim.startMode(Mode::Trad);
        const double T_sismo = sim.sismoSteps();
        const int NS = sim.sismoSamples();
        double now = 0;
        while (sim.cycle_t < 0.33 / sim.dtPhy()) { now += 1.0 / 60; sim.update(now, 1.0 / 60); }   // past 300 m
        sim.cpuSolver().wait();
        const double dts = sim.sismoStepsPerSample() * sim.dtPhy() * 1000.0;   // ms per sample
        // Strongest lobe of the direct arrival (its sign from the nearest trace): time and
        // amplitude of its interpolated peak, offsets 100..300 m
        std::vector<double> off, tt, aa;
        double sgn = 0;
        for (int r = sim.N_REC - 1; r >= 0; r--) {
            const double o = p.src_rec_dist + p.cable_len - r * p.receiver_spacing;
            if (o > 300.0) break;
            const float* tr = sim.sismo.data() + (size_t)r * sim.sismoStride();
            const int g0 = (int)(o / 1.5 / dts), g1 = std::min(NS - 2, (int)((o / 1.5 + 70) / dts));
            if (sgn == 0) {
                int k = g0;
                for (int g = g0; g <= g1; g++) if (std::fabs(tr[g]) > std::fabs(tr[k])) k = g;
                sgn = tr[k] > 0 ? 1.0 : -1.0;
            }
            int k = g0;
            for (int g = g0; g <= g1; g++) if (sgn * tr[g] > sgn * tr[k]) k = g;
            // band-limited peak: 6-point Lagrange interpolation, 1/64-sample steps around k
            double bestV = -1e30, bestT = k;
            for (int q = -64; q <= 64; q++) {
                const double x = k + q / 64.0, x0 = std::floor(x), t = x - x0;
                double v = 0;
                for (int c = 0; c < 6; c++) {
                    double wgt = 1;
                    for (int m = 0; m < 6; m++) if (m != c) wgt *= (t - (m - 2)) / (double)(c - m);
                    v += wgt * sgn * tr[(int)x0 - 2 + c];
                }
                if (v > bestV) { bestV = v; bestT = x; }
            }
            off.push_back(o); tt.push_back(bestT * dts); aa.push_back(std::log(bestV));
        }
        // residuals from least-squares fits: t = a + b*offset, ln|A| = a + b*ln(offset)
        auto fitRes = [](const std::vector<double>& x, const std::vector<double>& y) {
            const size_t n = x.size();
            double sx = 0, sy = 0, sxx = 0, sxy = 0;
            for (size_t i = 0; i < n; i++) { sx += x[i]; sy += y[i]; sxx += x[i] * x[i]; sxy += x[i] * y[i]; }
            const double b = (n * sxy - sx * sy) / (n * sxx - sx * sx), a = (sy - b * sx) / n;
            double m = 0;
            for (size_t i = 0; i < n; i++) m = std::max(m, std::fabs(y[i] - a - b * x[i]));
            return m;
        };
        auto jump = [](const std::vector<double>& y) {   // max |second difference|
            double m = 0;
            for (size_t i = 1; i + 1 < y.size(); i++) m = std::max(m, std::fabs(y[i - 1] - 2 * y[i] + y[i + 1]));
            return m;
        };
        std::vector<double> lo(off.size());
        for (size_t i = 0; i < off.size(); i++) lo[i] = std::log(off[i]);
        const char* name = marine ? "marine" : "level";
        const double tJ = jump(tt), aJ = jump(aa);
        std::printf("  %-6s %zu traces  2nd difference: time %.3f ms  amplitude %.2f%%", name, off.size(), tJ, 100 * aJ);
        CHECK(off.size() >= 30, "%s: too few traces (%zu)", name, off.size());
        CHECK(tJ < 0.1, "%s: trace-to-trace jumps in the direct-arrival time (%.3f ms)", name, tJ);
        // marine: most of it is the curvature of the ghosted offset^-3/2 decay itself
        CHECK(aJ < (marine ? 0.012 : 0.006), "%s: trace-to-trace jumps in the direct-arrival amplitude (%.2f%%)", name, 100 * aJ);
        if (!marine) {
            const double tRes = fitRes(off, tt), aRes = fitRes(lo, aa);
            std::printf("  fit residual: time %.3f ms  amplitude %.2f%%", tRes, 100 * (std::exp(aRes) - 1));
            CHECK(tRes < 0.05, "level: uneven direct-arrival moveout (%.3f ms)", tRes);
            CHECK(aRes < 0.003, "level: uneven direct-arrival amplitude (%.2f%%)", 100 * (std::exp(aRes) - 1));
        }
        std::printf("\n");
    }
}

// Variable density. A density step with no velocity step reflects with the same coefficient
// at every angle, R = (rho2 - rho1) / (rho2 + rho1), so the trace above the interface must be
// the direct wave plus R times the wave of the mirror source - which a homogeneous run gives
// at the mirror image of the receiver. A uniform density of any value must leave P as it is.
// RMS of the (pi, pi) checkerboard component of a field: the grid-scale noise a step in a
// source time function leaves behind (it hardly propagates on the grid, so it stays visible).
static double checkerRms(const std::vector<float>& P, int W, int H) {
    double e = 0;
    long long n = 0;
    for (int j = 1; j < H - 1; j++)
        for (int i = 1; i < W - 1; i++) {
            double c = 0;
            for (int b = -1; b <= 1; b++)
                for (int a = -1; a <= 1; a++)
                    c += (a == 0 ? -2.0 : 1.0) * (b == 0 ? -2.0 : 1.0) / 16.0 * P[(size_t)(j + b) * W + i + a];
            e += c * c;
            n++;
        }
    return std::sqrt(e / std::max(1LL, n));
}

// Live run, record shorter than the sailing time between shots: with skip_gap the ship glides
// to the next shot instead of sailing through the idle part. Shot positions and recordings
// must be the same as sailing in real time; only the number of frames changes.
static void testSkipGap() {
    std::printf("[skip gap] jumping to the next shot once the record is complete\n");
    for (Mode m : {Mode::Trad, Mode::CLO}) {
        std::vector<float> rec[2];
        double shipX[2] = {0, 0};
        int frames[2] = {0, 0};
        for (int skip = 0; skip < 2; skip++) {
            Simulation sim;
            sim.p.sismo_ms = 300; sim.p.speed_ms = 40; sim.p.skip_gap = skip == 1;
            sim.init(false);
            sim.startMode(m);
            double now = 0;
            // Trad: until shot 2's record is complete. CLO: until the source vessel's record is.
            const double T = sim.sismoSteps();
            auto done = [&] {
                if (m == Mode::Trad) return sim.shotsMain >= 2 && sim.cycle_t >= T;
                const double mps = sim.p.ship_speed_knots * 0.514444;
                const double sw = std::floor((sim.p.shot_interval * 6000.0) / (mps * sim.SCALE * sim.p.dt));
                return sim.shotsSrc >= 1 && sim.cycle_t >= sw + T;
            };
            while (!done() && frames[skip] < 20000) {   // one batch per frame
                now += 1.0 / 60;
                sim.update(now, 1.0 / 60);
                sim.cpuSolver().wait();
                frames[skip]++;
                for (const Shot& sh : sim.shots)   // the shot of interest (cleared when the glide starts)
                    if (sh.main == (m == Mode::Trad)) shipX[skip] = sh.x;
            }
            sim.cpuSolver().wait();
            rec[skip] = sim.sismo;
        }
        // skip off leaves the CLO main shot's (decayed) wave in the field when the source vessel
        // fires; skip on clears it: compare with a tolerance there
        double mx = 0, d = 0;
        for (size_t i = 0; i < rec[0].size(); i++) {
            mx = std::max(mx, (double)std::fabs(rec[0][i]));
            d = std::max(d, (double)std::fabs(rec[0][i] - rec[1][i]));
        }
        std::printf("  %s: frames %d -> %d, shot source x %.2f / %.2f m, recordings max |diff| %.2e of %.3g\n",
                    m == Mode::Trad ? "Trad" : "CLO ", frames[0], frames[1], shipX[0], shipX[1], d, mx);
        CHECK(frames[1] * 2 < frames[0], "skip_gap did not shorten the cycle (%d vs %d frames)", frames[1], frames[0]);
        CHECK(std::fabs(shipX[0] - shipX[1]) < 1e-6, "shot fired at %.4f instead of %.4f m", shipX[1], shipX[0]);
        CHECK(mx > 0 && d <= (m == Mode::Trad ? 1e-6 : 1e-3) * mx, "recordings changed (%.2e of %.3g)", d, mx);
    }
}

// The injected target must end without a step: the minimum-phase pulse was cut at 3 periods,
// where it is still 1.2e-3 of its peak, and the step sent grid-scale rings out of the source
// (well visible at low frequency, where the pulse itself is smooth on the grid).
static void testPulseEnd() {
    std::printf("[pulse end] injected targets end smoothly and match the full pulse\n");
    const int n = 8 * kPulseRate;
    for (Wavelet w : kAllWavelets) {
        const std::vector<double> full = targetPulse(w, n), inj = injectedTarget(w, n);
        double dev = 0, jump = 0;
        for (int i = 0; i < n; i++) dev = std::max(dev, std::fabs(full[i] - inj[i]));
        // largest sample-to-sample change after the pulse (a smooth tail changes slowly)
        for (int i = 3 * kPulseRate; i < n; i++) jump = std::max(jump, std::fabs(inj[i] - inj[i - 1]));
        std::printf("  %-8s max |injected - full| %.1e  largest step after 3 periods %.1e\n", waveletName(w), dev, jump);
        CHECK(dev < 1e-5, "%s: injected pulse differs from the target by %.1e", waveletName(w), dev);
        CHECK(inj[n - 1] == 0.0, "%s: injected pulse does not end", waveletName(w));
    }
}

// A towed source moves while its pulse is injected; at low frequency the injection lasts
// seconds (8 periods: 4 s at 2 Hz). The source used to follow the ship from cell to cell, so
// crossing a cell boundary mid-pulse cut the source time function in one cell and started it
// in the next: a step that filled the wave field and the recordings with grid-scale noise.
static void testMovingSource() {
    std::printf("[moving source] 2 Hz shot from a towed source that crosses a cell boundary mid-pulse\n");
    double rel[2];
    for (int moving = 0; moving < 2; moving++) {
        Simulation sim;
        SimParams& p = sim.p;
        p.freq = 2;
        p.ship_speed_knots = moving ? 4.5f : 0.0f;
        sim.init(false);
        // source 1 m before a cell boundary: at 4.5 kn crossed ~0.4 s into the 4 s injection
        sim.onShipX((float)(std::floor((sim.sxShip - p.ship_src_dist) / sim.SCALE) * sim.SCALE + sim.SCALE - 1.0 + p.ship_src_dist));
        sim.startMode(Mode::Trad);
        double now = 0;
        while (sim.cycle_t * sim.dtPhy() < 2.0) { now += 1.0 / 60; sim.update(now, 1.0 / 60); }
        sim.cpuSolver().wait();
        const std::vector<float>& P = sim.cpuSolver().P();
        double rms = 0;
        for (float v : P) rms += (double)v * v;
        rms = std::sqrt(rms / P.size());
        rel[moving] = checkerRms(P, sim.gridW(), sim.gridH()) / rms;
    }
    std::printf("  checkerboard / field rms at 2 s: fixed ship %.2e, moving ship %.2e\n", rel[0], rel[1]);
    CHECK(rel[1] < 3 * rel[0] + 1e-4, "moving source leaves grid-scale noise (%.2e vs %.2e)", rel[1], rel[0]);
}

static void testDensity() {
    std::printf("[density] uniform density leaves P unchanged; a density step reflects with R = (r2 - r1) / (r2 + r1)\n");
    Setup s = makeSetup(1600, 1200, 2);
    std::fill(s.vsq.begin(), s.vsq.end(), 0.0625f);                      // 1500 m/s everywhere
    cpmlZ(s.H, 40, s.dt, s.oceanY, s.SCALE, false, s.bz, s.az);          // no free surface
    const int is = s.W / 2, js = (int)std::lround(300.0 / s.SCALE);      // source 300 m below the top
    const int jIf = js + (int)std::lround(150.0 / s.SCALE);              // density step 150 m below it
    const int ir = is + (int)std::lround(200.0 / s.SCALE);               // receiver 200 m to the side
    const int jImg = 2 * jIf - 1 - js;                                   // receiver mirrored in z = (jIf - 1/2) dh
    const int nSteps = 1800;                                             // 0.3 s: past the reflection
    auto run = [&](const std::vector<float>& rho, std::vector<double>& rec, std::vector<double>& img,
                   std::vector<float>* field) {
        CpuSolver cpu;
        cpu.init(s.W, s.H, 4, (size_t)(s.nRec * 2 + s.nObs) * kSismoStride);
        cpu.setMaterial(makeMaterial(s.vsq, rho, s.W, s.H));
        cpu.setCpml(s.bx, s.ax, s.bz, s.az);
        rec.clear(); img.clear();
        for (int k = 0; k < nSteps; k += 1) {
            auto st = makeSteps(s, k, 1, 1e9);
            st[0].sj0 = (float)js; st[0].si0 = (float)is; st[0].rec_valid = 0;
            BatchJob J = makeJob(s, st, 10);
            J.freeSurface = false;
            cpu.submit(J);
            cpu.wait();
            rec.push_back(cpu.P()[(size_t)js * s.W + ir]);
            img.push_back(cpu.P()[(size_t)jImg * s.W + ir]);
        }
        if (field) *field = cpu.P();
    };
    const size_t N = (size_t)s.W * s.H;
    std::vector<double> a, aImg, c, cImg, b, bImg;
    std::vector<float> fa, fc;
    run(std::vector<float>(N, 1.0f), a, aImg, &fa);
    run(std::vector<float>(N, 2.5f), c, cImg, &fc);
    double mx = 0, d = 0;
    for (size_t i = 0; i < N; i++) { mx = std::max(mx, (double)std::fabs(fa[i])); d = std::max(d, (double)std::fabs(fa[i] - fc[i])); }
    std::vector<float> rho(N, 1.0f);
    const float r1 = 1.0f, r2 = 2.0f;
    for (int j = jIf; j < s.H; j++) std::fill(rho.begin() + (size_t)j * s.W, rho.begin() + (size_t)(j + 1) * s.W, r2);
    run(rho, b, bImg, nullptr);
    // least-squares R from b - a = R * aImg
    double num = 0, den = 0, peak = 0;
    for (int k = 0; k < nSteps; k++) { num += (b[k] - a[k]) * aImg[k]; den += aImg[k] * aImg[k]; peak = std::max(peak, std::fabs(b[k])); }
    const double R = num / den, Rth = (r2 - r1) / (r2 + r1);
    double res = 0, refl = 0;
    for (int k = 0; k < nSteps; k++) {
        res = std::max(res, std::fabs(b[k] - a[k] - R * aImg[k]));
        refl = std::max(refl, std::fabs(R * aImg[k]));
    }
    std::printf("  uniform rho 1 vs 2.5: max |P diff| %.2e of %.3g\n", d, mx);
    std::printf("  density step 1 -> 2: R = %.4f (theory %.4f), misfit %.2f %% of the reflection\n", R, Rth, 100 * res / refl);
    CHECK(d <= 1e-5 * mx, "a uniform density changes P (%.2e)", d / mx);
    CHECK(std::fabs(R - Rth) < 0.01, "density reflection coefficient %.4f instead of %.4f", R, Rth);
    CHECK(res < 0.05 * refl, "reflected wave does not match the mirror source (%.1f %%)", 100 * res / refl);
}

// ── Model files ─────────────────────────────────────────────────────────────
namespace modeltest {
void put16(std::vector<uint8_t>& b, size_t o, int v) { b[o] = (uint8_t)((v >> 8) & 0xFF); b[o + 1] = (uint8_t)(v & 0xFF); }
void put32(std::vector<uint8_t>& b, size_t o, uint32_t v) {
    b[o] = (uint8_t)(v >> 24); b[o + 1] = (uint8_t)(v >> 16); b[o + 2] = (uint8_t)(v >> 8); b[o + 3] = (uint8_t)v;
}
uint32_t toIbm(float f) {
    if (f == 0.0f) return 0;
    uint32_t sign = f < 0 ? 0x80000000u : 0;
    double a = std::fabs((double)f);
    int ex = 64;
    while (a >= 1.0) { a /= 16.0; ex++; }
    while (a < 1.0 / 16.0) { a *= 16.0; ex--; }
    return sign | (uint32_t)ex << 24 | (uint32_t)std::lround(a * 16777216.0);
}
// The FWI program's layout: one trace per column, interval = dz * 1000, source X = x (scalar -10)
std::vector<uint8_t> segyModel(const GridModel& m, int format) {
    const size_t TB = 240 + (size_t)m.nz * 4;
    std::vector<uint8_t> b(3600 + (size_t)m.nx * TB, 0);
    put16(b, 3216, (int)std::lround(m.dz * 1000));
    put16(b, 3220, m.nz);
    put16(b, 3224, format);
    for (int ix = 0; ix < m.nx; ix++) {
        const size_t t = 3600 + (size_t)ix * TB;
        put16(b, t + 70, -10);
        put32(b, t + 72, (uint32_t)(int32_t)std::lround(ix * m.dx * 10));
        put16(b, t + 114, m.nz);
        for (int iz = 0; iz < m.nz; iz++) {
            const float v = m.at(ix, iz);
            uint32_t bits;
            if (format == 1) bits = toIbm(v); else std::memcpy(&bits, &v, 4);
            put32(b, t + 240 + (size_t)iz * 4, bits);
        }
    }
    return b;
}
void writeBytes(const std::filesystem::path& p, const void* d, size_t n) {
    std::ofstream f(p, std::ios::binary);
    f.write((const char*)d, (std::streamsize)n);
}
double maxDiff(const GridModel& a, const GridModel& b) {
    if (a.nx != b.nx || a.nz != b.nz) return 1e30;
    double d = 0;
    for (size_t i = 0; i < a.v.size(); i++) d = std::max(d, (double)std::fabs(a.v[i] - b.v[i]));
    return d;
}
} // namespace modeltest

static void testModelImport() {
    using namespace modeltest;
    std::printf("[model import] SEG-Y / raw / CSV velocity models, units, loading into the simulation\n");
    // 2 km x 600 m: water down to 200 m on the left, 120 m on the right, then 1800 m/s + gradient
    GridModel m;
    m.nx = 101; m.nz = 61; m.dx = 20; m.dz = 10;
    m.v.resize((size_t)m.nx * m.nz);
    auto seafloor = [&](double x) { return 200.0 - 80.0 * x / 2000.0; };
    for (int ix = 0; ix < m.nx; ix++)
        for (int iz = 0; iz < m.nz; iz++) {
            const double x = ix * m.dx, z = iz * m.dz;
            m.v[(size_t)ix * m.nz + iz] = z < seafloor(x) ? 1500.0f : (float)(1800.0 + 1.5 * (z - seafloor(x)));
        }
    const auto dir = std::filesystem::temp_directory_path() / ("fdtd_model_test_" + std::to_string(processId()));
    std::filesystem::create_directories(dir);
    auto u8 = [](const std::filesystem::path& p) { const std::u8string s = p.u8string(); return std::string(s.begin(), s.end()); };
    std::string err;

    for (int fmt : {5, 1}) {   // IEEE and IBM floats
        auto bytes = segyModel(m, fmt);
        const auto p = dir / (fmt == 5 ? "vel_ieee.sgy" : "vel_ibm.sgy");
        writeBytes(p, bytes.data(), bytes.size());
        SegyModelInfo info;
        const bool ok = probeSegyModel(u8(p), info, err);
        CHECK(ok, "SEG-Y probe (format %d): %s", fmt, err.c_str());
        GridModel r;
        const bool ok2 = ok && readSegyModel(u8(p), info.dx, info.dz, r, err);
        CHECK(ok2, "SEG-Y read (format %d): %s", fmt, err.c_str());
        const double d = ok2 ? maxDiff(m, r) : 1e30;
        std::printf("  SEG-Y format %d: %dx%d dx=%g dz=%g  max diff %.3g m/s\n", fmt, info.nx, info.nz, info.dx, info.dz, d);
        CHECK(info.nx == m.nx && info.nz == m.nz && info.dx == m.dx && info.dz == m.dz, "SEG-Y header (format %d)", fmt);
        CHECK(d < (fmt == 1 ? 1e-3 : 1e-6), "SEG-Y values (format %d): %.3g", fmt, d);
    }
    {   // raw float32, both orders
        std::vector<float> colOrder = m.v, rowOrder(m.v.size());
        for (int ix = 0; ix < m.nx; ix++)
            for (int iz = 0; iz < m.nz; iz++) rowOrder[(size_t)iz * m.nx + ix] = m.at(ix, iz);
        writeBytes(dir / "vel_col.bin", colOrder.data(), colOrder.size() * 4);
        writeBytes(dir / "vel_row.bin", rowOrder.data(), rowOrder.size() * 4);
        GridModel a, b;
        const bool okA = readRawModel(u8(dir / "vel_col.bin"), m.nx, m.nz, m.dx, m.dz, false, false, a, err);
        const bool okB = readRawModel(u8(dir / "vel_row.bin"), m.nx, m.nz, m.dx, m.dz, true, false, b, err);
        CHECK(okA && okB, "raw read: %s", err.c_str());
        std::printf("  raw float32: column order diff %.3g, row order diff %.3g\n", maxDiff(m, a), maxDiff(m, b));
        CHECK(maxDiff(m, a) == 0 && maxDiff(m, b) == 0, "raw values");
        GridModel bad;
        CHECK(!readRawModel(u8(dir / "vel_col.bin"), m.nx + 1, m.nz, m.dx, m.dz, false, false, bad, err), "raw size mismatch accepted");
    }
    {   // CSV in km/s with ';' and a decimal comma, plus a title row
        std::ofstream f(dir / "vel.csv", std::ios::binary);
        f << "# velocity model\n";
        for (int ix = 0; ix < m.nx; ix++) f << (ix ? ";" : "") << "x" << ix;
        f << "\n";
        char b[32];
        for (int iz = 0; iz < m.nz; iz++) {
            for (int ix = 0; ix < m.nx; ix++) {
                std::snprintf(b, sizeof(b), "%.4f", m.at(ix, iz) / 1000.0);
                std::string t = b;
                std::replace(t.begin(), t.end(), '.', ',');
                f << (ix ? ";" : "") << t;
            }
            f << "\r\n";
        }
        f.close();
        int nx = 0, nz = 0;
        const bool okP = probeAsciiModel(u8(dir / "vel.csv"), nx, nz, err);
        GridModel a;
        const bool ok = okP && readAsciiModel(u8(dir / "vel.csv"), m.dx, m.dz, a, err);
        CHECK(ok, "CSV read: %s", err.c_str());
        std::string note;
        const bool okU = ok && normalizeModelUnits(a, ModelQuantity::Velocity, note, err);
        CHECK(okU, "CSV units: %s", err.c_str());
        std::printf("  CSV (km/s, ';', decimal comma): %dx%d  max diff %.3g m/s  note: %s\n", nx, nz, okU ? maxDiff(m, a) : -1.0, note.c_str());
        CHECK(nx == m.nx && nz == m.nz && okU && maxDiff(m, a) < 0.01, "CSV values");
    }
    {   // load into the simulation (CPU only): domain, grid velocity, Gardner density, seafloor / OBS
        Simulation sim;
        sim.p.dh = 4;
        sim.OCEAN_Y = sim.p.domain_H * 0.166;
        sim.init(false);
        GridModel vel = m;
        const bool ok = sim.loadModel(vel, GridModel{}, err);
        CHECK(ok, "loadModel: %s", err.c_str());
        if (ok) {
            const double W = sim.p.domain_W, D = sim.p.domain_H - sim.OCEAN_Y;
            // grid node at x = 1000 m, 300 m below the sea surface
            const int i = (int)std::lround(1000.0 / sim.SCALE), j = (int)std::lround((sim.OCEAN_Y + 300.0) / sim.SCALE);
            const double zNode = j * sim.SCALE - sim.OCEAN_Y;
            const double vGrid = std::sqrt(sim.vsq[(size_t)j * sim.W_sim + i]) * 6000.0;
            const double vTrue = 1800.0 + 1.5 * (zNode - seafloor(i * sim.SCALE));
            const double rGrid = sim.rho[(size_t)j * sim.W_sim + i], rTrue = 0.31 * std::pow(vTrue, 0.25);
            const double rWater = sim.rho[(size_t)(sim.sjSurf() + 5) * sim.W_sim + i];
            const double sf = sim.seafloorDepth(1000.0) - sim.OCEAN_Y;
            std::printf("  loaded: domain %.0f m x %.0f m below the surface, v(1000, %.0f) = %.1f (model %.1f) m/s, "
                        "rho %.4f (Gardner %.4f), water rho %.2f, seafloor at x=1000: %.1f m (model %.1f)\n",
                        W, D, zNode, vGrid, vTrue, rGrid, rTrue, rWater, sf, seafloor(1000.0));
            CHECK(std::fabs(W - 2000) < 1e-3 && std::fabs(D - 600) < 0.5, "domain size %.1f x %.1f", W, D);
            CHECK(std::fabs(vGrid - vTrue) < 1.0, "grid velocity %.2f vs %.2f", vGrid, vTrue);
            CHECK(std::fabs(rGrid - rTrue) < 1e-3 && std::fabs(rWater - 1.03) < 1e-6, "Gardner density");
            // the model only knows the seafloor to within its sample interval dz
            CHECK(std::fabs(sf - seafloor(1000.0)) <= m.dz, "seafloor from the model %.1f vs %.1f", sf, seafloor(1000.0));
            sim.clearModel();
            CHECK(!sim.hasModel() && sim.p.geology == GeologyModel::Flat, "clearModel");
        }
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// Line simulation: one SEG-Y per receiver type holding every shot (FFID, source X, traces),
// and each shot independent of the ones before it (same traces as a line of that one shot).
namespace linetest {
int32_t be32(const std::vector<uint8_t>& b, size_t o) {
    return (int32_t)((uint32_t)b[o] << 24 | (uint32_t)b[o + 1] << 16 | (uint32_t)b[o + 2] << 8 | b[o + 3]);
}
int be16(const std::vector<uint8_t>& b, size_t o) { return (int16_t)(b[o] << 8 | b[o + 1]); }
float bef(const std::vector<uint8_t>& b, size_t o) { uint32_t u = (uint32_t)be32(b, o); float f; std::memcpy(&f, &u, 4); return f; }
std::vector<uint8_t> readFile(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
// Runs a line on the CPU; returns the line folder ("" on failure)
std::string runLine(double firstX, int n, double interval, const std::filesystem::path& root, std::string& alert,
                    Mode mode = Mode::Trad, float* srcOffset = nullptr) {
    Simulation sim;
    sim.p.sismo_ms = 300;
    sim.OCEAN_Y = sim.p.domain_H * 0.166;
    sim.init(false);
    Simulation::LineSettings ls;
    ls.firstX = firstX; ls.nShots = n; ls.interval = interval; ls.mode = mode;
    if (srcOffset) *srcOffset = sim.p.src_offset;
    const std::u8string u = root.u8string();
    ls.folder.assign(u.begin(), u.end());
    std::string err;
    if (!sim.startLine(ls, err)) { alert = err; return ""; }
    double now = 0;
    const auto t0 = std::chrono::steady_clock::now();   // wall clock: update() returns at once while a batch runs
    while (sim.lineActive() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(120)) {
        now += 1.0 / 60;
        sim.update(now, 1.0 / 60);
        std::this_thread::yield();
    }
    alert = !sim.notices.empty() ? sim.notices.back() : sim.alerts.empty() ? "" : sim.alerts.back();
    return sim.lineActive() ? "" : sim.lineFolder();
}
} // namespace linetest

// Velocity model drawn as an image: gray levels, merged colours, the model in the simulation
static void testImageModel() {
    std::printf("[image model] gray levels of an image -> velocities -> simulation\n");
    const auto dir = std::filesystem::temp_directory_path() / ("fdtd_image_test_" + std::to_string(processId()));
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    // 60 x 30: rows 0-9 black, 10-19 red (200,50,50), 20-29 green (0,162,0) - red and green both
    // have luma 95 - and a white 10 x 5 block at the bottom right
    report::Image im;
    im.w = 60; im.h = 30;
    im.rgb.assign((size_t)im.w * im.h * 3, 0);
    for (int y = 0; y < im.h; y++)
        for (int x = 0; x < im.w; x++) {
            uint8_t* p = &im.rgb[((size_t)y * im.w + x) * 3];
            if (y >= 25 && x >= 50) { p[0] = p[1] = p[2] = 255; }
            else if (y >= 20) { p[1] = 162; }
            else if (y >= 10) { p[0] = 200; p[1] = 50; p[2] = 50; }
        }
    std::string err;
    const auto png = dir / "model.png";
    CHECK(report::writePng(png.string(), im, err), "test image not written: %s", err.c_str());
    GrayImage g;
    const bool ok = loadGrayImage(png.string(), g, err);
    CHECK(ok, "image not read: %s", err.c_str());
    if (!ok) return;
    const std::vector<int> lv = g.levels();
    std::printf("  %dx%d px, levels:", g.w, g.h);
    for (int l : lv) std::printf(" %d (%d px)", l, g.count[l]);
    std::printf(", %d colours\n", g.colours);
    CHECK(g.w == 60 && g.h == 30, "size %dx%d", g.w, g.h);
    CHECK(lv == std::vector<int>({0, 95, 255}), "gray levels not 0 / 95 / 255");
    CHECK(g.count[0] == 600 && g.count[95] == 1150 && g.count[255] == 50, "pixel counts %d / %d / %d", g.count[0], g.count[95], g.count[255]);
    CHECK(g.colours == 4, "%d colours (red and green share gray 95: expected 4 colours for 3 levels)", g.colours);

    std::array<float, 256> vel{};
    vel[0] = 1500; vel[95] = 2500; vel[255] = 4000;
    GridModel m = modelFromGray(g, vel, 1180, 580, "model.png");   // 20 m per pixel
    CHECK(m.nx == 60 && m.nz == 30 && std::fabs(m.dx - 20) < 1e-9 && std::fabs(m.dz - 20) < 1e-9, "grid %dx%d dx %g dz %g", m.nx, m.nz, m.dx, m.dz);
    Simulation sim;
    sim.init(false);
    CHECK(sim.loadModel(m, GridModel{}, err), "model not loaded: %s", err.c_str());
    sim.alerts.clear();
    const GridModel& v = sim.modelVelocity();
    // Inside each band (away from the bilinear edges) and in the white block
    const double a = v.sample(300, 100), b = v.sample(300, 300), c = v.sample(300, 500), d = v.sample(1150, 560);
    std::printf("  model: %.0f / %.0f / %.0f / %.0f m/s; domain %.0f x %.0f m, seafloor at x=300: %.0f m\n", a, b, c, d, sim.p.domain_W,
                sim.p.domain_H, sim.seafloorBelowSurface(300));
    CHECK(a == 1500 && b == 2500 && c == 2500 && d == 4000, "velocities %.0f %.0f %.0f %.0f", a, b, c, d);
    const auto vr = sim.modelVelocityRange();   // kept from loadModel (the panel reads it every frame)
    CHECK(vr.first == 1500 && vr.second == 4000, "velocity range %.0f - %.0f", vr.first, vr.second);
    {   // "Modeli kaydet": the loaded model as SEG-Y, opened again the way "Hız modeli yükle" does
        const auto segy = dir / "image_model.segy";
        const bool wrote = writeSegyModel(segy.string(), v, ModelQuantity::Velocity, err);
        SegyModelInfo info;
        GridModel back;
        const bool read = wrote && probeSegyModel(segy.string(), info, err) && readSegyModel(segy.string(), info.dx, info.dz, back, err);
        bool same = read && back.nx == v.nx && back.nz == v.nz && std::fabs(back.dx - v.dx) < 1e-6 && std::fabs(back.dz - v.dz) < 1e-6;
        for (size_t i = 0; same && i < v.v.size(); i++) same = back.v[i] == v.v[i];
        std::printf("  saved model: %dx%d, dx %g, dz %g read back %s\n", back.nx, back.nz, back.dx, back.dz, same ? "identical" : "DIFFERENT");
        CHECK(same, "saved model does not read back: %s", err.c_str());
    }
    CHECK(std::fabs(sim.p.domain_W - 1180) < 1 && std::fabs(sim.seafloorBelowSurface(300) - 190) <= 12,
          "domain / seafloor not taken from the image (%.0f m, %.0f m)", sim.p.domain_W, sim.seafloorBelowSurface(300));
    {   // Larger than the 40 million pixels once allowed, and read in several bands: a 24-bit
        // BMP of 24000 x 3000 (72 Mpx), left half black, right half white, one gray row in the middle
        const int W = 24000, H = 3000, stride = W * 3;
        const auto bmp = dir / "big.bmp";
        {
            std::ofstream f(bmp, std::ios::binary);
            auto u32 = [&](uint32_t v) { f.write((const char*)&v, 4); };
            auto u16 = [&](uint16_t v) { f.write((const char*)&v, 2); };
            f.write("BM", 2); u32(54u + (uint32_t)stride * H); u32(0); u32(54);
            u32(40); u32(W); u32((uint32_t)-H); u16(1); u16(24); u32(0); u32((uint32_t)stride * H); u32(2835); u32(2835); u32(0); u32(0);
            std::vector<uint8_t> row(stride);
            for (int y = 0; y < H; y++) {
                for (int x = 0; x < W; x++) std::memset(&row[(size_t)x * 3], y == H / 2 ? 128 : x < W / 2 ? 0 : 255, 3);
                f.write((const char*)row.data(), stride);
            }
        }
        GrayImage big;
        const bool okBig = loadGrayImage(bmp.string(), big, err);
        std::printf("  %dx%d BMP (%.0f Mpx): %s, levels 0: %d, 128: %d, 255: %d px\n", W, H, W * (double)H / 1e6, okBig ? "read" : err.c_str(),
                    big.count[0], big.count[128], big.count[255]);
        CHECK(okBig && big.w == W && big.h == H && big.count[128] == W && big.count[0] == (H - 1) * (W / 2) && big.count[255] == (H - 1) * (W / 2)
                  && big.gray[(size_t)(H / 2) * W + 7] == 128 && big.gray[(size_t)(H - 1) * W + W - 1] == 255,
              "large image not read correctly: %s", err.c_str());
        std::filesystem::remove(bmp, ec);
    }
    // Not an image
    const auto txt = dir / "not_an_image.png";
    { std::ofstream(txt) << "hello"; }
    GrayImage bad;
    CHECK(!loadGrayImage(txt.string(), bad, err) && !err.empty(), "a text file was read as an image");
    std::filesystem::remove_all(dir, ec);
}

// Hand-drawn model: boundary fill, lines that stop a flood fill, undo, palette, model
static void testModelCanvas() {
    std::printf("[model drawing] boundary, line, fill, undo, palette -> model\n");
    ModelCanvas cv;
    cv.initDefault(200, 100);   // water over "Tortul 1" from row 35
    CHECK(cv.at(10, 10) == 0 && cv.at(10, 50) == 1, "default canvas: water over sediment");
    // Boundary from (0, 60) to (200, 80): below it layer 3
    cv.snapshot();
    cv.fillBelow({{150, 75}, {50, 65}}, 3);   // unsorted points, extended flat to the edges
    CHECK(cv.at(0, 64) == 1 && cv.at(0, 66) == 3, "left edge: flat extension of the first point (y 65)");
    CHECK(cv.at(100, 69) == 1 && cv.at(100, 71) == 3, "x = 100: boundary at y 70");
    CHECK(cv.at(199, 74) == 1 && cv.at(199, 76) == 3, "right edge: flat extension of the last point (y 75)");
    // A vertical line splits the water; a fill on the left stays on the left
    cv.snapshot();
    cv.line(100, 0, 100, 34, 1, 2);
    const int n = cv.floodFill(10, 10, 4);
    CHECK(cv.at(10, 10) == 4 && cv.at(150, 10) == 0, "the line did not stop the fill");
    CHECK(n > 0 && n < 100 * 35, "filled %d pixels", n);
    // Undo the fill and the line, redo one step
    CHECK(cv.undo() && cv.at(10, 10) == 0 && cv.at(100, 10) == 0, "undo did not restore the canvas");
    CHECK(cv.redo() && cv.at(100, 10) == 2 && cv.at(10, 10) == 4, "redo did not reapply");
    // Remove palette entry 2 (the line): its pixels go to 0, entries above move down
    const std::vector<int> before = cv.counts();
    cv.removeEntry(2, 0);
    const std::vector<int> after = cv.counts();
    CHECK(cv.palette.size() == 5 && after[0] == before[0] + before[2] && after[2] == before[3] && cv.palette[2].name == "Kireçtaşı",
          "palette removal renumbered wrongly");
    // Model: velocities by layer, 1 m per pixel
    GridModel m = cv.toModel(199, 99, "Çizim");
    CHECK(m.nx == 200 && m.nz == 100 && std::fabs(m.dx - 1) < 1e-9, "model grid %dx%d dx %g", m.nx, m.nz, m.dx);
    CHECK(m.at(150, 10) == 1500 && m.at(10, 10) == cv.palette[3].velocity && m.at(100, 90) == cv.palette[2].velocity,
          "model velocities %g %g %g", m.at(150, 10), m.at(10, 10), m.at(100, 90));
    // Back from a velocity grid (the salt model): one layer per velocity
    Simulation sim;
    sim.init(false);
    int j0 = 0, nz = 0;
    const std::vector<float> rows = sim.nodeVelocities(j0, nz);   // what "Mevcut modeli aç" reads
    ModelCanvas c2;
    c2.fromVelocity(rows.data(), sim.W_sim, nz, 300, 100);
    std::printf("  from the salt model: %zu layers:", c2.palette.size());
    for (auto& pe : c2.palette) std::printf(" %.0f", pe.velocity);
    std::printf("\n");
    CHECK(c2.palette.size() == 4 && c2.palette.front().velocity == 1500 && c2.palette.back().velocity == 4080,
          "salt model gave %zu layers", c2.palette.size());

    // Drawing file: save, open into another canvas, identical; bad files rejected untouched
    cv.palette[1].name = "Şeyl ğüıöç";
    cv.palette[1].rgb = 0x12AB34;
    const std::string js = cv.toJson(1234.5, 567);
    ModelCanvas c3;
    double w3 = 0, d3 = 0;
    std::string err;
    const bool opened = c3.fromJson(js, w3, d3, err);
    bool same = opened && c3.w == cv.w && c3.h == cv.h && c3.px == cv.px && c3.palette.size() == cv.palette.size();
    for (size_t i = 0; same && i < cv.palette.size(); i++)
        same = c3.palette[i].name == cv.palette[i].name && c3.palette[i].velocity == cv.palette[i].velocity && c3.palette[i].rgb == cv.palette[i].rgb;
    std::printf("  drawing file: %zu bytes for %dx%d pixels, %zu layers; read back %s\n", js.size(), cv.w, cv.h, cv.palette.size(),
                same ? "identical" : "DIFFERENT");
    CHECK(same && w3 == 1234.5 && d3 == 567, "drawing file did not round-trip: %s", err.c_str());
    ModelCanvas c4 = c3;
    double w4 = 1, d4 = 1;
    CHECK(!c4.fromJson("{not json", w4, d4, err) && !c4.fromJson("{\"format\":\"something else\"}", w4, d4, err), "bad files accepted");
    std::string cut = js;
    cut.replace(cut.find("\"pixels_rle\""), std::string::npos, "\"pixels_rle\": [0, 5]}");
    CHECK(!c4.fromJson(cut, w4, d4, err) && c4.px == c3.px && w4 == 1, "a truncated drawing changed the canvas (%s)", err.c_str());
}

// Boundary reflections. The same uniform model runs in its own domain and in one 1200 m
// larger on every side (deeper by 1668 m, so that the sea surface sits at the same place in
// its grid cell); the streamer records differ only by what the small domain's boundaries sent
// back. The absorbing layers lie outside the model: with the free surface off the top one
// was the air strip alone (19 cells for a 400 m model) and reflected ~10 %.
static double boundaryReflection(float v, bool freeSurface, float freq) {
    std::vector<float> rec[2];
    int nrec = 0, ns = 0;
    for (int big = 0; big < 2; big++) {
        Simulation sim;
        sim.p.free_surface = freeSurface;
        sim.p.ship_speed_knots = 0;
        sim.p.expanding_box = false;
        sim.p.freq = freq;
        sim.p.sismo_ms = 600;
        sim.init(false);
        const double W = 1200 + (big ? 2400 : 0), D = 400 + (big ? 1668 : 0);
        GrayImage g;
        g.w = (int)(W / 4) + 1; g.h = (int)(D / 4) + 1;
        g.gray.assign((size_t)g.w * g.h, 0);
        std::array<float, 256> vel{};
        vel[0] = v;
        std::string err;
        if (!sim.loadModel(modelFromGray(g, vel, W, D, "uniform"), GridModel{}, err)) return 1;
        sim.alerts.clear();
        sim.p.obs_enabled = false;
        sim.onShipX((float)(700 + (big ? 1200 : 0)));
        sim.startMode(Mode::Trad);
        double now = 0;
        while (sim.cycle_t < sim.sismoSteps()) { now += 1.0 / 60; sim.update(now, 1.0 / 60); sim.cpuSolver().wait(); }
        for (int i = 0; i < 3; i++) { now += 1.0 / 60; sim.update(now, 1.0 / 60); sim.cpuSolver().wait(); }
        rec[big].assign(sim.sismo.begin(), sim.sismo.begin() + (size_t)sim.N_REC * sim.sismoStride());
        nrec = sim.N_REC;
        ns = sim.sismoSamples();
    }
    double mx = 0, d = 0;
    for (int r = 0; r < nrec; r++)
        for (int s = 0; s < ns; s++) {
            const size_t k = (size_t)r * ns + s;   // the stride is the sample count
            mx = std::max(mx, (double)std::fabs(rec[1][k]));
            d = std::max(d, (double)std::fabs(rec[0][k] - rec[1][k]));
        }
    return mx > 0 ? d / mx : 1;
}

// Cell average: a cell crossed by a boundary takes the mean bulk modulus and density of its
// parts; cells away from boundaries keep the layer values; off = the value at the node.
static void testCellAverage() {
    std::printf("[cellavg] model averaged over each grid cell\n");
    {   // built-in flat model: seafloor at 0.52 H = 312 m, on the node of row 78 (cell 310-314 m)
        const int W = 51, H = 151;
        std::vector<float> v, r, v0, r0;
        fillPresetModel(v, r, W, H, 4.0, GeologyModel::Flat, 200, 600, true);
        fillPresetModel(v0, r0, W, H, 4.0, GeologyModel::Flat, 200, 600, false);
        const double vw = 0.25, vs = 0.35, rw = gardnerDensity(vw * kVelocityNorm), rs = gardnerDensity(vs * kVelocityNorm);
        const double want = (0.5 * rw * vw * vw + 0.5 * rs * vs * vs) / (0.5 * rw + 0.5 * rs);
        const size_t c = (size_t)78 * W + 20;
        std::printf("  flat model, cell on the seafloor: v^2 %.5f (half water, half sediment %.5f), point value %.5f\n", v[c], want, v0[c]);
        CHECK(std::fabs(v[c] - want) < 1e-5 && std::fabs(r[c] - 0.5 * (rw + rs)) < 1e-5, "half cell %.5f vs %.5f", v[c], want);
        CHECK(std::fabs(v0[c] - vs * vs) < 1e-6, "point value at the seafloor node");
        bool same = true;
        for (int j : {10, 60, 76, 80, 120})
            same = same && v[(size_t)j * W + 20] == v0[(size_t)j * W + 20] && r[(size_t)j * W + 20] == r0[(size_t)j * W + 20];
        CHECK(same, "cells away from the boundaries changed");
    }
    {   // image model, 12 degree dipping boundary, 0.5 m pixels, 4 m grid: every column keeps the
        // depth integral of the bulk modulus; the boundary cells lie between the two layers
        const double Wm = 400, Dm = 200, pix = 0.5, dip = std::tan(12.0 * 3.14159265358979 / 180.0);
        GrayImage g;
        g.w = (int)(Wm / pix) + 1; g.h = (int)(Dm / pix) + 1;
        g.gray.assign((size_t)g.w * g.h, 0);
        for (int y = 0; y < g.h; y++)
            for (int x = 0; x < g.w; x++) g.gray[(size_t)y * g.w + x] = y * pix >= 60 + dip * x * pix ? 255 : 0;
        std::array<float, 256> vel{};
        vel[0] = 1500; vel[255] = 2500;
        Simulation sim;
        sim.p.dh = 4;
        sim.init(false);
        std::string err;
        const bool ok = sim.loadModel(modelFromGray(g, vel, Wm, Dm, "dip"), GridModel{}, err);
        CHECK(ok, "load: %s", err.c_str());
        if (!ok) return;
        const double Kw = 1.03 * 1500.0 * 1500.0, Ks = gardnerDensity(2500) * 2500.0 * 2500.0;
        double worst = 0;
        int mixed = 0, outside = 0;
        const int j0 = (int)std::ceil(sim.OCEAN_Y / sim.SCALE) + 1, j1 = sim.H_sim - 2;
        for (int i = 2; i < sim.W_sim - 2; i++) {
            const double x = i * sim.SCALE, zb = 60 + dip * x;
            double grid = 0;
            for (int j = j0; j <= j1; j++) {
                const size_t k = (size_t)j * sim.W_sim + i;
                const double v = std::sqrt((double)sim.vsq[k]) * kVelocityNorm, K = sim.rho[k] * v * v;
                grid += K * sim.SCALE;
                if (v > 1500.5 && v < 2499.5) mixed++;
                if (v < 1499.5 || v > 2500.5) outside++;
            }
            const double za = (j0 - 0.5) * sim.SCALE - sim.OCEAN_Y, zc = (j1 + 0.5) * sim.SCALE - sim.OCEAN_Y;
            const double exact = Kw * (std::clamp(zb, za, zc) - za) + Ks * (zc - std::clamp(zb, za, zc));
            worst = std::max(worst, std::fabs(grid - exact) / exact);
        }
        std::printf("  image model, 12 degree boundary: %d boundary cells with mixed values, %d outside the layers, "
                    "column integral of K within %.3f %%\n", mixed, outside, 100 * worst);
        CHECK(outside == 0 && mixed > sim.W_sim / 2, "boundary cells (%d mixed, %d outside)", mixed, outside);
        CHECK(worst < 0.003, "column integral of K off by %.3f %%", 100 * worst);
    }
    SimParams p, q;
    p.cell_average = false;
    double shipX = 0;
    std::string err;
    CHECK(paramsFromJson(paramsToJson(p, 500), q, shipX, err) && !q.cell_average, "cell average setting not kept in the parameter file");
}

// Boundaries without pixel steps: a straight boundary drawn in pixels comes back straight
// (its position from the pixel values, column by column or row by row, within a small part
// of a pixel of the true line instead of up to half a pixel off), a model with gradients is
// left alone, and the simulation solves the smoothed copy while keeping and saving the original.
static void testSmoothBoundaries() {
    std::printf("[smooth boundaries] layer boundaries of image models without the pixel staircase\n");
    const float va = 1500, vb = 2400;
    auto K = [](double v) { return (double)gardnerDensity(v) * v * v; };
    const double Ka = K(va), Kb = K(vb);
    auto share = [&](double Kp) { return std::clamp((Kb - Kp) / (Kb - Ka), 0.0, 1.0); };   // share of the upper value
    // up: drawn at 1/up of the resolution and scaled up (steps `up` pixels high), as the
    // Gokova image (2000 x 640 drawn, 7000 x 2240 given)
    struct Case { double deg; bool steep; int up; double limit; };
    for (const Case cs : {Case{2.0, false, 1, 0.08}, Case{20.0, false, 1, 0.08}, Case{70.0, true, 1, 0.08}, Case{2.0, false, 4, 0.25},
                          Case{20.0, false, 4, 0.25}}) {
        GridModel m;
        m.nx = 1200; m.nz = 600; m.dx = m.dz = 1;
        m.v.resize((size_t)m.nx * m.nz);
        const double t = std::tan(cs.deg * 3.14159265358979 / 180.0);
        auto truePos = [&](double line) { return cs.steep ? 300.0 + (line - 100) / t : 100.0 + t * line; };   // z(x), or x(z) when steep
        const int f = cs.up;
        auto coarse = [&](int i) { return (i / f) * f + (f - 1) / 2.0; };   // centre of the drawn (coarse) pixel
        for (int ix = 0; ix < m.nx; ix++)
            for (int iz = 0; iz < m.nz; iz++)
                m.v[(size_t)ix * m.nz + iz] = (cs.steep ? coarse(ix) >= truePos(coarse(iz)) : coarse(iz) >= truePos(coarse(ix))) ? vb : va;
        GridModel s = m, rho;
        const BoundaryStats st = smoothBoundaries(s, &rho);
        double before = 0, after = 0;
        const int nLines = cs.steep ? m.nz : m.nx, nPos = cs.steep ? m.nx : m.nz;
        for (int L = 60; L < nLines - 60; L++) {   // away from the ends of the boundary
            const double z = truePos(L);
            if (z < 20 || z > nPos - 20) continue;
            double sa = 0, sb = 0;
            for (int p = 0; p < nPos; p++) {
                const size_t i = cs.steep ? (size_t)p * m.nz + L : (size_t)L * m.nz + p;
                sa += share(K(m.v[i]));
                sb += share((double)rho.v[i] * s.v[i] * s.v[i]);
            }
            // boundary position from the pixels: (upper pixels' shares) - 1/2; the staircase is up to 1/2 pixel off
            before = std::max(before, std::fabs(sa - 0.5 - z));
            after = std::max(after, std::fabs(sb - 0.5 - z));
        }
        std::printf("  %4.0f degrees, steps %d px high: %d boundary, %zu pixels changed; largest offset from the true line %.3f px "
                    "(pixel steps: %.3f px)\n", cs.deg, f, st.boundaries, st.pixels, after, before);
        CHECK(st.applicable && st.boundaries >= 1, "%.0f degrees: boundary not smoothed", cs.deg);
        CHECK(after < cs.limit, "%.0f degrees, %d px steps: smoothed boundary %.3f px off the line", cs.deg, f, after);
    }
    {   // a curved boundary (arc of radius 800 px, dips 0 to 39 degrees) is not pulled off its curve
        GridModel m;
        m.nx = 1200; m.nz = 600; m.dx = m.dz = 1;
        m.v.resize((size_t)m.nx * m.nz);
        auto arc = [](double x) { return -500.0 + std::sqrt(800.0 * 800.0 - (x - 600.0) * (x - 600.0)); };
        for (int ix = 0; ix < m.nx; ix++)
            for (int iz = 0; iz < m.nz; iz++) m.v[(size_t)ix * m.nz + iz] = iz >= arc(ix) ? vb : va;
        GridModel s = m, rho;
        smoothBoundaries(s, &rho);
        // rms: where a step is long (the top of the arc) the pixels do not say where in it the
        // curve lies, for any method
        double before = 0, after = 0, maxA = 0, maxB = 0;
        int cnt = 0;
        for (int ix = 100; ix <= 1100; ix++) {
            double sa = 0, sb = 0;
            for (int iz = 0; iz < m.nz; iz++) {
                const size_t i = (size_t)ix * m.nz + iz;
                sa += share(K(m.v[i]));
                sb += share((double)rho.v[i] * s.v[i] * s.v[i]);
            }
            const double eb = sa - 0.5 - arc(ix), ea = sb - 0.5 - arc(ix);
            before += eb * eb; after += ea * ea; cnt++;
            maxB = std::max(maxB, std::fabs(eb)); maxA = std::max(maxA, std::fabs(ea));
        }
        before = std::sqrt(before / cnt); after = std::sqrt(after / cnt);
        std::printf("  arc of radius 800 px: offset from the curve rms %.3f px, largest %.3f px (pixel steps: rms %.3f, largest %.3f px)\n",
                    after, maxA, before, maxB);
        CHECK(after < 0.5 * before && maxA < 0.6, "curved boundary: rms %.3f px (steps %.3f), largest %.3f px", after, before, maxA);
    }
    {   // gradient: left as it is
        GridModel g;
        g.nx = 50; g.nz = 400; g.dx = g.dz = 1;
        g.v.resize((size_t)g.nx * g.nz);
        for (int ix = 0; ix < g.nx; ix++)
            for (int iz = 0; iz < g.nz; iz++) g.v[(size_t)ix * g.nz + iz] = 1500.0f + 2.0f * iz;
        const std::vector<float> before = g.v;
        const BoundaryStats st = smoothBoundaries(g);
        CHECK(!st.applicable && g.v == before, "gradient model changed (applicable %d, %zu pixels)", (int)st.applicable, st.pixels);
    }
    {   // in the simulation: on by default, the original kept, off = the original
        const double Wm = 600, Dm = 200, dip = std::tan(3.0 * 3.14159265358979 / 180.0);
        GrayImage img;
        img.w = 601; img.h = 201;
        img.gray.assign((size_t)img.w * img.h, 0);
        for (int y = 0; y < img.h; y++)
            for (int x = 0; x < img.w; x++) img.gray[(size_t)y * img.w + x] = y >= 80 + dip * x ? 255 : 0;
        std::array<float, 256> vel{};
        vel[0] = 1500; vel[255] = 2400;
        Simulation sim;
        sim.p.dh = 1;
        sim.init(false);
        std::string err;
        const bool ok = sim.loadModel(modelFromGray(img, vel, Wm, Dm, "dip"), GridModel{}, err);
        CHECK(ok, "load: %s", err.c_str());
        if (!ok) return;
        const std::vector<float> on = sim.vsq;
        const BoundaryStats stOn = sim.smoothStats();
        bool origKept = true;
        for (float v : sim.modelVelocity().v) origKept = origKept && (v == 1500 || v == 2400);
        sim.p.smooth_boundaries = false;
        sim.onSmoothBoundaries();
        const std::vector<float> off = sim.vsq;
        size_t differ = 0;
        for (size_t k = 0; k < on.size(); k++) differ += on[k] != off[k];
        std::printf("  simulation: %d boundary, %zu model pixels smoothed, %zu grid cells differ from the stepped model; saved model unchanged: %s\n",
                    stOn.boundaries, stOn.pixels, differ, origKept ? "yes" : "NO");
        CHECK(origKept && stOn.pixels > 100 && differ > 100 && sim.smoothStats().pixels == 0, "smoothing in the simulation");
    }
    SimParams p, q;
    p.smooth_boundaries = false;
    double shipX = 0;
    std::string err;
    CHECK(paramsFromJson(paramsToJson(p, 500), q, shipX, err) && !q.smooth_boundaries, "setting not kept in the parameter file");
}

// Staircase scattering of a dipping interface: the same sharp image model (0.5 m pixels) at
// dh 4 with and without the cell average, and at dh 1 as the reference. Writes for each run
// the streamer gather, a wavefield snapshot and the grid velocity as float32 files plus a
// text index, for the plotting script.
// flatAt >= 0: flat layers instead, at 300 + flatAt and 400 + flatAt m (0 = on a 4 m node);
// -2: the built-in salt dome model (1200 m x 600 m domain) instead of an image.
static void scatterDemo(const std::string& outDir, double flatAt) {
    namespace fs = std::filesystem;
    fs::create_directories(fs::u8path(outDir));
    const double W = 1200, D = 500, pix = 0.5, tSnap = 0.26;
    GrayImage g;
    g.w = (int)(W / pix) + 1; g.h = (int)(D / pix) + 1;
    g.gray.assign((size_t)g.w * g.h, 0);
    const double dip = std::tan(12.0 * 3.14159265358979 / 180.0);
    for (int y = 0; y < g.h; y++)
        for (int x = 0; x < g.w; x++) {
            const double xm = x * pix, zm = y * pix;
            const bool flat = flatAt >= 0;
            const double top = flat ? 300 + flatAt : 80 + dip * xm;                                             // dipping seafloor (12 degrees)
            const double dome = flat ? 400 + flatAt : 400 - 100 * std::exp(-std::pow((xm - 600) / 130.0, 2));  // curved deeper layer
            g.gray[(size_t)y * g.w + x] = zm >= dome ? 255 : zm >= top ? 128 : 0;
        }
    std::array<float, 256> vel{};
    vel[0] = 1500; vel[128] = 2400; vel[255] = 3600;
    std::ofstream idx(fs::u8path(outDir) / "index.txt");
    struct Run { const char* name; float dh; bool avg; };
    for (const Run& r : {Run{"old_dh4", 4, false}, Run{"new_dh4", 4, true}, Run{"old_dh1", 1, false}, Run{"ref_dh1", 1, true}}) {
        const auto t0 = std::chrono::steady_clock::now();
        Simulation sim;
        sim.engine = Engine::Cpu;
        sim.p.dh = r.dh;
        sim.p.cell_average = r.avg;
        sim.p.free_surface = false;
        sim.p.ship_speed_knots = 0;
        sim.p.expanding_box = false;
        sim.p.freq = 50;
        sim.p.sismo_ms = 600;
        sim.p.speed_ms = 2;
        std::string err;
        if (flatAt == -2.0) {
            sim.p.geology = GeologyModel::Salt;
            sim.p.domain_W = 1200;
            sim.p.domain_H = 600;
            sim.OCEAN_Y = 100;   // a node of both grids, like the source (0.166 x 600 would be 99.6)
            sim.init(false);
        } else {
            sim.init(false);
            if (!sim.loadModel(modelFromGray(g, vel, W, D, "dip"), GridModel{}, err)) { std::printf("load failed: %s\n", err.c_str()); return; }
        }
        sim.alerts.clear();
        sim.p.obs_enabled = false;
        sim.p.source_depth = 8;
        sim.onShipX(1102);   // source at x = 1052 m, 8 m deep: a node of both grids (the source snaps to a node)
        sim.startMode(Mode::Trad);
        double now = 0;
        std::vector<float> snap;
        double tGot = 0;
        while (sim.cycle_t < sim.sismoSteps()) {
            now += 1.0 / 60;
            sim.update(now, 1.0 / 60);
            sim.cpuSolver().wait();
            if (snap.empty() && sim.cycle_t * sim.dtPhy() >= tSnap) {
                tGot = sim.cycle_t * sim.dtPhy();
                const auto& P = sim.cpuSolver().P();
                snap.resize((size_t)sim.W_sim * sim.H_sim);
                for (int j = 0; j < sim.H_sim; j++)
                    for (int i = 0; i < sim.W_sim; i++)
                        snap[(size_t)j * sim.W_sim + i] = P[(size_t)(j + sim.padTop()) * sim.gridW() + i + sim.padX()];
            }
        }
        for (int i = 0; i < 3; i++) { now += 1.0 / 60; sim.update(now, 1.0 / 60); sim.cpuSolver().wait(); }
        const int ns = sim.sismoSamples();
        std::vector<float> gather((size_t)sim.N_REC * ns);
        for (int k = 0; k < sim.N_REC; k++)
            for (int s = 0; s < ns; s++) gather[(size_t)k * ns + s] = sim.sismo[(size_t)k * sim.sismoStride() + s];
        std::vector<float> v(sim.vsq.size());
        for (size_t k = 0; k < v.size(); k++) v[k] = (float)(std::sqrt((double)sim.vsq[k]) * kVelocityNorm);
        auto dump = [&](const std::string& f, const std::vector<float>& a) {
            std::ofstream o(fs::u8path(outDir) / f, std::ios::binary);
            o.write((const char*)a.data(), (std::streamsize)(a.size() * sizeof(float)));
        };
        dump(std::string(r.name) + "_gather.f32", gather);
        dump(std::string(r.name) + "_snap.f32", snap);
        dump(std::string(r.name) + "_vel.f32", v);
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        idx << r.name << " " << r.dh << " " << sim.W_sim << " " << sim.H_sim << " " << sim.N_REC << " " << ns << " "
            << sim.OCEAN_Y << " " << tGot << " " << secs << "\n";
        std::printf("  %s: grid %dx%d, %d receivers x %d samples, snapshot at %.4f s, %.1f s\n", r.name, sim.W_sim, sim.H_sim,
                    sim.N_REC, ns, tGot, secs);
    }
}

// The same comparison on a user's image model, one shot:
//   --imagerun OUTDIR IMAGE WIDTH_M DEPTH_M X0 X1 SHOT_X RECORD_S GRAY=VEL,GRAY=VEL,... [OPTIONS] [RUN,RUN,...]
// The image is cropped to X0..X1 m. OPTIONS, comma separated: "flip" mirrors it, so the
// streamer that trails the source lies on its right in the image's own coordinates; "nofs"
// turns the free surface off; "steps" keeps the image's pixel steps (no boundary smoothing;
// the old_ runs never smooth); "floorsrc" puts the source on the node at or before it, with
// the streamer where it belongs, as v2.11 and older did ("-" for none). Run names: old_dh4, new_dh4,
// old_dh2, new_dh2, ref_dh1, all by default); the source (20 m deep, minimum phase, 50 Hz) and the
// sea surface are put on nodes of every grid so the runs differ only in the grid. Free
// surface on; streamer 48 x 12.5 m, 20 m deep. Snapshots at 0.5, 0.8 and 1.1 s.
static void imageRun(int argc, char** argv) {
    namespace fs = std::filesystem;
    if (argc < 11) { std::printf("usage: --imagerun OUTDIR IMAGE WIDTH_M DEPTH_M X0 X1 SHOT_X RECORD_S GRAY=VEL,...\n"); return; }
    const std::string outDir = argv[2];
    const double Wfull = std::atof(argv[4]), D = std::atof(argv[5]), x0 = std::atof(argv[6]), x1 = std::atof(argv[7]);
    const double shotX = std::atof(argv[8]), rec = std::atof(argv[9]);
    std::array<float, 256> vel{};
    {
        std::string s = argv[10];
        size_t pos = 0;
        while (pos < s.size()) {
            size_t e = s.find(',', pos);
            if (e == std::string::npos) e = s.size();
            const std::string item = s.substr(pos, e - pos);
            const size_t eq = item.find('=');
            if (eq != std::string::npos) vel[std::clamp(std::atoi(item.substr(0, eq).c_str()), 0, 255)] = (float)std::atof(item.substr(eq + 1).c_str());
            pos = e + 1;
        }
    }
    GrayImage full, g;
    std::string err;
    if (!loadGrayImage(argv[3], full, err)) { std::printf("image: %s\n", err.c_str()); return; }
    const double pix = Wfull / (full.w - 1);
    const int c0 = (int)std::lround(x0 / pix), c1 = std::min(full.w - 1, (int)std::lround(x1 / pix));
    const std::string opts = argc > 11 ? "," + std::string(argv[11]) + "," : "";
    const bool flip = opts.find(",flip,") != std::string::npos;
    const bool freeSurface = opts.find(",nofs,") == std::string::npos;   // "nofs": absorbing top instead
    const bool smoothB = opts.find(",steps,") == std::string::npos;      // "steps": the image's pixel steps as they are
    const bool floorSrc = opts.find(",floorsrc,") != std::string::npos;  // "floorsrc": the source on the node before it (v2.11 and older)
    const std::string only = argc > 12 ? argv[12] : "";
    g.w = c1 - c0 + 1; g.h = full.h;
    g.gray.resize((size_t)g.w * g.h);
    for (int y = 0; y < g.h; y++)
        for (int x = 0; x < g.w; x++) g.gray[(size_t)y * g.w + x] = full.gray[(size_t)y * full.w + c0 + (flip ? g.w - 1 - x : x)];
    full = GrayImage{};
    for (int k = 0; k < 256; k++) {   // every gray level present needs a velocity
        bool used = false;
        for (uint8_t v : g.gray) if (v == k) { used = true; break; }
        if (used && vel[k] <= 0) { std::printf("gray level %d has no velocity\n", k); return; }
    }
    const double W = (g.w - 1) * pix;
    std::printf("image %dx%d, %.3f m per pixel; cropped to %.0f..%.0f m (%d columns), %.0f m deep\n", full.w, full.h, pix, x0,
                x0 + W, g.w, D);
    fs::create_directories(fs::u8path(outDir));
    std::ofstream idx(fs::u8path(outDir) / "index.txt");
    const double snapT[3] = {0.5, 0.8, 1.1};
    struct Run { const char* name; float dh; bool avg; };
    for (const Run& r : {Run{"old_dh4", 4, false}, Run{"new_dh4", 4, true}, Run{"old_dh2", 2, false}, Run{"new_dh2", 2, true},
                         Run{"ref_dh1", 1, true}}) {
        if (!only.empty() && ("," + only + ",").find("," + std::string(r.name) + ",") == std::string::npos) continue;
        const auto t0 = std::chrono::steady_clock::now();
        Simulation sim;
        sim.engine = Engine::Cpu;
        sim.p.dh = r.dh;
        sim.p.cell_average = r.avg;
        sim.p.smooth_boundaries = smoothB && r.avg;   // the old_ runs: the way it was before both
        sim.p.free_surface = freeSurface;
        sim.p.ship_speed_knots = 0;
        sim.p.expanding_box = true;
        sim.p.wavelet = Wavelet::MinPhase;
        sim.p.freq = 50;
        sim.p.sismo_ms = (int)std::lround(rec * 1000);
        sim.p.speed_ms = 2;
        sim.p.receiver_spacing = 12.5f;
        sim.p.cable_len = 47 * 12.5f;
        sim.p.cable_head_depth = sim.p.cable_tail_depth = 20;
        sim.p.source_depth = 20;
        sim.p.src_rec_dist = 237.5f;
        sim.init(false);
        if (!sim.loadModel(modelFromGray(g, vel, W, D, "image"), GridModel{}, err)) { std::printf("load failed: %s\n", err.c_str()); return; }
        sim.alerts.clear();
        sim.OCEAN_Y = std::round(sim.OCEAN_Y / 4) * 4;   // the sea surface on a node of all three grids
        sim.p.obs_enabled = false;
        sim.onGeology();
        {
            const double xs = flip ? x0 + W - shotX : shotX - x0;   // source x in the run's coordinates
            double shift = 0;
            if (floorSrc) {   // as v2.11 did: the source on the node at or before it, the streamer where it was
                shift = std::floor(xs / sim.SCALE + 1e-9) * sim.SCALE - xs;
                sim.p.src_rec_dist += (float)shift;
            }
            sim.onShipX(xs + shift + sim.p.ship_src_dist);
        }
        std::printf("  %s: boundary smoothing %s: %d boundaries, %zu pixels\n", r.name, sim.p.smooth_boundaries ? "on" : "off",
                    sim.smoothStats().boundaries, sim.smoothStats().pixels);
        sim.startMode(Mode::Trad);
        double now = 0;
        int nextSnap = 0;
        double tGot[3] = {0, 0, 0};
        auto dump = [&](const std::string& f, const std::vector<float>& a) {
            std::ofstream o(fs::u8path(outDir) / f, std::ios::binary);
            o.write((const char*)a.data(), (std::streamsize)(a.size() * sizeof(float)));
        };
        while (sim.cycle_t < sim.sismoSteps()) {
            now += 1.0 / 60;
            sim.update(now, 1.0 / 60);
            sim.cpuSolver().wait();
            if (nextSnap < 3 && sim.cycle_t * sim.dtPhy() >= snapT[nextSnap] - 1e-9) {
                tGot[nextSnap] = sim.cycle_t * sim.dtPhy();
                const auto& P = sim.cpuSolver().P();
                std::vector<float> snap((size_t)sim.W_sim * sim.H_sim);
                for (int j = 0; j < sim.H_sim; j++)
                    for (int i = 0; i < sim.W_sim; i++)
                        snap[(size_t)j * sim.W_sim + i] = P[(size_t)(j + sim.padTop()) * sim.gridW() + i + sim.padX()];
                dump(std::string(r.name) + "_snap" + std::to_string(nextSnap) + ".f32", snap);
                nextSnap++;
            }
        }
        for (int i = 0; i < 3; i++) { now += 1.0 / 60; sim.update(now, 1.0 / 60); sim.cpuSolver().wait(); }
        const int ns = sim.sismoSamples();
        std::vector<float> gather((size_t)sim.N_REC * ns);
        for (int k = 0; k < sim.N_REC; k++)
            for (int s = 0; s < ns; s++) gather[(size_t)k * ns + s] = sim.sismo[(size_t)k * sim.sismoStride() + s];
        std::vector<float> v(sim.vsq.size());
        for (size_t k = 0; k < v.size(); k++) v[k] = (float)(std::sqrt((double)sim.vsq[k]) * kVelocityNorm);
        dump(std::string(r.name) + "_gather.f32", gather);
        dump(std::string(r.name) + "_vel.f32", v);
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        idx << r.name << " " << r.dh << " " << sim.W_sim << " " << sim.H_sim << " " << sim.N_REC << " " << ns << " " << sim.OCEAN_Y
            << " " << tGot[0] << " " << secs << " " << tGot[1] << " " << tGot[2] << " " << (flip ? x0 + W - shotX : shotX - x0) << "\n";
        idx.flush();
        std::printf("  %s: grid %dx%d, %d receivers x %d samples, snapshots %.3f/%.3f/%.3f s, %.1f s\n", r.name, sim.W_sim, sim.H_sim,
                    sim.N_REC, ns, tGot[0], tGot[1], tGot[2], secs);
        std::fflush(stdout);
    }
}

// --smoothmodel IMAGE OUTDIR GRAY=VEL,...: the image's velocity model before and after
// smoothBoundaries (and the density that goes with it) as float32, column by column
// (value(ix, iz) at ix * h + iz), for plotting.
static void smoothModelDump(int argc, char** argv) {
    if (argc < 5) { std::printf("usage: --smoothmodel IMAGE OUTDIR GRAY=VEL,...\n"); return; }
    namespace fs = std::filesystem;
    std::array<float, 256> vel{};
    std::string s = argv[4];
    for (size_t pos = 0; pos < s.size();) {
        size_t e = s.find(',', pos);
        if (e == std::string::npos) e = s.size();
        const std::string item = s.substr(pos, e - pos);
        const size_t eq = item.find('=');
        if (eq != std::string::npos) vel[std::clamp(std::atoi(item.substr(0, eq).c_str()), 0, 255)] = (float)std::atof(item.substr(eq + 1).c_str());
        pos = e + 1;
    }
    GrayImage g;
    std::string err;
    if (!loadGrayImage(argv[2], g, err)) { std::printf("image: %s\n", err.c_str()); return; }
    GridModel m = modelFromGray(g, vel, g.w - 1, g.h - 1, "image"), sm = m, rho;
    const BoundaryStats st = smoothBoundaries(sm, &rho);
    fs::create_directories(fs::u8path(argv[3]));
    auto dump = [&](const char* f, const std::vector<float>& a) {
        std::ofstream o(fs::u8path(argv[3]) / f, std::ios::binary);
        o.write((const char*)a.data(), (std::streamsize)(a.size() * sizeof(float)));
    };
    dump("model_orig.f32", m.v);
    dump("model_smooth.f32", sm.v);
    dump("model_rho.f32", rho.v);
    std::printf("%d x %d, %d boundaries, %zu pixels changed\n", m.nx, m.nz, st.boundaries, st.pixels);
}

static void testBoundaryReflections() {
    std::printf("[boundaries] reflections of the absorbing layers (40 cells outside the model), streamer record\n");
    struct C { float v; bool fs; float f; double limit; };
    for (const C& c : {C{1500, true, 20, 0.01}, C{3500, true, 20, 0.02}, C{4500, true, 20, 0.03}, C{1500, false, 20, 0.02},
                       C{3500, false, 20, 0.03}, C{4500, false, 20, 0.04}}) {
        const double r = boundaryReflection(c.v, c.fs, c.f);
        std::printf("  %4.0f m/s, free surface %s, %2.0f Hz: %.2f %% of the record peak\n", c.v, c.fs ? "on " : "off", c.f, 100 * r);
        CHECK(r < c.limit, "boundary reflection %.2f %% (limit %.1f %%)", 100 * r, 100 * c.limit);
    }
}

// Colour maps of the model view: the reference end colours, brightness rising with velocity
// (so the colour bar reads one way), and the choice kept in the parameter file
static void testColormaps() {
    std::printf("[colormaps] model view colour maps and the colour bar's scale\n");
    auto near = [](uint32_t a, uint32_t b) {
        for (int sh : {16, 8, 0}) if (std::abs((int)(a >> sh & 0xFF) - (int)(b >> sh & 0xFF)) > 6) return false;
        return true;
    };
    CHECK(near(colormapRGB(ModelColormap::Viridis, 0), 0x440154) && near(colormapRGB(ModelColormap::Viridis, 1), 0xFDE725), "viridis ends");
    CHECK(near(colormapRGB(ModelColormap::Magma, 0), 0x000004) && near(colormapRGB(ModelColormap::Magma, 1), 0xFCFDBF), "magma ends");
    auto dominant = [](uint32_t c) { const int r = c >> 16 & 0xFF, g = c >> 8 & 0xFF, b = c & 0xFF; return b >= r && b >= g ? 2 : g >= r ? 1 : 0; };
    CHECK(dominant(colormapRGB(ModelColormap::Turbo, 0.15)) == 2 && dominant(colormapRGB(ModelColormap::Turbo, 0.5)) == 1 &&
              dominant(colormapRGB(ModelColormap::Turbo, 0.9)) == 0, "turbo: slow blue, middle green, fast red");
    for (ModelColormap m : {ModelColormap::Viridis, ModelColormap::Magma, ModelColormap::Gray, ModelColormap::Ocean}) {
        double prev = -1;
        bool rising = true;
        for (int i = 0; i <= 50; i++) {
            const uint32_t c = colormapRGB(m, i / 50.0);
            const double l = 0.2126 * (c >> 16 & 0xFF) + 0.7152 * (c >> 8 & 0xFF) + 0.0722 * (c & 0xFF);
            if (l < prev - 0.5) rising = false;
            prev = l;
        }
        std::printf("  %-8s brightness rises with velocity: %s\n", colormapName(m), rising ? "yes" : "NO");
        CHECK(rising, "%s brightness does not rise", colormapName(m));
    }
    SimParams p;
    p.model_colormap = 3;
    p.show_colorbar = false;
    SimParams q;
    double shipX = 0;
    std::string err;
    const bool ok = paramsFromJson(paramsToJson(p, 500), q, shipX, err);
    CHECK(ok && q.model_colormap == 3 && !q.show_colorbar, "colour map choice not kept in the parameter file");
}

// Changing the grid spacing after a run: the CPU engine respawns its workers when the thread
// count changes (it follows the row count). New workers started from generation 0, saw the
// last run's generation and ran its stale job while init() was reallocating the fields: a
// crash (finer grid) or a silently corrupted start (coarser grid).
static void testRegridAfterRun() {
    std::printf("[regrid] grid spacing changed after a CPU run\n");
    for (float dh : {2.0f, 8.0f}) {
        // a ship at rest: the source fires where it is (not at the node below), so a ship that
        // moved during the first run would fire from elsewhere
        Simulation a;
        a.engine = Engine::Cpu;
        a.p.ship_speed_knots = 0;
        a.init(false);
        double now = 0;
        a.startMode(Mode::Trad);
        while (a.cycle_t * a.dtPhy() < 0.2) { now += 1.0 / 60; a.update(now, 1.0 / 60); a.cpuSolver().wait(); }
        a.stopMode();
        a.p.dh = dh;
        a.onGridSize(now);
        now += 0.2;
        a.update(now, 1.0 / 60);
        a.startMode(Mode::Trad);
        while (a.cycle_t * a.dtPhy() < 0.15) { now += 1.0 / 60; a.update(now, 1.0 / 60); a.cpuSolver().wait(); }
        a.cpuSolver().wait();

        Simulation b;   // the same run on a fresh simulation at that spacing
        b.engine = Engine::Cpu;
        b.p.ship_speed_knots = 0;
        b.p.dh = dh;
        b.init(false);
        double nb = 0;
        b.startMode(Mode::Trad);
        while (b.cycle_t < a.cycle_t) { nb += 1.0 / 60; b.update(nb, 1.0 / 60); b.cpuSolver().wait(); }
        b.cpuSolver().wait();
        double mx = 0, d = 0;
        const std::vector<float>&pa = a.cpuSolver().P(), &pb = b.cpuSolver().P();
        for (size_t i = 0; i < pa.size() && i < pb.size(); i++) {
            mx = std::max(mx, (double)std::fabs(pb[i]));
            d = std::max(d, (double)std::fabs(pa[i] - pb[i]));
        }
        std::printf("  dh %g: grid %dx%d, step %.0f vs %.0f, max |P diff| %.3g of %.3g\n", dh, a.W_sim, a.H_sim, a.cycle_t, b.cycle_t, d, mx);
        CHECK(a.W_sim == b.W_sim && a.H_sim == b.H_sim && a.cycle_t == b.cycle_t && mx > 0 && d <= 1e-5 * mx,
              "run after the regrid differs from a fresh run (%.3g of %.3g)", d, mx);
    }
}

static void testLineExport() {
    using namespace linetest;
    std::printf("[line] every shot of a line into line_streamer.segy / line_obs.segy\n");
    const auto root = std::filesystem::temp_directory_path() / ("fdtd_line_test_" + std::to_string(processId()));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root);
    std::string alert;
    const std::string dir3 = runLine(500, 3, 50, root / "a", alert);
    CHECK(!dir3.empty(), "line did not finish: %s", alert.c_str());
    if (dir3.empty()) return;
    CHECK(alert.find("tamamland") != std::string::npos, "unexpected final message: %s", alert.c_str());
    const auto st = readFile(std::filesystem::u8path(dir3) / "line_streamer.segy");
    const auto ob = readFile(std::filesystem::u8path(dir3) / "line_obs.segy");
    CHECK(st.size() > 3600 && ob.size() > 3600, "line files missing or empty");
    if (st.size() <= 3600 || ob.size() <= 3600) return;
    const int ns = be16(st, 3220), dtUs = be16(st, 3216);
    const size_t TB = 240 + (size_t)ns * 4;
    const size_t nTr = (st.size() - 3600) / TB, nObsTr = (ob.size() - 3600) / TB;
    const int nRec = be16(st, 3212);   // traces per ensemble
    int ffidOk = 0, sxOk = 0, seqOk = 0;
    for (size_t t = 0; t < nTr; t++) {
        const size_t h = 3600 + t * TB;
        const int shot = (int)(t / nRec);
        ffidOk += be32(st, h + 8) == shot + 1;
        sxOk += be32(st, h + 72) == (int32_t)std::lround(100 * (500 + 50.0 * shot)) && be16(st, h + 70) == -100;   // centimetres
        seqOk += be32(st, h + 0) == (int32_t)(t + 1);
    }
    std::printf("  streamer: %zu traces (%d per shot), %d samples at %d us; OBS: %zu traces\n", nTr, nRec, ns, dtUs, nObsTr);
    CHECK(nTr == (size_t)3 * nRec && (st.size() - 3600) % TB == 0, "streamer trace count %zu", nTr);
    CHECK(nObsTr > 0 && nObsTr % 3 == 0, "OBS trace count %zu", nObsTr);
    CHECK(ns == 300 && dtUs == 1000, "samples %d / interval %d", ns, dtUs);
    CHECK(ffidOk == (int)nTr && sxOk == (int)nTr && seqOk == (int)nTr, "headers: FFID %d, source X %d, sequence %d of %zu",
          ffidOk, sxOk, seqOk, nTr);
    {   // OBS water depth (bytes 65-68): the seafloor below the sea surface, not from the top of
        // the domain (that counted the ~80 m air strip above the sea in)
        Simulation ref;
        ref.p.sismo_ms = 300;
        ref.OCEAN_Y = ref.p.domain_H * 0.166;
        ref.init(false);
        const size_t nObs1 = nObsTr / 3;
        int ok = 0;
        double worst = 0;
        for (size_t i = 0; i < nObs1; i++) {
            const double x = (i + 1) * ref.p.obs_spacing;
            const double want = ref.seafloorDepth(x) - ref.OCEAN_Y;
            const double got = be32(ob, 3600 + i * TB + 64) / 100.0;
            worst = std::max(worst, std::fabs(got - want));
            ok += std::fabs(got - want) <= 0.011 && got > 0;
        }
        std::printf("  OBS water depth in the headers: %d of %zu match the seafloor below the sea surface (worst %.2f m)\n", ok, nObs1, worst);
        CHECK(ok == (int)nObs1, "OBS depth headers off by up to %.1f m", worst);
    }
    {   // model image, model SEG-Y (read back with the app's import) and the PDF report
        const auto d = std::filesystem::u8path(dir3);
        const auto png = readFile(d / "model_velocity.png"), pdf = readFile(d / "line_report.pdf");
        const bool pngOk = png.size() > 1000 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G';
        const std::string pdfHead(pdf.begin(), pdf.begin() + std::min<size_t>(8, pdf.size()));
        const std::string pdfTail(pdf.end() - std::min<size_t>(6, pdf.size()), pdf.end());
        const bool pdfOk = pdf.size() > 1000 && pdfHead.rfind("%PDF-", 0) == 0 && pdfTail.find("%%EOF") != std::string::npos;
        GridModel m;
        std::string err;
        SegyModelInfo info;
        const std::u8string mp = (d / "model_velocity.segy").u8string();
        const std::string mps(mp.begin(), mp.end());
        const bool probed = probeSegyModel(mps, info, err);
        const bool read = probed && readSegyModel(mps, info.dx, info.dz, m, err);
        std::printf("  report: png %zu bytes, pdf %zu bytes; model SEG-Y %dx%d dx=%g dz=%g, %.0f - %.0f m/s\n", png.size(), pdf.size(),
                    m.nx, m.nz, m.dx, m.dz, read ? m.minValue() : 0.0, read ? m.maxValue() : 0.0);
        CHECK(pngOk, "model_velocity.png missing or not a PNG");
        CHECK(pdfOk, "line_report.pdf missing or not a PDF");
        CHECK(read && m.nx == 301 && m.dx == 4 && m.dz == 4 && std::fabs(m.minValue() - 1500) < 1 && std::fabs(m.maxValue() - 4080) < 1,
              "model SEG-Y does not read back: %s", err.c_str());
        if (const char* keep = std::getenv("FDTD_KEEP_LINE")) {   // copy the outputs out for a look
            for (const char* n : {"model_velocity.png", "line_report.pdf", "model_velocity.segy"})
                std::filesystem::copy_file(d / n, std::filesystem::u8path(keep) / n, std::filesystem::copy_options::overwrite_existing, ec);
        }
    }
    // shot 2 of the line == a line of only that shot
    const std::string dir1 = runLine(550, 1, 50, root / "b", alert);
    CHECK(!dir1.empty(), "single-shot line did not finish: %s", alert.c_str());
    if (dir1.empty()) return;
    const auto one = readFile(std::filesystem::u8path(dir1) / "line_streamer.segy");
    double mx = 0, d = 0;
    for (int i = 0; i < nRec && one.size() >= 3600 + (size_t)nRec * TB; i++)
        for (int k = 0; k < ns; k++) {
            const float a = bef(st, 3600 + ((size_t)nRec + i) * TB + 240 + (size_t)k * 4);
            const float b = bef(one, 3600 + (size_t)i * TB + 240 + (size_t)k * 4);
            mx = std::max(mx, (double)std::fabs(b));
            d = std::max(d, (double)std::fabs(a - b));
        }
    std::printf("  shot 2 of the line vs the same shot alone: max |diff| %.3g of %.3g\n", d, mx);
    CHECK(mx > 0 && d <= 1e-6 * mx, "shot 2 depends on shot 1 (%.3g of %.3g)", d, mx);

    // CLO: per station a main record and a source-vessel record (its own streamer file, both
    // in the OBS file); the source vessel's source X is src_offset ahead, plus the distance
    // the ship sailed through the main record (300 ms at 4.5 kn)
    float off = 0;
    const std::string dirC = runLine(500, 2, 50, root / "c", alert, Mode::CLO, &off);
    CHECK(!dirC.empty(), "CLO line did not finish: %s", alert.c_str());
    if (!dirC.empty()) {
        const auto m = readFile(std::filesystem::u8path(dirC) / "line_streamer.segy");
        const auto sv = readFile(std::filesystem::u8path(dirC) / "line_streamer_src.segy");
        const auto ob2 = readFile(std::filesystem::u8path(dirC) / "line_obs.segy");
        const size_t nm = m.size() > 3600 ? (m.size() - 3600) / TB : 0, nsv = sv.size() > 3600 ? (sv.size() - 3600) / TB : 0;
        const size_t nob = ob2.size() > 3600 ? (ob2.size() - 3600) / TB : 0;
        int sxv = 0;
        double peak = 0;
        for (size_t t = 0; t < nsv; t++) {
            const int shot = (int)(t / nRec);
            sxv += std::fabs(be32(sv, 3600 + t * TB + 72) / 100.0 - (500 + 50.0 * shot + off + 4.5 * 0.514444 * 0.3)) <= 0.011;
            for (int k = 0; k < ns; k++) peak = std::max(peak, (double)std::fabs(bef(sv, 3600 + t * TB + 240 + (size_t)k * 4)));
        }
        std::printf("  CLO: main %zu, source vessel %zu streamer traces (source X ok %d), OBS %zu traces; source vessel peak %.3g\n",
                    nm, nsv, sxv, nob, peak);
        CHECK(nm == (size_t)2 * nRec && nsv == (size_t)2 * nRec, "CLO streamer traces %zu / %zu", nm, nsv);
        CHECK(sxv == (int)nsv, "CLO source vessel source X in %d of %zu headers", sxv, nsv);
        CHECK(nob == 2 * nObsTr / 3 * 2, "CLO OBS traces %zu (expected %zu)", nob, 2 * nObsTr / 3 * 2);
        CHECK(peak > 0, "CLO source vessel record is empty");
    }
    // SLO: one blended record per station, different from the single-source one (compared on
    // the OBS gather: the source vessel is ahead of the ship, its wave reaches the streamer
    // only at the end of the 300 ms record)
    const std::string dirS = runLine(500, 1, 50, root / "d", alert, Mode::SLO);
    CHECK(!dirS.empty(), "SLO line did not finish: %s", alert.c_str());
    if (!dirS.empty()) {
        const auto sl = readFile(std::filesystem::u8path(dirS) / "line_obs.segy");
        const size_t nObs1 = nObsTr / 3;
        double dd = 0;
        for (size_t i = 0; i < nObs1 && sl.size() >= 3600 + nObs1 * TB; i++)
            for (int k = 0; k < ns; k++) {
                const size_t o = 3600 + i * TB + 240 + (size_t)k * 4;
                dd = std::max(dd, (double)std::fabs(bef(sl, o) - bef(ob, o)));
            }
        std::printf("  SLO: blended record differs from the single-source one by %.3g\n", dd);
        std::ifstream csv(std::filesystem::u8path(dirS) / "line_slo_shots.csv");
        std::string head, row;
        std::getline(csv, head);
        std::getline(csv, row);
        int k = 0;
        double xm = 0, xv = 0, ms = 0;
        const bool parsed = std::sscanf(row.c_str(), "%d,%lf,%lf,%lf", &k, &xm, &xv, &ms) == 4;
        const SimParams def;
        std::printf("  SLO firing times: %s\n", row.c_str());
        CHECK(parsed && k == 1 && xm == 500 && std::fabs(ms - def.slo_delay_ms) < 1e-3 &&
                  std::fabs(xv - (500 + def.src_offset + def.ship_speed_knots * 0.514444 * ms / 1000)) < 2e-3, "line_slo_shots.csv: %s", row.c_str());
        CHECK(dd > 1e-3, "SLO line recorded no second source");
    }
    std::filesystem::remove_all(root, ec);
}

// ── Live SEG-Y files and the record they hold ──────────────────────────────
namespace livetest {
using namespace linetest;
// Coordinate field of a trace header (bytes 73-88) with its scalar (bytes 71-72) applied
double coord(const std::vector<uint8_t>& b, size_t th, int off) {
    const int sc = be16(b, th + 70);
    const double v = be32(b, th + off);
    return sc < 0 ? v / -sc : sc > 0 ? v * sc : v;
}
// Elevation / depth field (bytes 41-68) with its scalar (bytes 69-70)
double depth(const std::vector<uint8_t>& b, size_t th, int off) {
    const int sc = be16(b, th + 68);
    const double v = be32(b, th + off);
    return sc < 0 ? v / -sc : sc > 0 ? v * sc : v;
}
struct Gather {
    std::vector<uint8_t> b;
    int ns = 0, dtUs = 0, n = 0;
    size_t th(int i) const { return 3600 + (size_t)i * (240 + (size_t)ns * 4); }
    float at(int i, int s) const { return bef(b, th(i) + 240 + (size_t)s * 4); }
    double sx(int i = 0) const { return coord(b, th(i), 72); }
    double gx(int i) const { return coord(b, th(i), 80); }
};
Gather open(const std::filesystem::path& p) {
    Gather g;
    g.b = readFile(p);
    if (g.b.size() <= 3600) return g;
    g.ns = be16(g.b, 3220);
    g.dtUs = be16(g.b, 3216);
    g.n = (int)((g.b.size() - 3600) / (240 + (size_t)g.ns * 4));
    return g;
}
struct Fired { bool main; double x, head, ms; };
struct Run {
    std::map<std::string, Gather> files;
    std::vector<Fired> fired;   // every shot: where the source was, the cable head at that moment
};
// Runs live with SEG-Y recording on until `shots` shots are saved. prepare: before the start;
// during: once per frame while running
Run run(Mode mode, int shots, const std::function<void(Simulation&)>& prepare,
        const std::function<void(Simulation&, double)>& during = nullptr) {
    Run r;
    const auto root = std::filesystem::temp_directory_path() / ("fdtd_live_test_" + std::to_string(processId()));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root);
    Simulation sim;
    sim.engine = Engine::Cpu;
    sim.p.speed_ms = 16;
    prepare(sim);
    sim.startMode(mode);
    const std::u8string u = root.u8string();
    sim.segyStart(std::string(u.begin(), u.end()));
    double now = 0;
    size_t seen = 0;
    for (int guard = 0; sim.segyShotsSaved() < shots && guard < 200000 && !sim.instability; guard++) {
        const size_t count = (size_t)sim.shotsMain + sim.shotsSrc;
        if (count > seen && !sim.shots.empty()) {
            for (size_t k = sim.shots.size() - std::min(sim.shots.size(), count - seen); k < sim.shots.size(); k++) {
                const Shot& s = sim.shots[k];
                r.fired.push_back({s.main, s.x, s.x - (s.main ? 0.0 : sim.p.src_offset) - sim.p.src_rec_dist, s.t0 * sim.dtPhy() * 1000.0});
            }
            seen = count;
        }
        if (during) during(sim, now);
        now += 1.0 / 60;
        sim.update(now, 1.0 / 60);
        sim.cpuSolver().wait();
    }
    for (const auto& e : std::filesystem::recursive_directory_iterator(root))
        if (e.is_regular_file()) r.files[e.path().filename().string()] = open(e.path());
    std::filesystem::remove_all(root, ec);
    return r;
}
// largest |a - b| over the largest |b| (1e9 if the gathers do not match in size)
double relDiff(const Gather& a, const Gather& b) {
    if (a.n != b.n || a.ns != b.ns || a.n == 0) return 1e9;
    double d = 0, mx = 0;
    for (int i = 0; i < a.n; i++)
        for (int s = 0; s < a.ns; s++) {
            d = std::max(d, (double)std::fabs(a.at(i, s) - b.at(i, s)));
            mx = std::max(mx, (double)std::fabs(b.at(i, s)));
        }
    return mx > 0 ? d / mx : 1e9;
}
GridModel water(double W, double D, float v = 1500) {
    GridModel m;
    m.nx = m.nz = 101;
    m.dx = W / 100; m.dz = D / 100;
    m.source = "uniform";
    m.v.assign(101 * 101, v);
    return m;
}
// Time shift (ms, + = later) that fits `tr` (1 ms samples) best to the analytic direct wave of
// a Ricker of frequency f after r metres of water, and the misfit left without that shift
void directWave(const Gather& g, int trace, double r, double f, double& shift, double& misfit) {
    const std::vector<double> tp = targetPulse(Wavelet::Ricker, 3 * kPulseRate);
    const int t0 = std::max(0, (int)(r / 1.5) - 5), t1 = std::min(g.ns, (int)(r / 1.5 + 3000 / f) + 5);
    auto fit = [&](double sh) {
        double ab = 0, aa = 0, bb = 0;
        for (int t = t0; t < t1; t++) {
            const double a = g.at(trace, t), e = pulseAt(tp, f, (t - sh) / 1000.0 - r / 1500.0);
            ab += a * e; aa += a * a; bb += e * e;
        }
        return aa > 0 && bb > 0 ? 1 - ab * ab / (aa * bb) : 1.0;
    };
    double best = 1e9;
    for (double sh = -4; sh <= 4; sh += 0.01)
        if (fit(sh) < best) { best = fit(sh); shift = sh; }
    misfit = std::sqrt(std::max(0.0, fit(0)));
}
} // namespace livetest

// The headers must hold where each shot was fired and where the cable was at that moment. The
// export used the ship's position when the record was complete, and for the OBS file the point
// midway between the two sources: 227 m off with the default settings. Coordinates were whole
// metres (a 6.25 m receiver spacing read 7, 6, 6). In CLO the OBS file held both shots added.
static void testLiveSegyHeaders() {
    using namespace livetest;
    std::printf("[live segy] headers hold the firing positions; CLO writes one OBS file per shot\n");
    auto prepare = [](Simulation& s) { s.p.sismo_ms = 400; s.init(false); };
    const Run trad = run(Mode::Trad, 2, prepare);
    double worst = 0;
    auto check = [&](const Run& r, const char* file, const Fired& f, bool streamer) {
        const auto it = r.files.find(file);
        CHECK(it != r.files.end() && it->second.n > 0, "%s missing", file);
        if (it == r.files.end() || it->second.n == 0) return;
        const Gather& g = it->second;
        double es = 0, eg = 0;
        for (int i = 0; i < g.n; i++) {
            es = std::max(es, std::fabs(g.sx(i) - f.x));
            const double want = streamer ? f.head - 350.0 + i * 6.25 : (i + 1) * 50.0;
            eg = std::max(eg, std::fabs(g.gx(i) - want));
        }
        std::printf("  %-28s source x %.2f (fired at %.2f), receivers within %.3f m\n", file, g.sx(), f.x, eg);
        CHECK(es < 0.011 && eg < 0.011, "%s: source x off by %.2f m, receivers by %.2f m", file, es, eg);
        worst = std::max({worst, es, eg});
    };
    CHECK(trad.fired.size() >= 2, "Trad: %zu shots", trad.fired.size());
    if (trad.fired.size() < 2) return;
    check(trad, "shot_0001_streamer_main.segy", trad.fired[0], true);
    check(trad, "shot_0001_obs.segy", trad.fired[0], false);
    check(trad, "shot_0002_streamer_main.segy", trad.fired[1], true);
    check(trad, "shot_0002_obs.segy", trad.fired[1], false);
    const Run clo = run(Mode::CLO, 1, prepare);
    CHECK(clo.fired.size() == 2 && !clo.fired[1].main, "CLO: %zu shots", clo.fired.size());
    if (clo.fired.size() != 2) return;
    check(clo, "shot_0001_streamer_main.segy", clo.fired[0], true);
    check(clo, "shot_0001_streamer_src.segy", clo.fired[1], true);
    check(clo, "shot_0001_obs.segy", clo.fired[0], false);
    check(clo, "shot_0001_obs_src.segy", clo.fired[1], false);
    // The main shot is the same one as in the single-source run: so must its OBS record be
    const double d = relDiff(clo.files.at("shot_0001_obs.segy"), trad.files.at("shot_0001_obs.segy"));
    std::printf("  CLO main OBS record against the same shot alone: max diff %.2e\n", d);
    CHECK(d < 1e-4, "the CLO main OBS record holds something else than the main shot (%.2e)", d);
}

// Exported traces have 1 ms samples from the firing instant on. They used to be stretched from
// end to end of the stored record: the same wave came up to 0.8 ms earlier or later depending
// on the record length, and at 10 s (2.7 ms stored samples) with 9 % less amplitude.
static void testExportTimes() {
    using namespace livetest;
    std::printf("[export times] direct wave in the SEG-Y file against the analytic one, by record length\n");
    Gather first;
    for (int ms : {500, 2000, 4000, 10000}) {
        const Run r = run(Mode::Trad, 1, [&](Simulation& s) {
            s.p.sismo_ms = ms;
            s.p.free_surface = false;
            s.p.ship_speed_knots = 0;
            s.p.obs_enabled = false;
            s.p.sismo_only = true;
            s.p.speed_ms = 60;
            s.p.cable_len = 200; s.p.receiver_spacing = 100; s.p.src_rec_dist = 100;
            s.p.source_depth = 40; s.p.cable_head_depth = s.p.cable_tail_depth = 40;
            s.init(false);
            std::string err;
            s.loadModel(water(600, 150), GridModel{}, err);
            s.onShipX(550);   // source at 500 m, receivers at 200, 300 and 400 m
        });
        const auto it = r.files.find("shot_0001_streamer_main.segy");
        CHECK(it != r.files.end(), "%d ms: no file", ms);
        if (it == r.files.end()) continue;
        const Gather& g = it->second;
        CHECK(g.n == 3 && g.ns == ms && g.dtUs == 1000, "%d ms: %d traces of %d samples", ms, g.n, g.ns);
        if (first.n == 0) first = g;
        double sh1, m1, sh3, m3, d = 0, mx = 0;
        directWave(g, 2, 100, 50, sh1, m1);
        directWave(g, 0, 300, 50, sh3, m3);
        for (int i = 0; i < g.n; i++)
            for (int s = 0; s < 400; s++) {
                d = std::max(d, (double)std::fabs(g.at(i, s) - first.at(i, s)));
                mx = std::max(mx, (double)std::fabs(first.at(i, s)));
            }
        std::printf("  %5d ms record: arrival %+.2f ms (100 m), %+.2f ms (300 m), difference from the 500 ms record %.2f %%\n", ms, sh1, sh3, 100 * d / mx);
        // What is left: the time step's dispersion (0.035 ms per 100 m on this grid), and 0.045 ms
        // from the near field at 100 m and the half-integral table of the source pulse
        CHECK(std::fabs(sh1) < 0.10, "%d ms: direct wave %+.2f ms off after 100 m", ms, sh1);
        CHECK(std::fabs(sh3) < 0.18, "%d ms: direct wave %+.2f ms off after 300 m", ms, sh3);
        CHECK(d < 0.005 * mx, "%d ms: the record depends on its length (%.2f %%)", ms, 100 * d / mx);
    }
}

// Changing a setting in the middle of a record must not leave half of the old and half of the
// new one in it: the shot starts again, from the same place, with the new setting. The first
// record saved is then the one an undisturbed run with that setting gives. The shot interval
// is no part of the record: it counts from the next shot on and leaves the current one alone.
static void testChangeDuringRecord() {
    using namespace livetest;
    std::printf("[change during a record] the record equals an undisturbed one with the new setting\n");
    struct C { const char* what; Mode mode; std::function<void(Simulation&, double)> change; bool nextShot = false; };
    const C cases[] = {
        {"record length", Mode::Trad, [](Simulation& s, double) { s.p.sismo_ms = 5000; }},
        {"time step", Mode::Trad, [](Simulation& s, double) { s.p.dt = 0.4f; s.onTimeStep(); }},
        {"frequency", Mode::Trad, [](Simulation& s, double) { s.p.freq = 30; }},
        {"source depth", Mode::Trad, [](Simulation& s, double) { s.p.source_depth = 20; }},
        {"cable depth", Mode::Trad, [](Simulation& s, double) { s.p.cable_tail_depth = 40; }},
        {"near offset", Mode::Trad, [](Simulation& s, double) { s.p.src_rec_dist = 150; }},
        {"ship speed", Mode::Trad, [](Simulation& s, double) { s.p.ship_speed_knots = 9; }},
        {"ship position", Mode::Trad, [](Simulation& s, double) { s.onShipX(600); }},
        {"derivative order", Mode::Trad, [](Simulation& s, double) { s.p.fd_order = 4; s.onFdOrder(); }},
        {"grid spacing", Mode::Trad, [](Simulation& s, double now) { s.p.dh = 5; s.onGridSize(now); }},
        {"model", Mode::Trad, [](Simulation& s, double) { s.p.geology = GeologyModel::Flat; s.onGeology(); }},
        {"free surface", Mode::Trad, [](Simulation& s, double) { s.toggleFreeSurface(); }},
        {"source vessel", Mode::SLO, [](Simulation& s, double) { s.p.src_offset = 200; s.onSourceOffset(); }},
        {"shot interval (CLO)", Mode::CLO, [](Simulation& s, double) { s.p.shot_interval = 12.5f; }, true},
    };
    auto prepare = [](Simulation& s) { s.p.sismo_ms = 500; s.init(false); };
    for (const C& c : cases) {
        const Run want = run(c.mode, 1, [&](Simulation& s) {
            prepare(s);
            if (c.nextShot) return;
            c.change(s, 0);
            s.update(1, 1.0 / 60);   // a debounced regrid
        });
        bool done = false;
        const Run got = run(c.mode, 1, prepare, [&](Simulation& s, double now) {
            if (!done && s.cycle_t * s.dtPhy() > 0.2) { done = true; c.change(s, now); }
        });
        double d = 0;
        bool heads = want.files.size() == got.files.size() && !want.files.empty();
        for (const auto& [name, g] : want.files) {
            const auto it = got.files.find(name);
            if (it == got.files.end()) { heads = false; continue; }
            d = std::max(d, relDiff(it->second, g));
            for (int i = 0; i < std::min(g.n, it->second.n); i++)
                heads = heads && std::equal(g.b.begin() + g.th(i), g.b.begin() + g.th(i) + 240, it->second.b.begin() + it->second.th(i));
        }
        std::printf("  %-20s %zu files, headers %s, samples differ by %.2e\n", c.what, got.files.size(), heads ? "equal" : "DIFFER", d);
        CHECK(done && heads && d < 1e-4, "%s changed during a record: files or headers differ (%d), samples by %.2e", c.what, !heads, d);
    }
}

// SLO: the source vessel fires a set time after the ship, whatever the grid. It was 25 time
// steps: 16.7 ms on an 8 m grid, 2.1 ms on a 1 m one.
static void testSloDelay() {
    std::printf("[SLO delay] time between the two shots by grid spacing\n");
    double lo = 1e9, hi = 0;
    for (float dh : {8.0f, 4.0f, 2.0f}) {
        Simulation sim;
        sim.engine = Engine::Cpu;
        sim.p.dh = dh;
        sim.init(false);
        sim.startMode(Mode::SLO);
        CHECK(sim.shots.size() == 2, "SLO fired %zu shots", sim.shots.size());
        if (sim.shots.size() != 2) return;
        const double ms = (sim.shots[1].t0 - sim.shots[0].t0) * sim.dtPhy() * 1000.0;
        std::printf("  dh %g m: %.2f ms\n", dh, ms);
        lo = std::min(lo, ms); hi = std::max(hi, ms);
    }
    CHECK(hi - lo < 1e-3 && std::fabs(lo - SimParams{}.slo_delay_ms) < 1e-3, "the delay is not the one set (%.2f - %.2f ms)", lo, hi);

    // Random part: within its range, different from shot to shot, the same in every run
    Simulation a, b;
    a.p.slo_delay_ms = b.p.slo_delay_ms = 20;
    a.p.slo_dither_ms = b.p.slo_dither_ms = 100;
    double mn = 1e9, mx = 0, mean = 0;
    bool same = true;
    for (int k = 1; k <= 500; k++) {
        const double d = a.sloDelayMs(k);
        same = same && d == b.sloDelayMs(k);
        mn = std::min(mn, d); mx = std::max(mx, d); mean += d / 500;
    }
    std::printf("  20 ms + 0..100 ms random: 500 shots from %.1f to %.1f ms, mean %.1f\n", mn, mx, mean);
    CHECK(same && mn >= 20 && mn < 25 && mx <= 120 && mx > 115 && std::fabs(mean - 70) < 5, "random delays %.1f - %.1f, mean %.1f", mn, mx, mean);
    // The live run fires shot 1 after the delay of shot 1
    b.engine = Engine::Cpu;
    b.init(false);
    b.startMode(Mode::SLO);
    CHECK(b.shots.size() == 2 && std::fabs(b.shots[1].t0 * b.dtPhy() * 1000 - a.sloDelayMs(1)) < 1e-6, "shot 1 did not take its delay");
}

// The distortion shown in the panel against what the solver really does to a direct wave over
// 1000 m of water, and the grid spacing it suggests.
static void testResolutionGauge() {
    using namespace livetest;
    std::printf("[resolution gauge] distortion shown against the one measured after 1000 m of water\n");
    CHECK(std::fabs(waveletTopFrequency(Wavelet::Ricker) - 2.39) < 0.03, "Ricker top frequency %.2f", waveletTopFrequency(Wavelet::Ricker));
    struct C { float dh, dt; int order; };
    std::vector<C> cases = {{4, 0.5f, 10}, {4, 0.2f, 10}, {4, 0.5f, 4}, {3, 0.5f, 10}, {2, 0.5f, 10}};
    for (size_t k = 0; k < cases.size(); k++) {
        const C c = cases[k];
        double shown = 0;
        NumericalStatus st{};
        const Run r = run(Mode::Trad, 1, [&](Simulation& s) {
            s.p.dh = c.dh; s.p.dt = c.dt; s.p.fd_order = c.order;
            s.p.sismo_ms = 760; s.p.speed_ms = 60; s.p.sismo_only = true;
            s.p.free_surface = false; s.p.ship_speed_knots = 0; s.p.obs_enabled = false;
            s.p.cable_len = 100; s.p.receiver_spacing = 100; s.p.src_rec_dist = 900; s.p.ship_src_dist = 0;
            s.p.source_depth = 120; s.p.cable_head_depth = s.p.cable_tail_depth = 120;
            s.init(false);
            std::string err;
            s.loadModel(water(1080, 240), GridModel{}, err);
            s.onShipX(1040);
            st = s.numericalStatus();
            shown = st.distortion;
        });
        const auto it = r.files.find("shot_0001_streamer_main.segy");
        CHECK(it != r.files.end(), "no record");
        if (it == r.files.end()) return;
        double sh, measured;
        directWave(it->second, 0, 1000, 50, sh, measured);
        std::printf("  dh %g m, coefficient %.2f, order %2d: shown %.1f %%, measured %.1f %%; suggests %.1f m, %.2f\n", c.dh, c.dt, c.order,
                    100 * shown, 100 * measured, st.dhSuggest, st.dtSuggest);
        CHECK(std::fabs(shown - measured) < 0.02 + 0.15 * measured, "gauge shows %.1f %%, the wave is %.1f %% off", 100 * shown, 100 * measured);
        CHECK(st.dhSuggest > 0 && st.dtSuggest > 0, "suggests nothing");
        if (k == 0) cases.push_back({(float)st.dhSuggest, (float)st.dtSuggest, c.order});   // the suggestion itself, last
        if (k == cases.size() - 1) CHECK(shown <= 0.0501 && measured < 0.07, "the suggested grid still distorts by %.1f %%", 100 * measured);
    }
}

// GPU engine: a record long enough to need more samples per trace than the buffers were made
// with, set while the engine is already running
static void testGpuRecordLength(bool haveGpu) {
    std::printf("[gpu record length] recordings after the record length changed on a running engine\n");
    if (!haveGpu) { std::printf("  SKIP: no OpenGL 4.3 context\n"); return; }
    std::vector<float> rec[2];
    for (int gpu = 0; gpu < 2; gpu++) {
        Simulation sim;
        sim.engine = gpu ? Engine::Gpu : Engine::Cpu;
        sim.p.speed_ms = 40; sim.p.sismo_only = true;
        sim.init(true);
        CHECK(sim.usingGpu() == (gpu == 1), "engine: %s", sim.badge.reason.c_str());
        if (sim.usingGpu() != (gpu == 1)) return;
        double now = 0;
        auto step = [&] { now += 1.0 / 60; sim.update(now, 1.0 / 60); sim.cpuSolver().wait(); sim.gpuSolver().wait(); };
        sim.startMode(Mode::Trad);
        for (int k = 0; k < 4; k++) step();
        sim.p.sismo_ms = 9000;
        while (sim.record().ms != 9000 || sim.cycle_t * sim.dtPhy() < 0.4) step();
        step();
        for (int r = 0; r < sim.N_REC * 2 + sim.N_OBS; r++)
            rec[gpu].insert(rec[gpu].end(), sim.sismo.begin() + (size_t)r * sim.sismoStride(), sim.sismo.begin() + (size_t)r * sim.sismoStride() + 390);
        CHECK(sim.sismoSamples() == 9000, "%d samples per trace", sim.sismoSamples());
    }
    double d = 0, mx = 0;
    for (size_t i = 0; i < rec[0].size(); i++) {
        d = std::max(d, (double)std::fabs(rec[0][i] - rec[1][i]));
        mx = std::max(mx, (double)std::fabs(rec[0][i]));
    }
    std::printf("  9000 samples per trace: max |CPU - GPU| %.2e of %.3g\n", d, mx);
    CHECK(mx > 0 && d < 1e-3 * mx, "GPU recordings differ from the CPU's (%.2e of %.3g)", d, mx);
}

// ── Speed ───────────────────────────────────────────────────────────────────
namespace speedtest {
using Clock = std::chrono::steady_clock;
double msFrom(Clock::time_point a) { return std::chrono::duration<double, std::milli>(Clock::now() - a).count(); }
double median(std::vector<double> v) { std::sort(v.begin(), v.end()); return v.empty() ? 0.0 : v[v.size() / 2]; }
// One frame's work, start to finish: take the last batch in, send the next one, wait for it
void step(Simulation& sim, double& now) {
    now += 1.0 / 60;
    sim.update(now, 1.0 / 60);
    sim.cpuSolver().wait();
    sim.gpuSolver().wait();
}
// Median time of a frame (ms) over the whole grid
double frameMs(Simulation& sim, int frames = 15) {
    sim.p.expanding_box = false;
    sim.startMode(Mode::Trad);
    double now = 0;
    while (sim.cycle_t == 0) step(sim, now);   // the travel times of a large model take a while
    for (int k = 0; k < 3; k++) step(sim, now);
    std::vector<double> t;
    for (int k = 0; k < frames; k++) {
        const auto t0 = Clock::now();
        step(sim, now);
        t.push_back(msFrom(t0));
    }
    return median(t);
}
// Other programs keeping every logical processor busy
struct Load {
    std::atomic<bool> stop{false};
    std::vector<std::thread> th;
    explicit Load(int n) {
        for (int i = 0; i < n; i++) th.emplace_back([this] { volatile double x = 1; while (!stop.load(std::memory_order_relaxed)) x = x * 1.0000001 + 1e-9; });
    }
    ~Load() { stop = true; for (auto& t : th) t.join(); }
};
} // namespace speedtest

// Left to itself the program must run on the engine that is faster on this computer and grid.
// It took the GPU whenever there was one: on a laptop's integrated graphics a frame of the
// default model took up to 50 ms there and 4-6 ms on the CPU.
static void testEngineChoice(bool haveGpu) {
    using namespace speedtest;
    std::printf("[engine choice] the faster engine is used\n");
    if (!haveGpu) { std::printf("  SKIP: no OpenGL 4.3 context\n"); return; }
    struct C { const char* name; float W, H, dh; int frames; };
    for (const C& c : {C{"1200 x 480 m, 4 m", 1200, 480, 4, 15}, C{"6000 x 2400 m, 4 m", 6000, 2400, 4, 7},
                       C{"1200 x 480 m, 1 m", 1200, 480, 1, 4}}) {
        // Another program that starts or stops in between spoils the comparison: up to 5 tries
        std::string wrong = "-";
        for (int tries = 0; tries < 5 && !wrong.empty(); tries++) {
            wrong.clear();
            double ms[2];
            for (int gpu = 0; gpu < 2; gpu++) {
                Simulation sim;
                sim.engine = gpu ? Engine::Gpu : Engine::Cpu;
                sim.p.domain_W = c.W; sim.p.domain_H = c.H; sim.p.dh = c.dh;
                sim.init(true);
                ms[gpu] = frameMs(sim, c.frames);
                CHECK(sim.usingGpu() == (gpu == 1), "%s: the engine picked by hand is not used (%s)", c.name, sim.badge.reason.c_str());
            }
            Simulation sim;
            sim.p.domain_W = c.W; sim.p.domain_H = c.H; sim.p.dh = c.dh;
            sim.init(true);
            sim.startMode(Mode::Trad);
            const Simulation::EngineSpeed sp = sim.engineSpeed();
            std::printf("  %-20s a frame takes %.1f ms on the CPU, %.1f ms on the GPU (expected %.1f, %.1f); runs on the %s\n", c.name, ms[0], ms[1],
                        sp.cpuMs, sp.gpuMs, sim.usingGpu() ? "GPU" : "CPU");
            // The short measurement must stand for a whole frame: the choice hangs on it. An idle
            // GPU starts at a low clock rate, so its time may come out several times too long.
            if (sp.cpuMs > 2 * ms[0] || sp.cpuMs < 0.4 * ms[0]) wrong = "the time expected on the CPU is not the time measured";
            if (sp.gpuMs > 6 * ms[1] || sp.gpuMs < 0.25 * ms[1]) wrong = "the time expected on the GPU is not the time measured";
            if (ms[sim.usingGpu()] > 1.5 * ms[!sim.usingGpu()]) wrong = "runs on the slower engine";
        }
        CHECK(wrong.empty(), "%s: %s", c.name, wrong.c_str());
    }
}

// Only the samples a batch adds may cost time, not the whole record: every frame used to copy
// and check all of it (121 MB here), on the GPU engine over the bus as well.
static void testRecordCopyCost(bool haveGpu) {
    using namespace speedtest;
    std::printf("[record copy] time per frame with a short and a long record, 1501 receivers\n");
    for (int gpu = 0; gpu < 2; gpu++) {
        if (gpu && !haveGpu) { std::printf("  SKIP: no OpenGL 4.3 context\n"); break; }
        // Frames of the two in turn: the speed of the machine drifts (clock rates, other programs)
        Simulation sim[2];
        double now[2] = {0, 0};
        std::vector<double> t[2];
        for (int k = 0; k < 2; k++) {
            sim[k].engine = gpu ? Engine::Gpu : Engine::Cpu;
            sim[k].p.cable_len = 1500; sim[k].p.receiver_spacing = 1;
            sim[k].p.sismo_ms = k ? 10000 : 500;
            sim[k].p.expanding_box = false;
            sim[k].init(gpu == 1);
            sim[k].startMode(Mode::Trad);
        }
        for (int f = 0; f < 24; f++)
            for (int k = 0; k < 2; k++) {
                const auto t0 = Clock::now();
                step(sim[k], now[k]);
                if (f >= 4) t[k].push_back(msFrom(t0));
            }
        const double ms[2] = {*std::min_element(t[0].begin(), t[0].end()), *std::min_element(t[1].begin(), t[1].end())};
        std::printf("  %s: %.1f ms with 500 ms records, %.1f ms with 10000 ms records\n", gpu ? "GPU" : "CPU", ms[0], ms[1]);
        CHECK(ms[1] < 1.6 * ms[0] + 1, "%s: a frame takes %.1f ms with a long record, %.1f ms with a short one", gpu ? "GPU" : "CPU", ms[1], ms[0]);
    }
}

// The CPU engine must not collapse while other programs use the processor. Its threads spun
// while they waited for each other: a waiting thread kept the processor from the one it waited for.
static void testCpuUnderLoad() {
    using namespace speedtest;
    std::printf("[cpu under load] the pipelined scheme with every logical processor busy\n");
    Setup s = makeSetup(1200, 480, 4.0);
    const int hc = std::max(2, (int)std::thread::hardware_concurrency()), steps = 200;
    const auto st = makeSteps(s, 0, steps, 1e9);
    const BatchJob J = makeJob(s, st, 10);
    double ms[2][2];   // [pipelined][loaded]
    for (int loaded = 0; loaded < 2; loaded++) {
        Load load(loaded ? hc : 0);
        CpuSolver cpu[2];
        std::vector<double> t[2];
        for (int pipe = 0; pipe < 2; pipe++) {
            cpu[pipe].init(s.W, s.H, std::min(hc / 2 + 1, s.H / 16), (size_t)(s.nRec * 2 + s.nObs) * kSismoStride);
            cpu[pipe].setMaterial(materialOf(s));
            cpu[pipe].setCpml(s.bx, s.ax, s.bz, s.az);
            cpu[pipe].setPipelined(pipe == 1);
        }
        for (int k = 0; k < 16; k++)   // in turn, as in testRecordCopyCost
            for (int pipe = 0; pipe < 2; pipe++) {
                const auto t0 = Clock::now();
                cpu[pipe].submit(J);
                cpu[pipe].wait();
                if (k) t[pipe].push_back(msFrom(t0));
            }
        for (int pipe = 0; pipe < 2; pipe++) ms[pipe][loaded] = median(t[pipe]);
    }
    std::printf("  %d steps: barriers %.1f ms, %.1f ms under load; pipelined %.1f ms, %.1f ms under load (%.1f times slower)\n", steps,
                ms[0][0], ms[0][1], ms[1][0], ms[1][1], ms[1][1] / ms[1][0]);
    CHECK(ms[1][1] < 1.5 * ms[0][1], "under load the pipelined scheme takes %.1f ms, the barrier scheme %.1f ms", ms[1][1], ms[0][1]);
}

// Both engines through the controller, in CLO: the recordings of the two shots go to different
// places, and the batch that ends the first record holds samples of both
static void testGpuRecordsClo(bool haveGpu) {
    using namespace speedtest;
    std::printf("[gpu records] both records of a CLO cycle, CPU against GPU\n");
    if (!haveGpu) { std::printf("  SKIP: no OpenGL 4.3 context\n"); return; }
    std::vector<float> rec[2];
    for (int gpu = 0; gpu < 2; gpu++) {
        Simulation sim;
        sim.engine = gpu ? Engine::Gpu : Engine::Cpu;
        sim.p.sismo_ms = 500;
        sim.p.speed_ms = 23;            // batches that end in the middle of a stored sample
        sim.p.ship_speed_knots = 12;
        sim.p.shot_interval = 6.25f;    // the source vessel fires after 1.01 s
        sim.p.skip_gap = false;
        sim.init(true);
        sim.startMode(Mode::CLO);
        double now = 0;
        for (int guard = 0; guard < 2000 && sim.cycle_t * sim.dtPhy() < 1.55; guard++) step(sim, now);
        CHECK(sim.usingGpu() == (gpu == 1) && sim.shotsSrc == 1 && sim.shotsMain == 1, "engine %d: no complete cycle (%s)", gpu, sim.badge.reason.c_str());
        rec[gpu] = sim.sismo;
    }
    CHECK(rec[0].size() == rec[1].size() && !rec[0].empty(), "sizes %zu, %zu", rec[0].size(), rec[1].size());
    if (rec[0].size() != rec[1].size()) return;
    double d = 0, mx = 0;
    size_t used = 0;
    for (size_t i = 0; i < rec[0].size(); i++) {
        d = std::max(d, (double)std::fabs(rec[0][i] - rec[1][i]));
        mx = std::max(mx, (double)std::fabs(rec[0][i]));
        used += rec[0][i] != 0;
    }
    std::printf("  %zu of %zu samples in use, max |CPU - GPU| %.2e of %.3g\n", used, rec[0].size(), d, mx);
    CHECK(mx > 0 && used > rec[0].size() / 3 && d < 1e-4 * mx, "GPU recordings differ from the CPU's (%.2e of %.3g, %zu samples in use)", d, mx, used);
}

// Changing the engine or the grid: the run goes on with the engine asked for, a new grid is
// measured while idle, and neither the measurement nor the other engine leaves a trace in the record
static void testEngineSwitch(bool haveGpu) {
    using namespace speedtest;
    std::printf("[engine switch] by hand during a run, and a new grid\n");
    auto setup = [&](Simulation& s, Engine e) {
        s.engine = e;
        s.p.ship_speed_knots = 0;   // every run from the same place
        s.p.sismo_ms = 500;
        s.init(haveGpu);
    };
    auto runTo = [](Simulation& s, double sec) { double now = 0; while (s.cycle_t * s.dtPhy() < sec) step(s, now); };
    Simulation a, b;
    setup(a, Engine::Cpu);
    a.p.dh = 5; a.onGridSize(0);
    a.update(1, 1.0 / 60);
    a.startMode(Mode::Trad);
    runTo(a, 0.4);

    setup(b, Engine::Auto);
    CHECK(!haveGpu || (b.engineSpeed().cpuMs > 0 && b.engineSpeed().gpuMs > 0), "the engines were not measured at the start");
    b.startMode(Mode::Trad);
    runTo(b, 0.1);
    for (Engine e : {Engine::Gpu, Engine::Cpu, Engine::Auto}) {
        b.setEngine(e);
        CHECK(b.mode == Mode::Trad && b.cycle_t == 0, "the run did not start again with the other engine");
        CHECK(e == Engine::Auto || !haveGpu || b.usingGpu() == (e == Engine::Gpu), "engine %d asked for, %s in use", (int)e, b.usingGpu() ? "GPU" : "CPU");
        runTo(b, 0.1);
    }
    b.stopMode();
    b.p.dh = 5; b.onGridSize(10);
    int frames = 0;
    for (double now = 10; now < 12; now += 1.0 / 60) {
        b.update(now, 1.0 / 60);
        if (b.SCALE == 5 && b.engineSpeed().cpuMs == 0) frames++;
    }
    CHECK(b.SCALE == 5 && (!haveGpu || b.engineSpeed().cpuMs > 0), "the new grid was not measured while idle");
    CHECK(!haveGpu || frames > 10, "measured after %d frames: while the slider may still move", frames);
    b.setEngine(Engine::Cpu);
    b.startMode(Mode::Trad);
    runTo(b, 0.4);
    double d = 0, mx = 0;
    CHECK(a.sismo.size() == b.sismo.size(), "sizes %zu, %zu", a.sismo.size(), b.sismo.size());
    if (a.sismo.size() != b.sismo.size()) return;
    for (size_t i = 0; i < a.sismo.size(); i++) {
        d = std::max(d, (double)std::fabs(a.sismo[i] - b.sismo[i]));
        mx = std::max(mx, (double)std::fabs(a.sismo[i]));
    }
    std::printf("  record after the changes against a fresh run: max difference %.2e of %.3g\n", d, mx);
    CHECK(mx > 0 && d == 0, "the record differs from a fresh run's (%.2e of %.3g)", d, mx);
}

// The time-step limit shown must be the real one: just below it the run stays stable, just
// above it blows up. Orders 8 and 10 used rounded coefficient sums (1.28, 1.31 instead of
// 1.2863, 1.3167) and blew up at 99.9 % of the limit shown.
static void testStabilityLimit() {
    std::printf("[stability limit] runs just below and just above the time-step limit shown\n");
    for (int order : {2, 4, 6, 8, 10})
        for (double r : {0.999, 1.004}) {
            Simulation sim;
            sim.engine = Engine::Cpu;
            sim.p.fd_order = order;
            sim.p.sismo_ms = 4000; sim.p.speed_ms = 60; sim.p.sismo_only = true;
            sim.p.ship_speed_knots = 0; sim.p.expanding_box = false; sim.p.obs_enabled = false;
            sim.init(false);
            std::string err;
            sim.loadModel(livetest::water(400, 200, 4080), GridModel{}, err);
            sim.alerts.clear();
            sim.p.dt = (float)(sim.numericalStatus().dt_max * r);
            sim.onTimeStep();
            sim.onShipX(250);
            sim.startMode(Mode::Trad);
            double now = 0;
            while (!sim.instability && sim.cycle_t * sim.dtPhy() < 3.9) { now += 1.0 / 60; sim.update(now, 1.0 / 60); sim.cpuSolver().wait(); }
            std::printf("  order %2d, coefficient %.4f = %.1f %% of the limit: %s\n", order, sim.p.dt, 100 * r, sim.instability ? "unstable" : "stable");
            CHECK(sim.instability == (r > 1), "order %d: %s at %.1f %% of the limit shown", order, sim.instability ? "unstable" : "stable", 100 * r);
        }
}

static void testSegy() {
    std::printf("[segy] Rev1 layout\n");
    std::vector<float> tr(3 * 100);
    for (size_t i = 0; i < tr.size(); i++) tr[i] = (float)i * 0.5f;
    SegySpec s;
    s.traces = tr.data(); s.nTraces = 3; s.nSamples = 100; s.dtMicros = 1000; s.shotNum = 7;
    s.label = "MAIN STREAMER"; s.modeLabel = "CLO"; s.sourceX = 320; s.sourceDepth = 8;
    s.receiver = [](int i) { return SegyReceiver{100.0 + i * 10, 0, 10}; };
    auto buf = buildSegy(s);
    CHECK(buf.size() == 3600 + 3 * (240 + 400), "file size %zu", buf.size());
    CHECK(buf[0] == 0xC3, "EBCDIC 'C' expected at byte 0 (got %02X)", buf[0]);
    CHECK(be16(&buf[3200 + 24]) == 5, "format code");
    CHECK(be16(&buf[3200 + 20]) == 100, "samples per trace");
    CHECK(be16(&buf[3200 + 300]) == 0x0100, "revision");
    const uint8_t* th = &buf[3600 + 240 + 400];   // trace 2 header
    CHECK(be32(th) == 2, "trace sequence");
    CHECK((int32_t)be32(th + 36) == 110 - 320, "offset %d", (int32_t)be32(th + 36));
    CHECK((int32_t)be32(th + 48) == -800 && (int16_t)be16(th + 68) == -100, "source depth");
    CHECK((int32_t)be32(th + 72) == 32000 && (int32_t)be32(th + 80) == 11000 && (int16_t)be16(th + 70) == -100, "coordinates in cm");
    uint32_t u = be32(th + 240 + 4);
    float f; std::memcpy(&f, &u, 4);
    CHECK(f == tr[100 + 1], "sample value %g", f);
    // A 60 Hz sine stored every 1.3 ms from 0.4 ms on, read back at 1 ms
    std::vector<float> in(400);
    for (int g = 0; g < 400; g++) in[g] = (float)std::sin(2 * M_PI * 0.060 * (0.4 + 1.3 * g));
    const std::vector<float> rs = resampleGather(in.data(), 0, 1, 400, 400, 0.4, 1.3, 500);
    double worst = 0;
    for (int t = 20; t < 480; t++) worst = std::max(worst, std::fabs(rs[t] - std::sin(2 * M_PI * 0.060 * t)));
    std::printf("  resampler: 60 Hz sine from 1.3 ms to 1 ms samples, largest error %.1e\n", worst);
    CHECK(worst < 2e-3, "resampler error %.2e", worst);
}

static void testJson() {
    std::printf("[json] round trip + HTML-format file\n");
    SimParams p;
    p.fd_order = 6; p.dh = 2.5f; p.geology = GeologyModel::Fault; p.obs_enabled = false; p.sismo_ms = 3500;
    p.slo_delay_ms = 42.5f; p.slo_dither_ms = 120;
    std::string j = paramsToJson(p, 512.0);
    SimParams q;
    double ship = 0;
    std::string err;
    CHECK(paramsFromJson(j, q, ship, err), "parse own output: %s", err.c_str());
    CHECK(q.fd_order == 6 && q.dh == 2.5f && q.geology == GeologyModel::Fault && !q.obs_enabled && q.sismo_ms == 3500 && ship == 512 &&
              q.slo_delay_ms == 42.5f && q.slo_dither_ms == 120,
          "round trip values");
    // A file exactly as written by the browser version (all values are strings)
    const char* html = R"({ "sl_fdOrder": "8", "sl_dh": "2", "sl_dt": "0.4", "sl_npml": "30", "sl_freq": "35",
        "sl_amp": "2", "sl_cable": "500", "sl_groupSpace": "12.5", "sl_cableHead": "10", "sl_cableTail": "20",
        "sl_srcDepth": "8", "shipXSlider": "600", "sl_srcOff": "350", "sl_shipSrc": "50", "sl_srcRec": "100",
        "sl_shipSpeed": "4.5", "sl_shot": "25", "sl_geoModel": "flat", "sl_uiWidth": "2000", "sl_uiHeight": "800",
        "sl_obsSpace": "100", "sl_gain": "20", "sl_speed": "16.6", "sismoTimeSlider": "2000", "segyLenVal": "3000",
        "obs_enabled": true })";
    SimParams h;
    CHECK(paramsFromJson(html, h, ship, err), "parse HTML file: %s", err.c_str());
    CHECK(h.fd_order == 8 && h.dh == 2.0f && std::fabs(h.dt - 0.4f) < 1e-6f && h.receiver_spacing == 12.5f &&
              h.geology == GeologyModel::Flat && h.domain_W == 2000 && h.sismo_ms == 3000 && ship == 600,
          "HTML values");
    CHECK(std::fabs(h.slo_delay_ms - 25 * 2 * 0.4 / 6) < 1e-4 && h.slo_dither_ms == 0,
          "a file without the SLO delay keeps the 25 time steps it was made with (%.3f ms)", h.slo_delay_ms);
    CHECK(!paramsFromJson("{ bad json", h, ship, err), "malformed JSON must fail");
    CHECK(jsNum(0.1f) == "0.1" && jsNum(6.25f) == "6.25" && jsNum(40.0f) == "40", "float formatting: %s", jsNum(0.1f).c_str());
    SimParams n;
    const float dh0 = n.dh;
    CHECK(paramsFromJson(R"({"sl_dh": "nan", "sl_uiWidth": "inf", "sl_freq": 1e999})", n, ship, err) || true, "non-finite parse");
    CHECK(n.dh == dh0 && n.domain_W == 1200.0f && n.freq == 50.0f, "non-finite values must be ignored");
}

static void bench(bool haveGpu) {
    std::printf("[bench] steps per second (O10, full-domain box, no pixel pass)\n");
    struct Case { const char* name; double W, H, dh; };
    const Case cases[] = {{"default 1200x480 m @ 4 m", 1200, 480, 4}, {"medium 6000x2400 m @ 2 m", 6000, 2400, 2},
                          {"large 25000x12000 m @ 4 m", 25000, 12000, 4}};
    for (const Case& c : cases) {
        Setup s = makeSetup(c.W, c.H, c.dh);
        const size_t sismoSize = (size_t)(s.nRec * 2 + s.nObs) * kSismoStride;
        const int steps = c.W * c.H / (c.dh * c.dh) > 5e6 ? 40 : 400;
        auto st = makeSteps(s, 0, steps, 1e9);
        BatchJob J = makeJob(s, st, 10);
        for (int thr : {1, 2, 3, 4, 5, 6, 7, 8, 10, 12}) {
            if (std::getenv("FDTD_THREAD_SWEEP") == nullptr) break;
            CpuSolver cpu;
            cpu.init(s.W, s.H, thr, sismoSize);
            cpu.setMaterial(materialOf(s));
            cpu.setCpml(s.bx, s.ax, s.bz, s.az);
            cpu.submit(J); cpu.wait();
            auto t0 = std::chrono::steady_clock::now();
            cpu.submit(J); cpu.wait();
            double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            std::printf("  %-28s CPU(%2d thr): %9.1f steps/s\n", c.name, thr, steps / sec);
        }
        {
            CpuSolver cpu;
            int hc = (int)std::thread::hardware_concurrency();
            cpu.init(s.W, s.H, hc, sismoSize);
            cpu.setMaterial(materialOf(s));
            cpu.setCpml(s.bx, s.ax, s.bz, s.az);
            cpu.submit(J); cpu.wait();   // warm-up
            auto t0 = std::chrono::steady_clock::now();
            cpu.submit(J); cpu.wait();
            double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            std::printf("  %-28s %6dx%-5d CPU(%2d thr): %9.1f steps/s  (%.1f Mcells/s)\n", c.name, s.W, s.H, hc,
                        steps / sec, steps / sec * s.W * s.H / 1e6);
        }
        if (haveGpu) {
            GpuSolver gpu;
            std::string err;
            if (!gpu.init(s.W, s.H, s.nRec, s.nObs, err) || !gpu.ensurePrograms(10, err)) {
                std::printf("  %-28s GPU: %s\n", c.name, err.c_str());
                continue;
            }
            gpu.setMaterial(materialOf(s));
            gpu.setCpml(s.bx, s.ax, s.bz, s.az);
            gpu.setObs(s.obsX, s.obsY);
            gpu.submit(J, 0); gpu.wait();
            auto t0 = std::chrono::steady_clock::now();
            gpu.submit(J, 0); gpu.wait();
            double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            std::printf("  %-28s %6dx%-5d GPU          : %9.1f steps/s  (%.1f Mcells/s)\n", c.name, s.W, s.H, steps / sec,
                        steps / sec * s.W * s.H / 1e6);
            gpu.destroy();
        }
    }
}

// --snap DIR: write P snapshots (PGM, gray = 128 + P*gain) of the default scene, CPU and GPU
static void writePgm(const std::string& path, const std::vector<float>& P, int W, int H, float gain) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    std::fprintf(f, "P5\n%d %d\n255\n", W, H);
    std::vector<unsigned char> row(W);
    for (int j = 0; j < H; j++) {
        for (int i = 0; i < W; i++) {
            float v = std::max(-1.0f, std::min(1.0f, P[(size_t)j * W + i] * gain));
            row[i] = (unsigned char)std::lround(127.5f + v * 127.5f);
        }
        std::fwrite(row.data(), 1, W, f);
    }
    std::fclose(f);
}

static void snapshots(const std::string& dir, bool haveGpu) {
    Setup s = makeSetup(1200, 480, 4.0);
    const size_t sismoSize = (size_t)(s.nRec * 2 + s.nObs) * kSismoStride;
    CpuSolver cpu;
    cpu.init(s.W, s.H, 4, sismoSize);
    cpu.setMaterial(materialOf(s));
    cpu.setCpml(s.bx, s.ax, s.bz, s.az);
    GpuSolver gpu;
    std::string err;
    const bool g = haveGpu && gpu.init(s.W, s.H, s.nRec, s.nObs, err) && gpu.ensurePrograms(10, err);
    if (g) { gpu.setMaterial(materialOf(s)); gpu.setCpml(s.bx, s.ax, s.bz, s.az); gpu.setObs(s.obsX, s.obsY); }
    int done = 0;
    for (int target : {150, 300, 600, 1200, 2400}) {
        auto st = makeSteps(s, done, target - done, 12000);
        BatchJob J = makeJob(s, st, 10);
        cpu.submit(J); cpu.wait();
        if (g) { gpu.submit(J, 0); gpu.wait(); }
        done = target;
        writePgm(dir + "/cpu_" + std::to_string(target) + ".pgm", cpu.P(), s.W, s.H, 20.0f);
        if (g) { std::vector<float> gp; gpu.readP(gp); writePgm(dir + "/gpu_" + std::to_string(target) + ".pgm", gp, s.W, s.H, 20.0f); }
        float pmax = 0;
        for (float v : cpu.P()) pmax = std::max(pmax, std::fabs(v));
        std::printf("step %d  t=%.1f ms  max|P|=%.4g\n", target, target * s.SCALE / 6000.0 * s.dt * 1000.0, pmax);
    }
    if (g) gpu.destroy();
}

// --simsnap DIR MODE: run the full controller (CPU) with the expanding box on and off and
// dump P at a few simulated times, plus the box-on vs box-off difference.
static void simSnapshots(const std::string& dir, int modeIdx, bool minPhase, bool freeSurface = true, float dh = 4.0f,
                         std::vector<double> times = {100.0, 200.0, 350.0, 600.0}) {
    const Mode m = modeIdx == 0 ? Mode::CLO : modeIdx == 1 ? Mode::SLO : Mode::Trad;
    std::vector<std::vector<float>> runs[2];
    int W = 0, H = 0;
    for (int box = 0; box < 2; box++) {
        Simulation sim;
        sim.p.expanding_box = box == 1;
        if (minPhase) sim.p.wavelet = Wavelet::MinPhase;
        sim.p.free_surface = freeSurface;
        sim.p.dh = dh;
        sim.init(false);
        W = sim.gridW(); H = sim.gridH();
        sim.startMode(m);
        double now = 0;
        for (double tms : times) {
            while (sim.cycle_t * sim.dtPhy() * 1000.0 < tms) { now += 1.0 / 60; sim.update(now, 1.0 / 60); }
            sim.cpuSolver().wait();
            runs[box].push_back(sim.cpuSolver().P());
            {   // displayed RGBA texture (CPU colormap pass)
                const std::string raw = dir + "/pix_m" + std::to_string(modeIdx) + (minPhase ? "mp" : "") + (freeSurface ? "" : "_fs0") +
                                        (box ? "_box_" : "_full_") + std::to_string((int)tms) + ".rgba";
                FILE* rf = std::fopen(raw.c_str(), "wb");
                if (rf) { std::fwrite(sim.cpuSolver().pixels().data(), 4, sim.cpuSolver().pixels().size(), rf); std::fclose(rf); }
            }
            {   // raw float32 copy for analysis
                const std::string raw = dir + "/sim_m" + std::to_string(modeIdx) + (minPhase ? "mp" : "") + (freeSurface ? "" : "_fs0") +
                                        (box ? "_box_" : "_full_") + std::to_string((int)tms) + ".f32";
                FILE* rf = std::fopen(raw.c_str(), "wb");
                if (rf) { std::fwrite(sim.cpuSolver().P().data(), 4, sim.cpuSolver().P().size(), rf); std::fclose(rf); }
            }
            writePgm(dir + "/sim_m" + std::to_string(modeIdx) + (minPhase ? "mp" : "") + (freeSurface ? "" : "_fs0") + (box ? "_box_" : "_full_") + std::to_string((int)tms) + ".pgm",
                     sim.cpuSolver().P(), W, H, 20.0f);
            std::printf("box=%d t=%.1f ms (target %.0f) ship=%.1f\n", box, sim.cycle_t * sim.dtPhy() * 1000.0, tms, sim.sxShip);
        }
    }
    for (size_t k = 0; k < runs[0].size(); k++) {
        double mx = 0, md = 0;
        for (size_t i = 0; i < runs[0][k].size(); i++) {
            mx = std::max(mx, (double)std::fabs(runs[0][k][i]));
            md = std::max(md, (double)std::fabs(runs[0][k][i] - runs[1][k][i]));
        }
        std::printf("snap %zu: max|P| full=%.4g  max|full-box|=%.4g (rel %.2e)\n", k, mx, md, mx > 0 ? md / mx : 0);
    }
}

// --pml: absorption check in a homogeneous medium (free surface off, CPML on all sides).
// Reports the largest interior |P| after the direct wave has left, relative to its peak.
static void pmlCheck() {
    for (int order : {2, 10}) for (float v : {0.25f, 0.48f, 0.68f}) {
        Setup s = makeSetup(1200, 480, 4.0);
        std::fill(s.vsq.begin(), s.vsq.end(), v * v);
        cpmlZ(s.H, 40, s.dt, s.oceanY, s.SCALE, false, s.bz, s.az);
        const size_t sismoSize = (size_t)(s.nRec * 2 + s.nObs) * kSismoStride;
        CpuSolver cpu;
        cpu.init(s.W, s.H, 4, sismoSize);
        cpu.setMaterial(materialOf(s));
        cpu.setCpml(s.bx, s.ax, s.bz, s.az);
        const int cross = (int)(260 / (v * s.dt));   // steps to travel 260 cells (well past every boundary)
        double peak = 0, late = 0;
        int done = 0;
        while (done < cross * 2) {
            int n = std::min(200, cross * 2 - done);
            auto st = makeSteps(s, done, n, 1e9);
            for (auto& d : st) d.sj0 = (float)(s.H / 2);
            BatchJob J = makeJob(s, st, order);
            J.freeSurface = false;
            cpu.submit(J); cpu.wait();
            done += n;
            double mx = 0;
            for (int j = 40; j < s.H - 40; j++)
                for (int i = 40; i < s.W - 40; i++) mx = std::max(mx, (double)std::fabs(cpu.P()[(size_t)j * s.W + i]));
            if (done <= cross / 4) peak = std::max(peak, mx);
            if (done >= cross) late = std::max(late, mx);
        }
        std::printf("O%-2d v=%.2f  peak=%.4g  residual after exit=%.4g  (%.2f%%)\n", order, v, peak, late, 100 * late / peak);
    }
}

// Radiated pulse: homogeneous water, no free surface, 50 Hz source at the centre, P recorded
// 60 cells to the right. Returns the best normalised correlation with the target pulse
// (any lag, sign kept) and optionally writes "injected target received" per step.
static double radiatedPulse(Wavelet w, const char* dumpPath = nullptr, double* peakHz = nullptr) {
    Setup s = makeSetup(1200, 480, 4.0);
    std::fill(s.vsq.begin(), s.vsq.end(), 0.0625f);
    cpmlZ(s.H, 40, s.dt, s.oceanY, s.SCALE, false, s.bz, s.az);
    CpuSolver cpu;
    cpu.init(s.W, s.H, 4, (size_t)(s.nRec * 2 + s.nObs) * kSismoStride);
    cpu.setMaterial(materialOf(s));
    cpu.setCpml(s.bx, s.ax, s.bz, s.az);
    const double f = 50, dtp = s.SCALE / 6000.0 * s.dt;
    SourcePulse pulse;
    pulse.build(w, f);
    const std::vector<double> tp = targetPulse(w, 3 * kPulseRate);
    const int sj = s.H / 2, si = s.W / 2, n = 1500;
    std::vector<double> inj(n), tgt(n), rec(n), near(n);
    for (int k = 0; k < n; k++) {
        auto st = makeSteps(s, k, 1, 1e9);
        const double t = (k + 1) * dtp;
        inj[k] = pulse(t);
        tgt[k] = pulseAt(tp, f, t);
        st[0].val0 = (float)(inj[k] * 2.0 * s.dt * 0.4);
        st[0].act0 = st[0].val0 != 0 ? 1.f : 0.f;
        st[0].sj0 = (float)sj;
        BatchJob J = makeJob(s, st, 10);
        J.freeSurface = false;
        cpu.submit(J); cpu.wait();
        rec[k] = cpu.P()[(size_t)sj * s.W + si + 60];
        near[k] = cpu.P()[(size_t)sj * s.W + si + 8];
    }
    if (dumpPath) {
        FILE* fo = std::fopen(dumpPath, "w");
        for (int k = 0; k < n; k++) std::fprintf(fo, "%g %g %g %g\n", inj[k], tgt[k], rec[k], near[k]);
        std::fclose(fo);
    }
    if (peakHz) {   // spectral peak of the received pulse
        double bestA = 0;
        for (double fr = 1; fr <= 200; fr += 0.5) {
            double re = 0, im = 0;
            for (int k = 0; k < n; k++) { re += rec[k] * std::cos(2 * M_PI * fr * k * dtp); im -= rec[k] * std::sin(2 * M_PI * fr * k * dtp); }
            const double a = std::hypot(re, im);
            if (a > bestA) { bestA = a; *peakHz = fr; }
        }
    }
    double nt = 0, nr = 0, best = -2;
    for (int k = 0; k < n; k++) { nt += tgt[k] * tgt[k]; nr += rec[k] * rec[k]; }
    for (int lag = 0; lag < 800; lag++) {
        double c = 0;
        for (int k = 0; k + lag < n; k++) c += tgt[k] * rec[k + lag];
        best = std::max(best, c / std::sqrt(nt * nr));
    }
    return best;
}

static void testRadiatedPulse() {
    std::printf("[radiation] pulse 60 cells from the source matches the selected wavelet\n");
    for (Wavelet w : kAllWavelets) {
        double fPeak = 0;
        const double c = radiatedPulse(w, nullptr, &fPeak);
        const char* name = waveletName(w);
        std::printf("  %-8s correlation with target pulse = %.4f  radiated peak %.1f Hz\n", name, c, fPeak);
        // The Gaussian cannot be radiated with its net area (see SourcePulse): its main lobe matches,
        // followed by a shallow undershoot. The Gauss derivative's spectrum falls off slower than
        // the Ricker's (95 % of the energy below 2 f instead of 1.7 f): a little grid dispersion.
        const double bar = w == Wavelet::Gauss ? 0.90 : w == Wavelet::GaussDeriv ? 0.98 : 0.99;
        CHECK(c > bar, "%s: radiated pulse differs from the wavelet (corr %.4f)", name, c);
        if (w != Wavelet::Gauss) CHECK(std::fabs(fPeak - 50) <= 2.5, "%s: radiated dominant frequency %.1f Hz instead of 50", name, fPeak);
    }
}

// --gpusnap DIR GAIN [minphase]: run the controller on the GPU exactly like the app (Trad mode,
// free surface off, dh = 1 m) and dump the displayed wave texture at 100/150/200 ms.
static void gpuSnapshots(const std::string& dir, float gain, bool minPhase, bool forceCpu = false) {
    Simulation sim;
    sim.p.free_surface = false;
    sim.p.dh = 1.0f;
    sim.p.gain = gain;
    if (minPhase) sim.p.wavelet = Wavelet::MinPhase;
    sim.engine = forceCpu ? Engine::Cpu : Engine::Gpu;
    sim.init(true);
    std::printf("engine: %s\n", sim.usingGpu() ? "GPU" : "CPU");
    sim.startMode(Mode::Trad);
    double now = 0;
    for (double tms : {100.0, 150.0, 200.0}) {
        while (sim.cycle_t * sim.dtPhy() * 1000.0 < tms) { now += 1.0 / 60; sim.update(now, 1.0 / 60); }
        while (sim.eikonalBusy()) { now += 1.0 / 60; sim.update(now, 1.0 / 60); }
        sim.gpuSolver().wait();
        sim.cpuSolver().wait();
        now += 1.0 / 60; sim.p.speed_ms = 0.001f; sim.update(now, 1.0 / 60); sim.p.speed_ms = 16.7f;   // apply the finished batch (texture upload)
        glFinish();
        std::vector<uint8_t> px((size_t)sim.gridW() * sim.gridH() * 4);
        glBindTexture(GL_TEXTURE_2D, sim.waveTex);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        const std::string path = dir + "/" + (forceCpu ? "cpu" : "gpu") + "_tex_" + (minPhase ? "mp_" : "rk_") + std::to_string((int)gain) + "_" + std::to_string((int)tms) + ".rgba";
        FILE* f = std::fopen(path.c_str(), "wb");
        if (f) { std::fwrite(px.data(), 1, px.size(), f); std::fclose(f); }
        std::printf("t=%.1f ms  %dx%d\n", sim.cycle_t * sim.dtPhy() * 1000.0, sim.W_sim, sim.H_sim);
    }
}

int main(int argc, char** argv) {
    const bool doBench = argc > 1 && std::string(argv[1]) == "--bench";
    if (argc > 1 && std::string(argv[1]) == "--moving") { testMovingSource(); return failures ? 1 : 0; }
    if (argc > 1 && std::string(argv[1]) == "--canvas") { testModelCanvas(); return failures ? 1 : 0; }
    if (argc > 1 && std::string(argv[1]) == "--image") { testImageModel(); return failures ? 1 : 0; }
    if (argc > 1 && std::string(argv[1]) == "--skipgap") { testSkipGap(); return failures ? 1 : 0; }
    if (argc > 1 && std::string(argv[1]) == "--records") {
        testLiveSegyHeaders(); testExportTimes(); testChangeDuringRecord(); testSloDelay(); testStabilityLimit(); testResolutionGauge();
        return failures ? 1 : 0;
    }
    bool haveGpu = false;
    GLFWwindow* win = nullptr;
    if (glfwInit()) {
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        win = glfwCreateWindow(64, 64, "fdtd_tests", nullptr, nullptr);
        if (win) {
            glfwMakeContextCurrent(win);
            haveGpu = gladLoadGLLoader((GLADloadproc)glfwGetProcAddress) && GLAD_GL_VERSION_4_3;
            if (haveGpu) {
                std::string r, why; long long mx;
                haveGpu = GpuSolver::queryCapabilities(r, why, mx);
                std::printf("GPU: %s  (max SSBO %lld MB) %s\n", r.c_str(), mx / 1048576, why.c_str());
            }
        }
    }
    if (argc > 1 && std::string(argv[1]) == "--gpurecord") { testGpuRecordLength(haveGpu); return failures ? 1 : 0; }
    const bool speedOnly = argc > 1 && std::string(argv[1]) == "--speed";
    if (argc > 1 && std::string(argv[1]) == "--gauge") { testResolutionGauge(); return failures ? 1 : 0; }
    if (argc > 1 && std::string(argv[1]) == "--line") { testLineExport(); testSegy(); testJson(); return failures ? 1 : 0; }
    if (argc > 1 && std::string(argv[1]) == "--colormaps") { testColormaps(); return failures ? 1 : 0; }
    if (argc > 1 && std::string(argv[1]) == "--cellavg") { testCellAverage(); return failures ? 1 : 0; }
    if (argc > 1 && std::string(argv[1]) == "--smoothb") { testSmoothBoundaries(); return failures ? 1 : 0; }
    if (argc > 1 && std::string(argv[1]) == "--srcpos") { testSourceBetweenNodes(); return failures ? 1 : 0; }
    if (argc > 1 && std::string(argv[1]) == "--imagerun") { imageRun(argc, argv); return 0; }
    if (argc > 1 && std::string(argv[1]) == "--smoothmodel") { smoothModelDump(argc, argv); return 0; }
    if (argc > 2 && std::string(argv[1]) == "--scatter") {
        const std::string what = argc > 3 ? argv[3] : "";
        scatterDemo(argv[2], what == "salt" ? -2.0 : what.empty() ? -1.0 : std::atof(what.c_str()));
        return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "--boundaries") { testBoundaryReflections(); return failures ? 1 : 0; }
    if (argc > 1 && std::string(argv[1]) == "--regridtest") { testRegridAfterRun(); return failures ? 1 : 0; }
    if (argc > 3 && std::string(argv[1]) == "--gpusnap") {
        bool mp = false, cpuOnly = false;
        for (int a = 4; a < argc; a++) { if (std::string(argv[a]) == "minphase") mp = true; if (std::string(argv[a]) == "cpu") cpuOnly = true; }
        gpuSnapshots(argv[2], (float)std::atof(argv[3]), mp, cpuOnly);
        if (win) glfwDestroyWindow(win);
        glfwTerminate();
        return 0;
    }
    if (argc > 3 && std::string(argv[1]) == "--simsnap") {
        // optional: minphase|ricker, fs0 (free surface off), dh=<m>, t=<ms,ms,...>
        bool mp = false, fs = true; float dh = 4.0f; std::vector<double> times = {100.0, 200.0, 350.0, 600.0};
        for (int a = 4; a < argc; a++) {
            const std::string x = argv[a];
            if (x == "minphase") mp = true;
            else if (x == "fs0") fs = false;
            else if (x.rfind("dh=", 0) == 0) dh = (float)std::atof(x.c_str() + 3);
            else if (x.rfind("t=", 0) == 0) {
                times.clear();
                for (const char* c = x.c_str() + 2; *c;) { times.push_back(std::atof(c)); while (*c && *c != ',') c++; if (*c) c++; }
            }
        }
        simSnapshots(argv[2], std::atoi(argv[3]), mp, fs, dh, times);
        if (win) glfwDestroyWindow(win);
        glfwTerminate();
        return 0;
    }
    if (argc > 2 && std::string(argv[1]) == "--trace") {
        radiatedPulse(waveletFromArg(argc > 3 ? argv[3] : ""), argv[2]);
        glfwTerminate();
        return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "--pml") { pmlCheck(); glfwTerminate(); return 0; }
    if (argc > 2 && std::string(argv[1]) == "--snap") {
        snapshots(argv[2], haveGpu);
        if (win) glfwDestroyWindow(win);
        glfwTerminate();
        return 0;
    }
    // --part k/n: every n-th test, starting at the k-th (the parts are independent and can run at
    // the same time). --speed: the tests that compare times. The benchmark needs the machine to itself.
    int part = 1, parts = 1;
    if (argc > 2 && std::string(argv[1]) == "--part" &&
        (std::sscanf(argv[2], "%d/%d", &part, &parts) != 2 || parts < 1 || part < 1 || part > parts)) {
        std::printf("--part k/n: 1 <= k <= n\n");
        return 1;
    }
    const std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"Parity", [&] { testParity(haveGpu); }},
        {"GpuReinit", [&] { testGpuReinit(haveGpu); }},
        {"Pixels", [&] { testPixels(); }},
        {"Instability", [&] { testInstability(haveGpu); }},
        {"Eikonal", [&] { testEikonal(); }},
        {"Wavelets", [&] { testWavelets(); }},
        {"RadiatedPulse", [&] { testRadiatedPulse(); }},
        {"PipelineMatchesBarrier", [&] { testPipelineMatchesBarrier(); }},
        {"SourceWaveletController", [&] { testSourceWaveletController(); }},
        {"ReceiverInterpolation", [&] { testReceiverInterpolation(); }},
        {"RegridAfterRun", [&] { testRegridAfterRun(); }},
        {"BoundaryReflections", [&] { testBoundaryReflections(); }},
        {"Colormaps", [&] { testColormaps(); }},
        {"CellAverage", [&] { testCellAverage(); }},
        {"SmoothBoundaries", [&] { testSmoothBoundaries(); }},
        {"SourceBetweenNodes", [&] { testSourceBetweenNodes(); }},
        {"PulseEnd", [&] { testPulseEnd(); }},
        {"SkipGap", [&] { testSkipGap(); }},
        {"MovingSource", [&] { testMovingSource(); }},
        {"Density", [&] { testDensity(); }},
        {"ModelImport", [&] { testModelImport(); }},
        {"ImageModel", [&] { testImageModel(); }},
        {"ModelCanvas", [&] { testModelCanvas(); }},
        {"LineExport", [&] { testLineExport(); }},
        {"LiveSegyHeaders", [&] { testLiveSegyHeaders(); }},
        {"ExportTimes", [&] { testExportTimes(); }},
        {"ChangeDuringRecord", [&] { testChangeDuringRecord(); }},
        {"SloDelay", [&] { testSloDelay(); }},
        {"StabilityLimit", [&] { testStabilityLimit(); }},
        {"ResolutionGauge", [&] { testResolutionGauge(); }},
        {"GpuRecordLength", [&] { testGpuRecordLength(haveGpu); }},
        {"GpuRecordsClo", [&] { testGpuRecordsClo(haveGpu); }},
        {"EngineSwitch", [&] { testEngineSwitch(haveGpu); }},
        {"Segy", [&] { testSegy(); }},
        {"Json", [&] { testJson(); }},
    };
    // They compare times and need the machine to themselves: not in a part
    const std::vector<std::pair<const char*, std::function<void()>>> timed = {
        {"EngineChoice", [&] { testEngineChoice(haveGpu); }},
        {"RecordCopyCost", [&] { testRecordCopyCost(haveGpu); }},
        {"CpuUnderLoad", [&] { testCpuUnderLoad(); }},
    };
    std::vector<std::pair<const char*, std::function<void()>>> run;
    if (!speedOnly) for (size_t t = part - 1; t < tests.size(); t += parts) run.push_back(tests[t]);
    if (parts == 1) run.insert(run.end(), timed.begin(), timed.end());
    std::string times;
    for (const auto& [name, test] : run) {
        const auto t0 = std::chrono::steady_clock::now();
        test();
        char b[80];
        std::snprintf(b, sizeof(b), "  %-28s %6.1f s\n", name, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
        times += b;
    }
    std::printf("\n[times] part %d/%d: %d of %d tests%s\n%s", part, parts, (int)run.size(), (int)(tests.size() + timed.size()),
                parts > 1 ? " (the speed tests run on their own: --speed)" : "", times.c_str());
    if (doBench) bench(haveGpu);
    if (win) glfwDestroyWindow(win);
    glfwTerminate();
    std::printf(failures ? "\n%d FAILURE(S)\n" : "\nALL TESTS PASSED\n", failures);
    return failures ? 1 : 0;
}
