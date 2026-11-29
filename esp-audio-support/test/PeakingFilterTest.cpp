// PeakingFilter: a biquad cut or lift around a centre frequency.

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "PeakingFilter.h"

namespace {

constexpr uint32_t SAMPLE_RATE_HZ = 16000;

std::vector<int16_t> sine(float frequency_hz, float amplitude, size_t count) {
    std::vector<int16_t> samples(count);
    for (size_t i = 0; i < count; i++) {
        samples[i] = static_cast<int16_t>(
            std::lrint(amplitude * std::sin(2.0 * M_PI * frequency_hz * static_cast<double>(i) / SAMPLE_RATE_HZ)));
    }
    return samples;
}

double rms(const std::vector<int16_t>& samples, size_t from) {
    double sum = 0;
    for (size_t i = from; i < samples.size(); i++) {
        sum += static_cast<double>(samples[i]) * samples[i];
    }
    return std::sqrt(sum / static_cast<double>(samples.size() - from));
}

// The filter's gain on a sine, in dB, measured after a second for the filter to settle.
double gain_db(PeakingFilter& filter, float frequency_hz) {
    auto samples = sine(frequency_hz, 10000.0f, 2 * SAMPLE_RATE_HZ);
    const auto before = rms(samples, SAMPLE_RATE_HZ);
    filter.reset();
    filter.process(samples.data(), samples.size());
    return 20.0 * std::log10(rms(samples, SAMPLE_RATE_HZ) / before);
}

}  // namespace

TEST(PeakingFilter, CutsTheCentreByTheGain) {
    PeakingFilter filter(SAMPLE_RATE_HZ);
    ASSERT_TRUE(filter.set(223.0f, -15.0f, 4.0f));

    EXPECT_NEAR(gain_db(filter, 223.0f), -15.0, 0.2);
}

TEST(PeakingFilter, HalvesTheGainAtTheBandEdges) {
    PeakingFilter filter(SAMPLE_RATE_HZ);
    ASSERT_TRUE(filter.set(1000.0f, -12.0f, 2.0f));

    // RBJ's peaking EQ: the gain is half of it, in dB, a bandwidth of f0 / Q apart, the two edges
    // geometrically about the centre.
    const auto half = 1000.0 / 2.0 / 2.0;
    const auto upper = half + std::sqrt(half * half + 1000.0 * 1000.0);
    const auto lower = 1000.0 * 1000.0 / upper;
    EXPECT_NEAR(gain_db(filter, static_cast<float>(upper)), -6.0, 0.3);
    EXPECT_NEAR(gain_db(filter, static_cast<float>(lower)), -6.0, 0.3);
}

TEST(PeakingFilter, LeavesFarFrequenciesAlone) {
    PeakingFilter filter(SAMPLE_RATE_HZ);
    ASSERT_TRUE(filter.set(223.0f, -15.0f, 4.0f));

    EXPECT_NEAR(gain_db(filter, 1000.0f), 0.0, 0.2);
    EXPECT_NEAR(gain_db(filter, 3000.0f), 0.0, 0.2);
    EXPECT_GT(gain_db(filter, 400.0f), -1.0);
}

TEST(PeakingFilter, BypassesAtZeroGain) {
    PeakingFilter filter(SAMPLE_RATE_HZ);
    ASSERT_TRUE(filter.set(223.0f, -10.0f, 6.0f));
    EXPECT_TRUE(filter.set(0.0f, 0.0f, 0.0f));
    EXPECT_FALSE(filter.active());
    EXPECT_EQ(filter.gain_db(), 0.0f);

    auto samples = sine(223.0f, 10000.0f, 1000);
    const auto original = samples;
    filter.process(samples.data(), samples.size());
    EXPECT_EQ(samples, original);
}

TEST(PeakingFilter, RefusesFrequenciesOutsideTheBandAndABadQ) {
    PeakingFilter filter(SAMPLE_RATE_HZ);
    EXPECT_FALSE(filter.set(0.0f, -15.0f, 4.0f));
    EXPECT_FALSE(filter.set(8000.0f, -15.0f, 4.0f));
    EXPECT_FALSE(filter.set(223.0f, -15.0f, 0.0f));
    EXPECT_FALSE(filter.set(NAN, -15.0f, 4.0f));
    EXPECT_FALSE(filter.set(223.0f, INFINITY, 4.0f));
    EXPECT_FALSE(filter.active());
}

TEST(PeakingFilter, ARefusalKeepsAnActiveFiltersSetting) {
    PeakingFilter filter(SAMPLE_RATE_HZ);
    ASSERT_TRUE(filter.set(223.0f, -10.0f, 6.0f));

    EXPECT_FALSE(filter.set(223.0f, -12.0f, 0.0f));
    EXPECT_FALSE(filter.set(9000.0f, -12.0f, 6.0f));
    EXPECT_FALSE(filter.set(223.0f, NAN, 6.0f));

    EXPECT_TRUE(filter.active());
    EXPECT_EQ(filter.frequency_hz(), 223.0f);
    EXPECT_EQ(filter.gain_db(), -10.0f);
    EXPECT_EQ(filter.q(), 6.0f);
    EXPECT_NEAR(gain_db(filter, 223.0f), -10.0, 0.2);
}

TEST(PeakingFilter, SaturatesALift) {
    PeakingFilter filter(SAMPLE_RATE_HZ);
    ASSERT_TRUE(filter.set(1000.0f, 12.0f, 1.0f));

    auto samples = sine(1000.0f, 30000.0f, 4000);
    filter.process(samples.data(), samples.size());
    for (auto sample : samples) {
        EXPECT_GE(sample, INT16_MIN);
        EXPECT_LE(sample, INT16_MAX);
    }
    EXPECT_EQ(*std::max_element(samples.begin(), samples.end()), INT16_MAX);
}
