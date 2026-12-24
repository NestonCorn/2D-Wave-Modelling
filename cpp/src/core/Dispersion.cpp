#include "Dispersion.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>
#include "FdCoef.hpp"
#include "Material.hpp"   // kVelocityNorm
#include "Wavelet.hpp"

namespace {

constexpr int kBins = 60;           // spectrum at 0.1 .. 6.0 times the dominant frequency
constexpr double kBinStep = 0.1;

const std::array<double, kBins>& amplitudeSpectrum(Wavelet w) {
    static const auto all = [] {
        std::array<std::array<double, kBins>, 4> t{};
        for (int k = 0; k < 4; k++) {
            const std::vector<double> x = injectedTarget((Wavelet)k, 8 * kPulseRate);
            for (int b = 0; b < kBins; b++) {
                const double om = 2 * M_PI * (b + 1) * kBinStep / kPulseRate;
                double re = 0, im = 0;
                for (size_t i = 0; i < x.size(); i++) { re += x[i] * std::cos(om * i); im += x[i] * std::sin(om * i); }
                t[k][b] = std::hypot(re, im);
            }
        }
        return t;
    }();
    return all[std::clamp((int)w, 0, 3)];
}

// Wavenumber times dh of a plane wave of angular frequency om on the grid, along a grid axis or
// the diagonal; -1 if the grid carries no such wave (too short for it)
double gridWavenumber(double om, double courant, double dtSec, const float* c, int half, bool diagonal) {
    // sin(om dt / 2) / courant = sqrt(Dx^2 + Dz^2), D = sum c_m sin((m - 1/2) k h cos): on the
    // axis one of the two is zero, on the diagonal they are equal
    const double cosine = diagonal ? std::sqrt(0.5) : 1.0;
    const double target = std::sin(0.5 * om * dtSec) / courant * cosine;
    auto D = [&](double kh) {
        double d = 0;
        for (int m = 0; m < half; m++) d += c[m] * std::sin((m + 0.5) * kh * cosine);
        return d;
    };
    double lo = 0, hi = M_PI / cosine;
    if (D(hi) < target) return -1;
    for (int it = 0; it < 24; it++) {
        const double mid = 0.5 * (lo + hi);
        (D(mid) < target ? lo : hi) = mid;
    }
    return 0.5 * (lo + hi);
}

} // namespace

double waveletTopFrequency(Wavelet w) {
    const auto& a = amplitudeSpectrum(w);
    const double lim = 0.05 * *std::max_element(a.begin(), a.end());
    int b = kBins - 1;
    while (b > 0 && a[b] < lim) b--;
    if (b == kBins - 1) return kBins * kBinStep;
    return (b + 1 + (a[b] - lim) / (a[b] - a[b + 1])) * kBinStep;   // between bins b and b + 1
}

double waveDistortion(Wavelet w, double f, double v, double dh, double dtCoef, int order, double dist) {
    const auto& a = amplitudeSpectrum(w);
    const double dtSec = dh / kVelocityNorm * dtCoef, courant = v / kVelocityNorm * dtCoef;
    const float* c = fdCoefs(order);
    const double peak = *std::max_element(a.begin(), a.end());
    double worst = 0;
    for (bool diagonal : {false, true}) {
        double cross = 0, exact = 0, grid = 0;   // <grid, exact>, |exact|^2, |grid|^2
        for (int b = 0; b < kBins; b++) {
            const double om = 2 * M_PI * f * (b + 1) * kBinStep, a2 = a[b] * a[b];
            if (a[b] < 0.01 * peak) continue;
            exact += a2;
            const double kh = om * dtSec < M_PI ? gridWavenumber(om, courant, dtSec, c, order / 2, diagonal) : -1;
            if (kh < 0) continue;
            grid += a2;
            cross += a2 * std::cos((kh / dh - om / v) * dist);
        }
        const double corr = grid > 0 ? std::max(0.0, cross / std::sqrt(exact * grid)) : 0.0;
        worst = std::max(worst, std::sqrt(std::max(0.0, 1.0 - corr * corr)));
    }
    return worst;
}
