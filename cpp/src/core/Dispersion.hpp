#pragma once
#include "Params.hpp"

// How much the grid and the time step distort a wave (numerical dispersion).
//
// The highest frequency a wavelet of dominant frequency 1 carries: where its amplitude spectrum
// has fallen to 5 % of the peak (2.4 for the Ricker). This, not the dominant frequency, sets
// how fine the grid has to be.
double waveletTopFrequency(Wavelet w);

// Misfit (0..1) between the wave the scheme propagates and the exact one after `dist` metres in
// a medium of velocity v (m/s): rms of what is left of the wave after subtracting the best
// multiple of the exact one, over its own rms. Every frequency of the wavelet travels with the
// phase velocity the discrete equations give it.
// The worse of propagation along a grid axis and along the diagonal. f: dominant frequency
// (Hz), dh: grid spacing (m), dtCoef: SimParams::dt.
double waveDistortion(Wavelet w, double f, double v, double dh, double dtCoef, int order, double dist);
