#include "GpuSolver.hpp"
#include <glad/glad.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "Params.hpp"
#include "Shaders.hpp"

namespace {
// Work-group tile (overridable through FDTD_TILE=XxY for benchmarking)
int tileDim(int which) {
    static int tx = 0, ty = 0;
    if (!tx) {
        tx = 64; ty = 4;   // measured on RX 5700 XT: ~18 % faster than 16x16 on large grids
        if (const char* e = std::getenv("FDTD_TILE")) { int a = 0, b = 0; if (std::sscanf(e, "%dx%d", &a, &b) == 2 && a > 0 && b > 0) { tx = a; ty = b; } }
    }
    return which ? ty : tx;
}
int tileX() { return tileDim(0); }
int tileY() { return tileDim(1); }
enum Binding { B_P = 0, B_VX, B_VZ, B_K, B_PSIVX, B_PSIVZ, B_PSIPX, B_PSIPZ, B_CPML, B_SISMO, B_STEPS, B_OBS, B_RECVK,
               B_BUOYX, B_BUOYZ, B_COUNT };
static_assert(B_COUNT <= 15, "binding 15 is kClear's");

struct ParamsUBO {   // std140, all scalars → tightly packed
    int W, H, boxX0, boxY0;
    int boxX1, boxY1, sjSurf, nRec;
    int nObs, freeSurf; float dt, scale;
    float cable, gain; int pad0, pad1;
};
static_assert(sizeof(ParamsUBO) == 64, "UBO layout");

} // namespace

GpuSolver::~GpuSolver() { destroy(); }

bool GpuSolver::queryCapabilities(std::string& renderer, std::string& reason, long long& maxSsbo) {
    const char* r = (const char*)glGetString(GL_RENDERER);
    renderer = r ? r : "GPU";
    // Trim vendor noise: "Intel(R) Graphics" stays short enough for the badge
    if (!GLAD_GL_VERSION_4_3) {
        reason = "Ekran kartı sürücüsü OpenGL 4.3 compute shader desteklemiyor.";
        return false;
    }
    GLint blocks = 0;
    glGetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS, &blocks);
    GLint bindings = 0;
    glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &bindings);
    if (bindings < 16) {
        reason = "GPU yeterli storage buffer bağlama noktası sunmuyor (" + std::to_string(bindings) + " < 16).";
        return false;
    }
    if (blocks < 12) {
        reason = "GPU compute shader başına yeterli storage buffer sunmuyor (" + std::to_string(blocks) + " < 12).";
        return false;
    }
    GLint64 sz = 0;
    glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &sz);
    maxSsbo = sz;
    return true;
}

void GpuSolver::destroy() {
    releaseBuffers();
    for (auto& [o, p] : programs_)
        for (unsigned prog : {p.vel, p.pres, p.src, p.sismo, p.pix})
            if (prog) glDeleteProgram(prog);
    programs_.clear();
    if (clearProg_) glDeleteProgram(clearProg_);
    clearProg_ = 0;
}

void GpuSolver::releaseBuffers() {
    if (fence_) { glDeleteSync((GLsync)fence_); fence_ = nullptr; }
    if (buf_[0]) glDeleteBuffers(B_COUNT, buf_);
    std::memset(buf_, 0, sizeof(buf_));
    if (ubo_) glDeleteBuffers(1, &ubo_);
    if (readback_) glDeleteBuffers(1, &readback_);
    ubo_ = readback_ = 0;
    ready_ = false;
}

void GpuSolver::allocBuffer(int b, size_t bytes, bool cpuWritable, std::vector<float>& zeros) {
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf_[b]);
    bytes = std::max<size_t>(bytes, 16);
    if (zeros.size() * 4 < bytes) zeros.assign(bytes / 4 + 1, 0.0f);
    if (glBufferStorage) glBufferStorage(GL_SHADER_STORAGE_BUFFER, bytes, zeros.data(), cpuWritable ? GL_DYNAMIC_STORAGE_BIT : 0);
    else glBufferData(GL_SHADER_STORAGE_BUFFER, bytes, zeros.data(), cpuWritable ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW);
    bufFloats_[b] = bytes / 4;
}

void GpuSolver::setSismoStride(int stride) {
    if (!ready_ || stride == stride_) return;
    wait();
    stride_ = stride;
    sismo_.assign((size_t)(nRec_ * 2 + nObs_) * stride, 0.0f);
}

bool GpuSolver::init(int W, int H, int nRec, int nObs, std::string& err, int sismoStride) {
    releaseBuffers();
    while (glGetError() != GL_NO_ERROR) {}
    W_ = W; H_ = H; nRec_ = nRec; nObs_ = nObs; stride_ = sismoStride;
    const size_t N = (size_t)W * H;
    sismo_.assign((size_t)(nRec * 2 + nObs) * stride_, 0.0f);

    glGenBuffers(B_COUNT, buf_);
    // Immutable, GPU-only storage for the big field buffers. With glBufferData(GL_DYNAMIC_DRAW)
    // the AMD driver placed them in system memory once they outgrew the caches, and every step
    // streamed the whole wavefield over PCIe (~14 GB/s, i.e. ~200 Mcells/s on any grid size).
    // Only the small per-batch buffers keep CPU-update rights (GL_DYNAMIC_STORAGE_BIT);
    // the material model goes up through a staging copy (setMaterial).
    // Buffers are created from zero-filled data. glClearBufferData is not used anywhere: the
    // Intel Graphics driver ignored it on these GPU-only buffers, so a new solver could start
    // from a deleted buffer's contents (Vz came up holding the previous velocity model) and
    // a cleared wavefield kept its old values. Runtime clears go through kClear (zeroBuffer).
    std::vector<float> zeros;
    for (int b : {B_P, B_VX, B_VZ, B_K, B_PSIVX, B_PSIVZ, B_PSIPX, B_PSIPZ, B_BUOYX, B_BUOYZ}) allocBuffer(b, N * 4, false, zeros);
    allocBuffer(B_CPML, (size_t)(2 * W + 2 * H) * 4, true, zeros);
    const size_t batchSamples = (size_t)MAX_STEPS * traces();   // a step adds to one row at most
    allocBuffer(B_SISMO, batchSamples * 4, false, zeros);
    allocBuffer(B_STEPS, (size_t)MAX_STEPS * sizeof(StepData), true, zeros);
    allocBuffer(B_OBS, (size_t)std::max(1, nObs) * 8, true, zeros);
    {   // receiver interpolation kernel: constant, uploaded once
        const std::vector<float>& tb = recvKernelTable();
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf_[B_RECVK]);
        if (glBufferStorage) glBufferStorage(GL_SHADER_STORAGE_BUFFER, tb.size() * 4, tb.data(), 0);
        else glBufferData(GL_SHADER_STORAGE_BUFFER, tb.size() * 4, tb.data(), GL_STATIC_DRAW);
    }

    glGenBuffers(1, &ubo_);
    glBindBuffer(GL_UNIFORM_BUFFER, ubo_);
    glBufferData(GL_UNIFORM_BUFFER, sizeof(ParamsUBO), nullptr, GL_DYNAMIC_DRAW);

    glGenBuffers(1, &readback_);
    glBindBuffer(GL_COPY_WRITE_BUFFER, readback_);
    glBufferData(GL_COPY_WRITE_BUFFER, ((size_t)W + batchSamples) * 4, nullptr, GL_STREAM_READ);
    rows_.clear();
    probeValid_ = false;

    cpmlHost_.assign(2 * W + 2 * H, 0.0f);
    GLenum e = glGetError();
    if (e == GL_OUT_OF_MEMORY) { err = "GPU belleği yetersiz (GL_OUT_OF_MEMORY)."; releaseBuffers(); return false; }
    ready_ = true;
    return true;
}

unsigned GpuSolver::makeProgram(int order, const char* body, std::string& err) {
    std::string src = "#version 430\n#define FD_ORDER " + std::to_string(order) + "\n#define TILE_X " + std::to_string(tileX()) +
                      "\n#define TILE_Y " + std::to_string(tileY()) + "\n#define RECV_HALF " + std::to_string(kRecvHalf) +
                      "\n#define RECV_RES " + std::to_string(kRecvRes) + "\n" + shaders::kHeader + body;
    const char* s = src.c_str();
    GLuint sh = glCreateShader(GL_COMPUTE_SHADER);
    glShaderSource(sh, 1, &s, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096]; glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
        err = std::string("Shader derleme hatası: ") + log;
        glDeleteShader(sh);
        return 0;
    }
    GLuint p = glCreateProgram();
    glAttachShader(p, sh);
    glLinkProgram(p);
    glDeleteShader(sh);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[4096]; glGetProgramInfoLog(p, sizeof(log), nullptr, log);
        err = std::string("Shader bağlama hatası: ") + log;
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

bool GpuSolver::ensurePrograms(int order, std::string& err) {
    if (programs_.count(order)) return true;
    Programs p;
    p.vel = makeProgram(order, shaders::kVelocity, err);
    p.pres = p.vel ? makeProgram(order, shaders::kPressure, err) : 0;
    p.src = p.pres ? makeProgram(order, shaders::kSource, err) : 0;
    p.sismo = p.src ? makeProgram(order, shaders::kSismo, err) : 0;
    p.pix = p.sismo ? makeProgram(order, shaders::kPixels, err) : 0;
    if (!p.pix) {
        for (unsigned prog : {p.vel, p.pres, p.src, p.sismo}) if (prog) glDeleteProgram(prog);
        return false;
    }
    unsigned progs[5] = {p.vel, p.pres, 0, p.src, p.sismo};
    for (int k = 0; k < 5; k++) p.locStep[k] = progs[k] ? glGetUniformLocation(progs[k], "uStep") : -1;
    programs_[order] = p;
    return true;
}

void GpuSolver::setMaterial(const Material& m) {
    wait();
    // The model buffers are GPU-only: upload through a temporary staging buffer
    auto upload = [&](int b, const std::vector<float>& v) {
        GLuint staging = 0;
        glGenBuffers(1, &staging);
        glBindBuffer(GL_COPY_READ_BUFFER, staging);
        glBufferData(GL_COPY_READ_BUFFER, v.size() * 4, v.data(), GL_STREAM_COPY);
        glBindBuffer(GL_COPY_WRITE_BUFFER, buf_[b]);
        glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, v.size() * 4);
        glDeleteBuffers(1, &staging);
    };
    upload(B_K, m.K);
    upload(B_BUOYX, m.buoyX);
    upload(B_BUOYZ, m.buoyZ);
}

void GpuSolver::setCpml(const std::vector<float>& bx, const std::vector<float>& ax,
                        const std::vector<float>& bz, const std::vector<float>& az) {
    wait();
    std::copy(bx.begin(), bx.end(), cpmlHost_.begin());
    std::copy(ax.begin(), ax.end(), cpmlHost_.begin() + W_);
    std::copy(bz.begin(), bz.end(), cpmlHost_.begin() + 2 * W_);
    std::copy(az.begin(), az.end(), cpmlHost_.begin() + 2 * W_ + H_);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf_[B_CPML]);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, cpmlHost_.size() * 4, cpmlHost_.data());
}

void GpuSolver::setCpmlZ(const std::vector<float>& bz, const std::vector<float>& az) {
    wait();
    std::copy(bz.begin(), bz.end(), cpmlHost_.begin() + 2 * W_);
    std::copy(az.begin(), az.end(), cpmlHost_.begin() + 2 * W_ + H_);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf_[B_CPML]);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, cpmlHost_.size() * 4, cpmlHost_.data());
}

void GpuSolver::setObs(const std::vector<float>& obsX, const std::vector<float>& obsY) {
    wait();
    std::vector<float> v(2 * std::max(1, nObs_), 0.0f);
    for (int i = 0; i < nObs_ && i < (int)obsX.size(); i++) { v[2 * i] = obsX[i]; v[2 * i + 1] = obsY[i]; }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf_[B_OBS]);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, v.size() * 4, v.data());
}

// Zero a buffer with a compute pass (see init for why not glClearBufferData)
void GpuSolver::zeroBuffer(int b) {
    if (!clearProg_) {
        std::string err;
        clearProg_ = makeProgram(2, shaders::kClear, err);
        if (!clearProg_) return;
        clearCountLoc_ = glGetUniformLocation(clearProg_, "uCount");
    }
    const size_t n = bufFloats_[b];
    glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, kClearBinding, buf_[b]);
    glUseProgram(clearProg_);
    glUniform1ui(clearCountLoc_, (GLuint)n);
    glDispatchCompute((GLuint)std::min<size_t>((n + 255) / 256, 65535), 1, 1);   // grid-stride loop in the shader
    glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    glUseProgram(0);
}

void GpuSolver::clearFields() { wait(); for (int b : {B_P, B_VX, B_VZ}) zeroBuffer(b); }
void GpuSolver::clearPsi() { wait(); for (int b : {B_PSIVX, B_PSIVZ, B_PSIPX, B_PSIPZ}) zeroBuffer(b); }
void GpuSolver::clearSismo() {
    wait();
    std::fill(sismo_.begin(), sismo_.end(), 0.0f);
}

void GpuSolver::submit(const BatchJob& J, unsigned waveTex) {
    wait();
    const Programs& pr = programs_.at(J.fd_order);
    const int steps = std::min(J.steps, MAX_STEPS);

    ParamsUBO u{};
    u.W = W_; u.H = H_;
    u.boxX0 = J.bxmin; u.boxY0 = J.bymin; u.boxX1 = J.bxmax; u.boxY1 = J.bymax;
    u.sjSurf = J.sj_surf; u.nRec = nRec_; u.nObs = nObs_;
    u.freeSurf = J.freeSurface ? 1 : 0; u.dt = J.dt; u.scale = J.SCALE;
    u.cable = J.cable_len; u.gain = J.gainNorm;
    glBindBuffer(GL_UNIFORM_BUFFER, ubo_);
    glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(u), &u);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubo_);

    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf_[B_STEPS]);
    // The recording shader fills one row of traces per stored sample the batch adds to
    BatchJob sent = J;
    sent.steps = steps;
    sampleRows(sent, rows_, &rowOf_);
    upload_.assign(J.stepData, J.stepData + steps);
    for (int s = 0; s < steps; s++) {
        upload_[s].gy_pix = (float)std::max(0, rowOf_[s]);
        upload_[s].rec_valid = rowOf_[s] < 0 ? 0.0f : s == 0 || rowOf_[s - 1] != rowOf_[s] ? 2.0f : 1.0f;
    }
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, (size_t)steps * sizeof(StepData), upload_.data());
    for (int b = 0; b < B_COUNT; b++) glBindBufferBase(GL_SHADER_STORAGE_BUFFER, b, buf_[b]);

    const int x0 = std::max(0, J.bxmin), y0 = std::max(0, J.bymin);
    const int boxW = std::max(0, J.bxmax - x0 + 1), boxH = std::max(0, J.bymax - y0 + 1);
    const GLuint wx = (boxW + tileX() - 1) / tileX(), wy = (boxH + tileY() - 1) / tileY();
    const GLuint wxRec = (nRec_ + nObs_ + 127) / 128;

    for (int s = 0; s < steps && wx > 0 && wy > 0; s++) {
        const StepData& sd = upload_[s];
        glUseProgram(pr.vel);  glUniform1i(pr.locStep[0], s); glDispatchCompute(wx, wy, 1);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        glUseProgram(pr.pres); glUniform1i(pr.locStep[1], s); glDispatchCompute(wx, wy, 1);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        // (free surface: applied inside the pressure pass; rows < H2 are never written and stay 0)
        if (sd.act0 > 0.5f || sd.act1 > 0.5f) {
            glUseProgram(pr.src); glUniform1i(pr.locStep[3], s); glDispatchCompute(1, 1, 1);
            glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        }
        if (sd.rec_valid > 0.5f && wxRec > 0) {
            glUseProgram(pr.sismo); glUniform1i(pr.locStep[4], s); glDispatchCompute(wxRec, 1, 1);
            glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        }
        if ((s & 31) == 31) glFlush();   // keep command packets short (avoids driver TDR on big grids)
    }

    if (J.renderPixels && waveTex && wx > 0 && wy > 0) {
        glBindImageTexture(0, waveTex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
        glUseProgram(pr.pix);
        glDispatchCompute(wx, wy, 1);
        glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
    }
    glUseProgram(0);

    // Async readback of the probe row and the batch's samples: copy now, read when the fence signals
    glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    glBindBuffer(GL_COPY_WRITE_BUFFER, readback_);
    if (wx == 0 || wy == 0) rows_.clear();   // nothing ran
    if (const size_t n = rows_.size() * traces()) {
        glBindBuffer(GL_COPY_READ_BUFFER, buf_[B_SISMO]);
        glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, (GLintptr)W_ * 4, (GLsizeiptr)n * 4);
    }
    probeValid_ = J.probeRow >= 0 && J.probeRow < H_;
    if (probeValid_) {
        glBindBuffer(GL_COPY_READ_BUFFER, buf_[B_P]);
        glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, (GLintptr)J.probeRow * W_ * 4, 0, (GLsizeiptr)W_ * 4);
    }
    fence_ = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
}

void GpuSolver::finishReadback() {
    glDeleteSync((GLsync)fence_);
    fence_ = nullptr;
    glBindBuffer(GL_COPY_WRITE_BUFFER, readback_);
    const size_t nT = traces(), nR = rows_.size();
    back_.resize((size_t)W_ + nR * nT);
    glGetBufferSubData(GL_COPY_WRITE_BUFFER, 0, (GLsizeiptr)back_.size() * 4, back_.data());
    // Trace by trace: neighbouring samples of a trace are neighbours in the record
    const float* win = back_.data() + W_;
    for (size_t i = 0; i < nT; i++)
        for (size_t r = 0; r < nR; r++) {
            const size_t trace = i < (size_t)nRec_ ? rows_[r].off + i * stride_ : (size_t)(nRec_ + i) * stride_;
            sismo_[trace + rows_[r].gy] += win[r * nT + i];
        }
    unstable_ = false;
    if (probeValid_) {
        for (int i = 0; i < W_; i++) {
            const float v = back_[i];
            uint32_t bits; std::memcpy(&bits, &v, 4);
            if ((bits & 0x7f800000u) == 0x7f800000u || (bits & 0x7fffffffu) > 0x47c35000u) { unstable_ = true; break; }   // NaN/Inf or |v| > 1e5
        }
    }
}

bool GpuSolver::poll() {
    if (!fence_) return false;
    GLenum r = glClientWaitSync((GLsync)fence_, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
    if (r == GL_ALREADY_SIGNALED || r == GL_CONDITION_SATISFIED) { finishReadback(); return true; }
    return false;
}

void GpuSolver::wait() {
    if (!fence_) return;
    while (true) {
        GLenum r = glClientWaitSync((GLsync)fence_, GL_SYNC_FLUSH_COMMANDS_BIT, 100000000);
        if (r != GL_TIMEOUT_EXPIRED) break;
    }
    finishReadback();
}

void GpuSolver::readP(std::vector<float>& out) {
    wait();
    out.resize((size_t)W_ * H_);
    glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf_[B_P]);
    glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, out.size() * 4, out.data());
}
void GpuSolver::readBuf(int b, size_t n, std::vector<float>& out) {
    wait(); out.resize(n); glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf_[b]); glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, n * 4, out.data());
}
