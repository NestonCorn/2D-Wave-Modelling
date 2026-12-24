#pragma once
#include <cmath>

// Staggered-grid FD coefficients c_k (k = 1..ORD/2); the GPU kernels hold the same ones
// (Shaders.hpp)
template <int ORD> struct Coef;
template <> struct Coef<2>  { static constexpr float c[1] = {1.0f}; };
template <> struct Coef<4>  { static constexpr float c[2] = {9.0f / 8.0f, -1.0f / 24.0f}; };
template <> struct Coef<6>  { static constexpr float c[3] = {75.0f / 64.0f, -25.0f / 384.0f, 3.0f / 640.0f}; };
template <> struct Coef<8>  { static constexpr float c[4] = {1225.0f / 1024.0f, -245.0f / 3072.0f, 49.0f / 5120.0f, -5.0f / 7168.0f}; };
template <> struct Coef<10> { static constexpr float c[5] = {19845.0f / 16384.0f, -735.0f / 8192.0f, 567.0f / 40960.0f,
                                                             -405.0f / 229376.0f, 35.0f / 294912.0f}; };

inline const float* fdCoefs(int order) {   // order / 2 of them
    switch (order) {
        case 2: return Coef<2>::c;
        case 4: return Coef<4>::c;
        case 6: return Coef<6>::c;
        case 8: return Coef<8>::c;
        default: return Coef<10>::c;
    }
}
// Sum of |c_k| (stability limit: v dt / h * sqrt(2) * sum <= 1)
inline double fdCoefSum(int order) {
    const float* c = fdCoefs(order);
    double s = 0;
    for (int k = 0; k < order / 2; k++) s += std::fabs((double)c[k]);
    return s;
}
