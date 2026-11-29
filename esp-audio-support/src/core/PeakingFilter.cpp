#include "PeakingFilter.h"

#include <cmath>

#include "Mix.h"

bool PeakingFilter::set(float frequency_hz, float gain_db, float q) {
    if (gain_db == 0.0f) {
        _active = false;
        _frequency_hz = 0.0f;
        _gain_db = 0.0f;
        _q = 0.0f;
        reset();
        return true;
    }

    // Refused: the filter stays as it was, on or off.
    const auto nyquist = static_cast<float>(_sample_rate_hz) / 2.0f;
    if (!std::isfinite(gain_db) || !(frequency_hz > 0.0f) || !(frequency_hz < nyquist) || !(q > 0.0f) ||
        !std::isfinite(q)) {
        return false;
    }

    const auto a = std::pow(10.0f, gain_db / 40.0f);
    const auto w0 = 2.0f * static_cast<float>(M_PI) * frequency_hz / static_cast<float>(_sample_rate_hz);
    const auto alpha = std::sin(w0) / (2.0f * q);
    const auto cos_w0 = std::cos(w0);
    const auto a0 = 1.0f + alpha / a;

    _b0 = (1.0f + alpha * a) / a0;
    _b1 = -2.0f * cos_w0 / a0;
    _b2 = (1.0f - alpha * a) / a0;
    _a1 = -2.0f * cos_w0 / a0;
    _a2 = (1.0f - alpha / a) / a0;

    // Turned on now: start from rest.
    if (!_active) {
        reset();
    }
    _active = true;
    _frequency_hz = frequency_hz;
    _gain_db = gain_db;
    _q = q;
    return true;
}

void PeakingFilter::process(int16_t* samples, size_t count) {
    if (!_active) {
        return;
    }

    for (size_t i = 0; i < count; i++) {
        const auto x = static_cast<float>(samples[i]);
        const auto y = _b0 * x + _z1;
        _z1 = _b1 * x - _a1 * y + _z2;
        _z2 = _b2 * x - _a2 * y;
        samples[i] = saturate_sample(static_cast<int32_t>(std::lrint(y)));
    }
}

void PeakingFilter::reset() {
    _z1 = 0.0f;
    _z2 = 0.0f;
}
