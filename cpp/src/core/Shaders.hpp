#pragma once
// GLSL 4.30 compute port of WGSL_FDTD (gpu_engine.js).
// FD_ORDER is injected as a #define so each program is specialised at compile time.

namespace shaders {

inline const char* kHeader = R"GLSL(
layout(std430, binding = 0) buffer B0 { float P[]; };
layout(std430, binding = 1) buffer B1 { float Vx[]; };
layout(std430, binding = 2) buffer B2 { float Vz[]; };
layout(std430, binding = 3) readonly buffer B3 { float Kmod[]; };   // K = rho v^2 (Material.hpp)
layout(std430, binding = 4) buffer B4 { float psiVx[]; };
layout(std430, binding = 5) buffer B5 { float psiVz[]; };
layout(std430, binding = 6) buffer B6 { float psiPx[]; };
layout(std430, binding = 7) buffer B7 { float psiPz[]; };
layout(std430, binding = 8) readonly buffer B8 { float cpml[]; };   // bx[W] | ax[W] | bz[H] | az[H]
layout(std430, binding = 9) buffer B9 { float sismo[]; };   // the batch's samples: row gy_pix, column trace
struct StepData {
    float si0, sj0, val0, act0;
    float si1, sj1, val1, act1;
    float sxShip, gy_pix, sismo_off, rec_valid;
    float ry_head, ry_tail, cable_head_x, rec_w;
};
layout(std430, binding = 10) readonly buffer B10 { StepData steps[]; };
layout(std430, binding = 11) readonly buffer B11 { vec2 obsPos[]; };  // OBS x, depth (m)
layout(std430, binding = 12) readonly buffer B12 { float recvK[]; };  // recvKernelTable()
layout(std430, binding = 13) readonly buffer B13 { float buoyX[]; };  // 1 / rho at the Vx nodes
layout(std430, binding = 14) readonly buffer B14 { float buoyZ[]; };  // 1 / rho at the Vz nodes

layout(std140, binding = 0) uniform Params {
    int W; int H; int boxX0; int boxY0;
    int boxX1; int boxY1; int sjSurf; int nRec;
    int nObs; int freeSurf; float dt; float scale;
    float cable; float gain; int _pad0; int _pad1;
};
uniform int uStep;

#if FD_ORDER == 2
const int H2 = 1; const float C[1] = float[1](1.0);
#elif FD_ORDER == 4
const int H2 = 2; const float C[2] = float[2](9.0/8.0, -1.0/24.0);
#elif FD_ORDER == 6
const int H2 = 3; const float C[3] = float[3](75.0/64.0, -25.0/384.0, 3.0/640.0);
#elif FD_ORDER == 8
const int H2 = 4; const float C[4] = float[4](1225.0/1024.0, -245.0/3072.0, 49.0/5120.0, -5.0/7168.0);
#else
const int H2 = 5; const float C[5] = float[5](19845.0/16384.0, -735.0/8192.0, 567.0/40960.0, -405.0/229376.0, 35.0/294912.0);
#endif
)GLSL";

// Phase 1: velocity update + CPML psi (same index limits as the CPU kernel)
inline const char* kVelocity = R"GLSL(
layout(local_size_x = TILE_X, local_size_y = TILE_Y) in;
void main() {
    int i = int(gl_GlobalInvocationID.x) + max(0, boxX0);
    int j = int(gl_GlobalInvocationID.y) + max(0, boxY0);
    if (i < H2 - 1 || i > min(W - H2 - 1, boxX1)) return;
    if (j < H2 - 1 || j >= min(boxY1, H - H2)) return;
    int idx = j * W + i;
    float dPx = P[idx + 1] - P[idx];
    float dPz = P[idx + W] - P[idx];
    // CPML memory only inside the absorbing layers (a = 0 elsewhere, where psi stays 0):
    // skipping the 4 psi loads/stores per cell halves the interior memory traffic
    float px = 0.0, pz = 0.0;
    float ax = cpml[W + i], az = cpml[2 * W + H + j];
    if (ax != 0.0) { px = cpml[i] * psiVx[idx] + ax * dPx; psiVx[idx] = px; }
    if (az != 0.0) { pz = cpml[2 * W + j] * psiVz[idx] + az * dPz; psiVz[idx] = pz; }
    float sDx = C[0] * dPx, sDz = C[0] * dPz;
    for (int k = 1; k < H2; k++) {
        sDx += C[k] * (P[idx + k + 1] - P[idx - k]);
        sDz += C[k] * (P[idx + (k + 1) * W] - P[idx - k * W]);
    }
    Vx[idx] -= dt * buoyX[idx] * (sDx + px);
    Vz[idx] -= dt * buoyZ[idx] * (sDz + pz);
}
)GLSL";

// Phase 2: pressure update + CPML psi
inline const char* kPressure = R"GLSL(
layout(local_size_x = TILE_X, local_size_y = TILE_Y) in;
void main() {
    int i = int(gl_GlobalInvocationID.x) + max(0, boxX0);
    int j = int(gl_GlobalInvocationID.y) + max(0, boxY0);
    if (i < H2 || i > min(W - H2 - 1, boxX1)) return;
    if (j < H2 || j >= min(boxY1, H - H2)) return;
    int idx = j * W + i;
    // Dirichlet free surface folded in (was a separate dispatch + barrier every step): rows at
    // and above the sea surface are held at 0. Their CPML memory only ever fed those rows.
    if (freeSurf != 0 && j <= sjSurf) { P[idx] = 0.0; return; }
    float dVx1 = Vx[idx] - Vx[idx - 1];
    float dVz1 = Vz[idx] - Vz[idx - W];
    float px = 0.0, pz = 0.0;
    float ax = cpml[W + i], az = cpml[2 * W + H + j];
    if (ax != 0.0) { px = cpml[i] * psiPx[idx] + ax * dVx1; psiPx[idx] = px; }
    if (az != 0.0) { pz = cpml[2 * W + j] * psiPz[idx] + az * dVz1; psiPz[idx] = pz; }
    float dVx = C[0] * dVx1, dVz = C[0] * dVz1;
    for (int k = 1; k < H2; k++) {
        dVx += C[k] * (Vx[idx + k] - Vx[idx - k - 1]);
        dVz += C[k] * (Vz[idx + k * W] - Vz[idx - (k + 1) * W]);
    }
    P[idx] -= dt * Kmod[idx] * (dVx + px + dVz + pz);
}
)GLSL";

// Zero the buffer bound at binding 15 (GpuSolver::zeroBuffer; replaces glClearBufferData,
// which the Intel Graphics driver ignored). Grid-stride loop: any size from one dispatch.
inline const char* kClear = R"GLSL(
layout(local_size_x = 256) in;
layout(std430, binding = 15) writeonly buffer B15 { float zbuf[]; };
uniform uint uCount;
void main() {
    for (uint i = gl_GlobalInvocationID.x; i < uCount; i += gl_NumWorkGroups.x * 256u) zbuf[i] = 0.0;
}
)GLSL";

// Phase 3b: point-source injection (see CpuSolver::serialRows). A single invocation
// handles both shots so coinciding sources never race. The source between the nodes, spread
// over 12 x 12 of them with the receivers' windowed sinc (axisWeights / sourceWeights in
// SolverTypes.hpp); weights above a free surface go, negated, to their mirror rows.
inline const char* kSource = R"GLSL(
layout(local_size_x = 1) in;
const int NT = 2 * RECV_HALF;
int axisW(float f, out float c[NT]) {
    float x0 = floor(f);
    int i0 = int(x0);
    float t = f - x0;
    if (t < 1e-4 || t > 1.0 - 1e-4) {
        for (int k = 0; k < NT; k++) c[k] = 0.0;
        if (t > 0.5) i0++;
        c[RECV_HALF - 1] = 1.0;
        return i0;
    }
    float sum = 0.0;
    for (int k = 0; k < NT; k++) {
        float x = (t - float(k - RECV_HALF + 1) + float(RECV_HALF)) * float(RECV_RES);
        int q = min(int(x), NT * RECV_RES - 1);
        c[k] = recvK[q] + (x - float(q)) * (recvK[q + 1] - recvK[q]);
        sum += c[k];
    }
    for (int k = 0; k < NT; k++) c[k] /= sum;
    return i0;
}
void inject(float sif, float sjf, float val) {
    float cx[NT], cz[NT];
    int i0 = axisW(sif, cx), j0 = axisW(sjf, cz);
    for (int b = 0; b < NT; b++) {
        if (cz[b] == 0.0) continue;
        int j = j0 - RECV_HALF + 1 + b;
        float wz = cz[b];
        if (freeSurf != 0 && j <= sjSurf) {
            if (j == sjSurf) continue;
            j = 2 * sjSurf - j;
            wz = -wz;
        }
        if (j <= 1 || j >= H - 1) continue;
        for (int a = 0; a < NT; a++) {
            int i = i0 - RECV_HALF + 1 + a;
            if (cx[a] != 0.0 && i > 1 && i < W - 1) P[j * W + i] += val * 6.21336 * wz * cx[a];   // kSourceGain
        }
    }
}
void main() {
    StepData s = steps[uStep];
    if (s.act0 > 0.5) inject(s.si0, s.sj0, s.val0);
    if (s.act1 > 0.5) inject(s.si1, s.sj1, s.val1);
}
)GLSL";

// Phase 3c: sismogram recording (streamer receivers, then OBS) into the samples of this batch:
// GpuSolver::submit puts the row in gy_pix and rec_valid = 2 on the first step of a row
inline const char* kSismo = R"GLSL(
layout(local_size_x = 128) in;
float node(int i, int j) { return (i > 0 && i < W && j > 0 && j < H) ? P[j * W + i] : 0.0; }
void main() {
    int r = int(gl_GlobalInvocationID.x);
    StepData s = steps[uStep];
    if (r >= nRec + nObs || s.rec_valid < 0.5) return;
    int gy = int(s.gy_pix);
    float rx, ry;
    if (r < nRec) {
        float spacing = nRec > 1 ? cable / float(nRec - 1) : 0.0;
        float norm = nRec > 1 ? float(r) / float(nRec - 1) : 0.0;
        rx = s.cable_head_x - cable + float(r) * spacing;
        ry = s.ry_tail + (s.ry_head - s.ry_tail) * norm;
    } else {
        int o = r - nRec;
        rx = obsPos[o].x; ry = obsPos[o].y;
    }
    // Kaiser-windowed sinc along x (recvKernel in SolverTypes.hpp, tabulated), linear along z
    // (see CpuSolver::serialRows)
    float fx = rx / scale, fy = ry / scale;
    float x0 = floor(fx), y0 = floor(fy);
    int i0 = int(x0), j0 = int(y0);
    float t = fx - x0, wy = fy - y0;
    float top = 0.0, bot = 0.0, sum = 0.0;
    for (int k = 0; k < 2 * RECV_HALF; k++) {
        float x = (t - float(k - RECV_HALF + 1) + float(RECV_HALF)) * float(RECV_RES);
        int q = min(int(x), 2 * RECV_HALF * RECV_RES - 1);
        float v = recvK[q] + (x - float(q)) * (recvK[q + 1] - recvK[q]);
        sum += v;
        top += v * node(i0 - RECV_HALF + 1 + k, j0);
        bot += v * node(i0 - RECV_HALF + 1 + k, j0 + 1);
    }
    top /= sum; bot /= sum;
    float amp = top + wy * (bot - top);
    int idx = gy * (nRec + nObs) + r;
    amp *= s.rec_w > 0.0 ? s.rec_w : 1.0;   // mean over the row's steps
    sismo[idx] = s.rec_valid > 1.5 ? amp : sismo[idx] + amp;
}
)GLSL";

// Wavefield colouring straight into the display texture (no CPU readback)
inline const char* kPixels = R"GLSL(
layout(local_size_x = TILE_X, local_size_y = TILE_Y) in;
layout(rgba8, binding = 0) writeonly uniform image2D waveImg;
void main() {
    int i = int(gl_GlobalInvocationID.x) + max(0, boxX0);
    int j = int(gl_GlobalInvocationID.y) + max(0, boxY0);
    if (i >= W || j >= H || i > boxX1 || j > boxY1) return;
    if (freeSurf != 0 && j < sjSurf) { imageStore(waveImg, ivec2(i, j), vec4(0.0)); return; }   // air above a free surface
    float v = P[j * W + i] * gain;
    float inten = abs(v);
    if (inten < 0.001) { imageStore(waveImg, ivec2(i, j), vec4(0.0)); return; }
    float a = floor(clamp(inten * 700.0, 0.0, 255.0)) / 255.0;
    float c = v > 0.0 ? 1.0 : 0.0;
    imageStore(waveImg, ivec2(i, j), vec4(c, c, c, a));
}
)GLSL";

} // namespace shaders
