#pragma once

#include <cstddef>
#include <cstdint>

// A peaking EQ: one biquad (the RBJ Audio EQ Cookbook's "peakingEQ") that lifts or cuts a band around
// a centre frequency by a gain in dB, and leaves the rest of the spectrum near 0 dB. Q sets the width:
// at f0 / (2 Q) either side of the centre the gain is half of it, in dB.
//
// Its use is a notch on a speaker's resonance: a cut of 10 to 20 dB at the frequency where a case
// rattles, so the drive there stays under the rattle's onset (Intercom's audio plan, W11).
//
// A gain of 0 dB bypasses it: the samples pass untouched. A change of the settings keeps the filter's
// state, so it does not click.
class PeakingFilter {
    uint32_t _sample_rate_hz;
    float _frequency_hz{};
    float _gain_db{};
    float _q{};
    bool _active{};
    // The coefficients, normalised by a0, and the transposed direct form II state.
    float _b0{1.0f};
    float _b1{};
    float _b2{};
    float _a1{};
    float _a2{};
    float _z1{};
    float _z2{};

public:
    explicit PeakingFilter(uint32_t sample_rate_hz) : _sample_rate_hz(sample_rate_hz) {}

    // A gain of 0 dB turns it off, whatever the frequency and Q. Otherwise a frequency that is not
    // between 0 and half the sample rate, a Q that is not positive or a value that is not finite is
    // refused, and leaves the filter as it was, on or off. Answers whether it took the setting;
    // active() tells whether it is on.
    bool set(float frequency_hz, float gain_db, float q);

    bool active() const { return _active; }
    float frequency_hz() const { return _frequency_hz; }
    float gain_db() const { return _gain_db; }
    float q() const { return _q; }

    // Filters the block in place, rounding to the nearest sample and saturating.
    void process(int16_t* samples, size_t count);

    // Clears the state, for samples that do not follow on from the last.
    void reset();
};
