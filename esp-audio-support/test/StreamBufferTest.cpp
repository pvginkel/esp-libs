// StreamBuffer: the packets of several sources in, one mixed stream out.

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <utility>
#include <vector>

#include "StreamBuffer.h"

namespace {

constexpr uint32_t SAMPLE_RATE_HZ = 48000;
// IntercomServer's payload: 1468 bytes.
constexpr size_t PACKET = 734;
// The default lead, 200 ms, and the default grace, 500 ms.
constexpr size_t LEAD = 9600;
constexpr size_t GRACE = 24000;
constexpr SourceId SERVER = 1;
constexpr SourceId OTHER = 2;
// The ramp at an edge of a silence: 4 ms.
constexpr size_t RAMP = 192;

// `sample` scaled by gain `index` of a ramp in of `length`: a raised cosine of `full` samples, each
// gain at the middle of its sample, in Q15. A shorter ramp takes the gain at the same fraction of
// the way.
int16_t ramped(int16_t sample, size_t index, size_t length, size_t full = RAMP) {
    const auto point = length == full ? index : (2 * index + 1) * full / (2 * length);
    const auto phase = std::numbers::pi * (static_cast<double>(point) + 0.5) / static_cast<double>(full);
    const auto gain = std::lround(16384.0 * (1.0 - std::cos(phase)));
    return static_cast<int16_t>((sample * gain + 16384) >> 15);
}

std::vector<uint8_t> make_packet(uint32_t counter, const std::vector<int16_t>& samples) {
    std::vector<uint8_t> packet{
        static_cast<uint8_t>(counter >> 24),
        static_cast<uint8_t>(counter >> 16),
        static_cast<uint8_t>(counter >> 8),
        static_cast<uint8_t>(counter),
    };
    for (const auto sample : samples) {
        const auto bits = static_cast<uint16_t>(sample);
        packet.push_back(static_cast<uint8_t>(bits));
        packet.push_back(static_cast<uint8_t>(bits >> 8));
    }
    return packet;
}

// The audio a test expects, a run of one value at a time.
struct Audio {
    std::vector<int16_t> samples;

    Audio& add(size_t count, int16_t value) {
        samples.insert(samples.end(), count, value);
        return *this;
    }
    Audio& silence(size_t count) { return add(count, 0); }

    // `count` samples of one value, ramping in from silence or out to it.
    Audio& ramp_in(int16_t value, size_t count = RAMP, size_t full = RAMP) {
        for (size_t i = 0; i < count; i++) {
            samples.push_back(ramped(value, i, count, full));
        }
        return *this;
    }
    Audio& ramp_out(int16_t value, size_t count = RAMP, size_t full = RAMP) {
        for (size_t i = 0; i < count; i++) {
            samples.push_back(ramped(value, count - 1 - i, count, full));
        }
        return *this;
    }

    // A packet of one value between two silences.
    Audio& alone(int16_t value, size_t count = PACKET) {
        return ramp_in(value).add(count - 2 * RAMP, value).ramp_out(value);
    }
};

// Two sources' audio, mixed as the buffer mixes them.
std::vector<int16_t> mix(const Audio& a, const Audio& b) {
    std::vector<int16_t> result(std::max(a.samples.size(), b.samples.size()), 0);
    for (size_t i = 0; i < result.size(); i++) {
        const auto sum = int32_t{i < a.samples.size() ? a.samples[i] : int16_t{0}} +
                         int32_t{i < b.samples.size() ? b.samples[i] : int16_t{0}};
        result[i] = static_cast<int16_t>(std::clamp<int32_t>(sum, INT16_MIN, INT16_MAX));
    }
    return result;
}

// A buffer on the default config, which is 48 kHz, 1 s deep, with a 200 ms lead and a 500 ms
// grace.
struct Buffer {
    StreamBufferConfig config;
    std::vector<int16_t> ring;
    StreamBuffer buffer;

    explicit Buffer(StreamBufferConfig config = {})
        : config(config), ring(StreamBuffer::ring_samples(config)), buffer(config, ring.data()) {}

    // A packet of `count` samples of one value.
    PushResult push(uint32_t counter, int16_t value, size_t count = PACKET, SourceId source = SERVER) {
        const auto packet = make_packet(counter, std::vector<int16_t>(count, value));
        return buffer.push(source, packet.data(), packet.size());
    }

    std::vector<int16_t> read(size_t count) {
        std::vector<int16_t> out(count, 12345);
        buffer.read(out.data(), count);
        return out;
    }

    const StreamBufferStats& stats() const { return buffer.stats(); }
};

// The packet value for a counter, so each packet can be told apart.
int16_t value_of(uint32_t counter) { return static_cast<int16_t>(100 + counter); }

}  // namespace

TEST(StreamBuffer, SizesTheRingFromTheDepth) {
    EXPECT_EQ(StreamBuffer::ring_samples({}), 48000u);
    EXPECT_EQ(StreamBuffer::ring_samples({.sample_rate_hz = 16000, .depth_ms = 500}), 8000u);
}

TEST(StreamBuffer, PlaysPacketsInOrderTheLeadAhead) {
    Buffer b;

    EXPECT_EQ(b.push(0, value_of(0)), PushResult::NewStream);
    for (uint32_t counter = 1; counter < 5; counter++) {
        EXPECT_EQ(b.push(counter, value_of(counter)), PushResult::Placed);
    }

    EXPECT_TRUE(b.buffer.playing());
    EXPECT_EQ(b.buffer.buffered_samples(), LEAD + 5 * PACKET);

    // The stream steps up from silence and back down to it, so it ramps in and out.
    Audio expected;
    expected.silence(LEAD).ramp_in(value_of(0)).add(PACKET - RAMP, value_of(0));
    for (uint32_t counter = 1; counter < 4; counter++) {
        expected.add(PACKET, value_of(counter));
    }
    expected.add(PACKET - RAMP, value_of(4)).ramp_out(value_of(4)).silence(100);

    EXPECT_EQ(b.read(expected.samples.size()), expected.samples);

    EXPECT_EQ(b.stats().packets, 5u);
    EXPECT_EQ(b.stats().new_streams, 1u);
    EXPECT_EQ(b.stats().gaps_filled, 0u);
    EXPECT_EQ(b.stats().reordered, 0u);
    EXPECT_EQ(b.stats().late_or_duplicate, 0u);
    EXPECT_EQ(b.stats().underruns, 0u);
    EXPECT_EQ(b.stats().overflows, 0u);
}

TEST(StreamBuffer, AGapPlaysAsSilenceOfItsLength) {
    Buffer b;

    b.push(0, value_of(0));
    b.push(1, value_of(1));
    EXPECT_EQ(b.push(3, value_of(3)), PushResult::Placed);
    EXPECT_EQ(b.push(7, value_of(7)), PushResult::Placed);

    // Nothing is filled until its place is read.
    EXPECT_EQ(b.stats().gaps_filled, 0u);

    // The audio ramps out before each gap and in after it.
    const auto expected = Audio()
                              .silence(LEAD)
                              .ramp_in(value_of(0))
                              .add(PACKET - RAMP, value_of(0))
                              .add(PACKET - RAMP, value_of(1))
                              .ramp_out(value_of(1))
                              .silence(PACKET)
                              .alone(value_of(3))
                              .silence(3 * PACKET)
                              .alone(value_of(7))
                              .samples;

    EXPECT_EQ(b.read(expected.size()), expected);

    EXPECT_EQ(b.stats().packets, 4u);
    EXPECT_EQ(b.stats().gaps_filled, 4u);
    EXPECT_EQ(b.stats().late_or_duplicate, 0u);
}

TEST(StreamBuffer, CountsAGapFilledAsItsPlaceIsRead) {
    Buffer b;

    b.push(0, value_of(0));
    b.push(4, value_of(4));

    b.read(LEAD + PACKET);
    EXPECT_EQ(b.stats().gaps_filled, 0u);

    // Into the first missing packet's place, and then the second's.
    b.read(1);
    EXPECT_EQ(b.stats().gaps_filled, 1u);
    b.read(PACKET);
    EXPECT_EQ(b.stats().gaps_filled, 2u);
    b.read(2 * PACKET);
    EXPECT_EQ(b.stats().gaps_filled, 3u);
}

TEST(StreamBuffer, PlacesPacketsReorderedWithinTheDepth) {
    Buffer b;

    for (const uint32_t counter : {0u, 2u, 1u, 5u, 4u, 3u, 6u}) {
        b.push(counter, value_of(counter));
    }

    // Only the stream's start and end ramp: each gap filled before its place was read.
    Audio expected;
    expected.silence(LEAD).ramp_in(value_of(0)).add(PACKET - RAMP, value_of(0));
    for (uint32_t counter = 1; counter < 6; counter++) {
        expected.add(PACKET, value_of(counter));
    }
    expected.add(PACKET - RAMP, value_of(6)).ramp_out(value_of(6));

    EXPECT_EQ(b.read(expected.samples.size()), expected.samples);

    EXPECT_EQ(b.stats().packets, 7u);
    EXPECT_EQ(b.stats().reordered, 3u);
    EXPECT_EQ(b.stats().gaps_filled, 0u);
    EXPECT_EQ(b.stats().late_or_duplicate, 0u);
    EXPECT_EQ(b.stats().new_streams, 1u);
}

TEST(StreamBuffer, DropsADuplicate) {
    Buffer b;

    b.push(0, value_of(0));
    b.push(1, value_of(1));
    EXPECT_EQ(b.push(1, value_of(1)), PushResult::LateOrDuplicate);
    b.push(3, value_of(3));
    EXPECT_EQ(b.push(2, value_of(2)), PushResult::Reordered);
    EXPECT_EQ(b.push(2, value_of(2)), PushResult::LateOrDuplicate);
    EXPECT_EQ(b.push(3, value_of(3)), PushResult::LateOrDuplicate);

    // Each plays once, not mixed onto itself.
    Audio expected;
    expected.silence(LEAD)
        .ramp_in(value_of(0))
        .add(PACKET - RAMP, value_of(0))
        .add(PACKET, value_of(1))
        .add(PACKET, value_of(2))
        .add(PACKET - RAMP, value_of(3))
        .ramp_out(value_of(3));

    EXPECT_EQ(b.read(expected.samples.size()), expected.samples);

    EXPECT_EQ(b.stats().packets, 7u);
    EXPECT_EQ(b.stats().late_or_duplicate, 3u);
    EXPECT_EQ(b.stats().reordered, 1u);
    EXPECT_EQ(b.stats().gaps_filled, 0u);
}

TEST(StreamBuffer, DropsAPacketWhosePlaceHasPlayed) {
    Buffer b;

    b.push(0, value_of(0));
    b.push(2, value_of(2));

    // One sample into packet 1's place: packet 0 ramped out before it.
    const auto before =
        Audio().silence(LEAD).ramp_in(value_of(0)).add(PACKET - 2 * RAMP, value_of(0)).ramp_out(value_of(0)).silence(1);
    EXPECT_EQ(b.read(LEAD + PACKET + 1), before.samples);

    EXPECT_EQ(b.push(1, value_of(1)), PushResult::LateOrDuplicate);

    // The late packet changes nothing: packet 2 ramps in after the silence.
    const auto expected = Audio().silence(PACKET - 1).alone(value_of(2)).samples;
    EXPECT_EQ(b.read(expected.size()), expected);

    EXPECT_EQ(b.stats().late_or_duplicate, 1u);
    EXPECT_EQ(b.stats().gaps_filled, 1u);
}

TEST(StreamBuffer, AForwardJumpBiggerThanTheDepthStartsANewStream) {
    Buffer b;

    b.push(0, value_of(0));
    b.push(1, value_of(1));
    b.read(LEAD + PACKET);

    // 66 missing packets of 734 samples are more than the depth's 48000.
    EXPECT_EQ(b.push(2 + 66, value_of(68)), PushResult::NewStream);
    EXPECT_EQ(b.push(2 + 67, value_of(69)), PushResult::Placed);

    // The old stream ends, so it ramps out, and the new one ramps in.
    const auto expected = Audio()
                              .add(PACKET - RAMP, value_of(1))
                              .ramp_out(value_of(1))
                              .silence(LEAD - PACKET)
                              .ramp_in(value_of(68))
                              .add(PACKET - RAMP, value_of(68))
                              .add(PACKET - RAMP, value_of(69))
                              .ramp_out(value_of(69))
                              .samples;
    EXPECT_EQ(b.read(expected.size()), expected);

    EXPECT_EQ(b.stats().new_streams, 2u);
    EXPECT_EQ(b.stats().gaps_filled, 0u);
    EXPECT_EQ(b.stats().underruns, 0u);
}

TEST(StreamBuffer, AForwardJumpWithinTheDepthIsAGap) {
    Buffer b;

    b.push(0, value_of(0));

    // 50 missing packets of 734 samples fit the depth's 48000, after the lead.
    EXPECT_EQ(b.push(1 + 50, value_of(51)), PushResult::Placed);

    const auto expected = Audio().silence(LEAD).alone(value_of(0)).silence(50 * PACKET).alone(value_of(51));
    EXPECT_EQ(b.read(expected.samples.size()), expected.samples);

    EXPECT_EQ(b.stats().new_streams, 1u);
    EXPECT_EQ(b.stats().gaps_filled, 50u);
}

TEST(StreamBuffer, ABackwardJumpBiggerThanTheDepthStartsANewStream) {
    Buffer b;

    // IntercomServer restarts, and its counter with it.
    b.push(5000, value_of(1));
    b.push(5001, value_of(2));
    b.read(LEAD + PACKET);

    EXPECT_EQ(b.push(0, value_of(10)), PushResult::NewStream);
    EXPECT_EQ(b.push(1, value_of(11)), PushResult::Placed);

    const auto expected = Audio()
                              .add(PACKET - RAMP, value_of(2))
                              .ramp_out(value_of(2))
                              .silence(LEAD - PACKET)
                              .ramp_in(value_of(10))
                              .add(PACKET - RAMP, value_of(10))
                              .add(PACKET - RAMP, value_of(11))
                              .ramp_out(value_of(11))
                              .samples;
    EXPECT_EQ(b.read(expected.size()), expected);

    EXPECT_EQ(b.stats().new_streams, 2u);
    EXPECT_EQ(b.stats().late_or_duplicate, 0u);
}

TEST(StreamBuffer, ABackwardStepWithinTheDepthIsLate) {
    Buffer b;

    for (uint32_t counter = 100; counter < 105; counter++) {
        b.push(counter, value_of(counter));
    }

    // 55 packets back is 40370 samples, within the depth.
    EXPECT_EQ(b.push(50, value_of(50)), PushResult::LateOrDuplicate);

    EXPECT_EQ(b.stats().new_streams, 1u);
    EXPECT_EQ(b.stats().late_or_duplicate, 1u);
}

TEST(StreamBuffer, TheStreamEndsWhenItRunsDry) {
    Buffer b;

    b.push(0, value_of(0));
    b.push(1, value_of(1));
    b.push(2, value_of(2));

    // Its end ramps out: the reader cannot tell it from a gap.
    const auto played = Audio()
                            .silence(LEAD)
                            .ramp_in(value_of(0))
                            .add(PACKET - RAMP, value_of(0))
                            .add(PACKET, value_of(1))
                            .add(PACKET - RAMP, value_of(2))
                            .ramp_out(value_of(2));
    EXPECT_EQ(b.read(LEAD + 3 * PACKET), played.samples);
    EXPECT_EQ(b.buffer.buffered_samples(), 0u);

    // Dry, it waits out the grace in silence.
    EXPECT_TRUE(b.buffer.playing());
    EXPECT_EQ(b.read(GRACE - 1), std::vector<int16_t>(GRACE - 1, 0));
    EXPECT_TRUE(b.buffer.playing());

    b.read(1);
    EXPECT_FALSE(b.buffer.playing());

    // Its next packet, even with the next counter, starts a new stream.
    EXPECT_EQ(b.push(3, value_of(3)), PushResult::NewStream);

    const auto expected = Audio().silence(LEAD).alone(value_of(3)).samples;
    EXPECT_EQ(b.read(expected.size()), expected);

    EXPECT_EQ(b.stats().new_streams, 2u);
    EXPECT_EQ(b.stats().underruns, 0u);
}

TEST(StreamBuffer, APacketWithinTheGraceResumesTheStreamAsAnUnderrun) {
    Buffer b;

    b.push(0, value_of(0));
    b.push(1, value_of(1));

    // The stream runs dry: its end ramps out.
    const auto played = Audio()
                            .silence(LEAD)
                            .ramp_in(value_of(0))
                            .add(PACKET - RAMP, value_of(0))
                            .add(PACKET - RAMP, value_of(1))
                            .ramp_out(value_of(1))
                            .silence(1000);
    EXPECT_EQ(b.read(LEAD + 2 * PACKET + 1000), played.samples);

    // Packet 2 was lost in the stall as well.
    EXPECT_EQ(b.push(3, value_of(3)), PushResult::Resumed);
    EXPECT_EQ(b.push(4, value_of(4)), PushResult::Placed);
    EXPECT_EQ(b.push(2, value_of(2)), PushResult::LateOrDuplicate);

    // It resumes from silence, so it ramps in.
    const auto expected = Audio()
                              .silence(LEAD)
                              .ramp_in(value_of(3))
                              .add(PACKET - RAMP, value_of(3))
                              .add(PACKET - RAMP, value_of(4))
                              .ramp_out(value_of(4))
                              .samples;
    EXPECT_EQ(b.read(expected.size()), expected);

    EXPECT_EQ(b.stats().underruns, 1u);
    EXPECT_EQ(b.stats().new_streams, 1u);
    EXPECT_EQ(b.stats().late_or_duplicate, 1u);
}

TEST(StreamBuffer, TwoSourcesMixWithSaturation) {
    Buffer b;

    // Each has its own counter.
    EXPECT_EQ(b.push(0, 20000, PACKET, SERVER), PushResult::NewStream);
    EXPECT_EQ(b.push(700, 20000, PACKET, OTHER), PushResult::NewStream);
    EXPECT_EQ(b.push(1, -20000, PACKET, SERVER), PushResult::Placed);
    EXPECT_EQ(b.push(701, -20000, PACKET, OTHER), PushResult::Placed);
    EXPECT_EQ(b.push(2, 1000, PACKET, SERVER), PushResult::Placed);
    EXPECT_EQ(b.push(702, 2000, PACKET, OTHER), PushResult::Placed);
    EXPECT_EQ(b.push(3, -3000, PACKET, SERVER), PushResult::Placed);

    // Each ramps in and out on its own, and then they mix.
    const auto server = Audio()
                            .silence(LEAD)
                            .ramp_in(20000)
                            .add(PACKET - RAMP, 20000)
                            .add(PACKET, -20000)
                            .add(PACKET, 1000)
                            .add(PACKET - RAMP, -3000)
                            .ramp_out(-3000);
    const auto other = Audio()
                           .silence(LEAD)
                           .ramp_in(20000)
                           .add(PACKET - RAMP, 20000)
                           .add(PACKET, -20000)
                           .add(PACKET - RAMP, 2000)
                           .ramp_out(2000);
    const auto expected = mix(server, other);

    const auto played = b.read(expected.size());
    EXPECT_EQ(played, expected);
    EXPECT_EQ(played[LEAD + RAMP], INT16_MAX);
    EXPECT_EQ(played[LEAD + PACKET], INT16_MIN);
    EXPECT_EQ(played[LEAD + 2 * PACKET], 3000);

    EXPECT_EQ(b.stats().packets, 7u);
    EXPECT_EQ(b.stats().new_streams, 2u);
}

TEST(StreamBuffer, PlaysPacketsOfAnyLengthBackToBack) {
    Buffer b;

    // A 20 ms chunk at 48 kHz, 1920 bytes, goes out as 1468 bytes and then 452.
    b.push(0, 1, 734);
    b.push(1, 2, 226);
    b.push(2, 3, 734);
    b.push(3, 4, 226);

    const auto expected = Audio().silence(LEAD).add(734, 1).add(226, 2).add(734, 3).add(226, 4).silence(10).samples;
    EXPECT_EQ(b.read(expected.size()), expected);
}

TEST(StreamBuffer, TakesAMissingPacketToBeTheMeanPacket) {
    Buffer b;

    b.push(0, 1, 734);
    b.push(1, 2, 226);
    b.push(3, 4, 226);

    const auto expected = Audio().silence(LEAD).add(734, 1).add(226, 2).silence(480).add(226, 4).samples;
    EXPECT_EQ(b.read(expected.size()), expected);

    EXPECT_EQ(b.stats().gaps_filled, 1u);
}

TEST(StreamBuffer, ACounterThatWrapsGoesOn) {
    Buffer b;

    b.push(0xFFFFFFFE, 1);
    EXPECT_EQ(b.push(0xFFFFFFFF, 2), PushResult::Placed);
    EXPECT_EQ(b.push(0, 3), PushResult::Placed);
    EXPECT_EQ(b.push(1, 4), PushResult::Placed);

    const auto expected = Audio().silence(LEAD).add(PACKET, 1).add(PACKET, 2).add(PACKET, 3).add(PACKET, 4).samples;
    EXPECT_EQ(b.read(expected.size()), expected);

    EXPECT_EQ(b.stats().new_streams, 1u);
}

TEST(StreamBuffer, DropsAPacketPastTheRingsEnd) {
    Buffer b;

    // 52 packets fit between the lead and the depth's end.
    for (uint32_t counter = 0; counter < 52; counter++) {
        ASSERT_NE(b.push(counter, 1), PushResult::Overflow) << counter;
    }
    EXPECT_EQ(b.push(52, 1), PushResult::Overflow);
    EXPECT_EQ(b.buffer.buffered_samples(), LEAD + 52 * PACKET);

    // Once a packet's length has played, it fits.
    b.read(PACKET);
    EXPECT_EQ(b.push(52, 1), PushResult::Placed);

    EXPECT_EQ(b.stats().packets, 54u);
    EXPECT_EQ(b.stats().overflows, 1u);
}

TEST(StreamBuffer, DropsASourceTooMany) {
    Buffer b;

    for (SourceId source = 0; source < StreamBuffer::MAX_SOURCES; source++) {
        EXPECT_EQ(b.push(0, 1, PACKET, source), PushResult::NewStream);
    }
    EXPECT_EQ(b.push(0, 1, PACKET, StreamBuffer::MAX_SOURCES), PushResult::Overflow);

    EXPECT_EQ(b.stats().new_streams, StreamBuffer::MAX_SOURCES);
    EXPECT_EQ(b.stats().overflows, 1u);
}

TEST(StreamBuffer, DropsAPacketWithNoWholeSample) {
    Buffer b;

    const uint8_t packet[] = {0, 0, 0, 1, 0x10, 0x20, 0x30};

    EXPECT_EQ(b.buffer.push(SERVER, packet, 3), PushResult::Invalid);
    EXPECT_EQ(b.buffer.push(SERVER, packet, 4), PushResult::Invalid);
    EXPECT_EQ(b.buffer.push(SERVER, packet, 5), PushResult::Invalid);
    EXPECT_EQ(b.buffer.push(SERVER, packet, 7), PushResult::Invalid);

    EXPECT_FALSE(b.buffer.playing());
    EXPECT_EQ(b.stats().invalid, 4u);
    EXPECT_EQ(b.stats().packets, 0u);
}

TEST(StreamBuffer, ReadsLittleEndianSamples) {
    Buffer b;

    // Between zeros, so it does not ramp.
    const auto packet = make_packet(0, {0, 0x1234, -2, INT16_MIN, 0});
    b.buffer.push(SERVER, packet.data(), packet.size());

    b.read(LEAD);
    EXPECT_EQ(b.read(5), (std::vector<int16_t>{0, 0x1234, -2, INT16_MIN, 0}));
}

TEST(StreamBuffer, ResetEndsEveryStream) {
    Buffer b;

    b.push(0, 1);
    b.push(1, 2);
    b.buffer.reset();

    EXPECT_FALSE(b.buffer.playing());
    EXPECT_EQ(b.read(LEAD + 2 * PACKET), std::vector<int16_t>(LEAD + 2 * PACKET, 0));

    EXPECT_EQ(b.push(2, 3), PushResult::NewStream);
    EXPECT_EQ(b.stats().new_streams, 2u);
}

TEST(StreamBuffer, TakesTheSampleRateAndDepthAsParameters) {
    // Intercom's: 16 kHz, a 200 ms lead in a 400 ms ring.
    Buffer b({.sample_rate_hz = 16000, .depth_ms = 400, .lead_ms = 200, .grace_ms = 100});

    EXPECT_EQ(b.buffer.capacity(), 6400u);

    b.push(0, 1, 320);
    b.push(1, 2, 320);

    const auto expected = Audio().silence(3200).add(320, 1).add(320, 2).samples;
    EXPECT_EQ(b.read(expected.size()), expected);

    // A 100 ms grace at 16 kHz.
    b.read(1599);
    EXPECT_TRUE(b.buffer.playing());
    b.read(1);
    EXPECT_FALSE(b.buffer.playing());
}

// The ramps at the edges of a silence.

namespace {

// IntercomServer's 20 ms at 48 kHz, and the output's block at 48 kHz.
constexpr size_t PACKET_20MS = 960;
constexpr size_t BLOCK = 240;

// A held chord from phase 0 for `packets - 1` packets, then a packet of silence: it starts and ends
// at zero, as a clip does.
std::vector<int16_t> chord(size_t packets) {
    std::vector<int16_t> signal(packets * PACKET_20MS, 0);
    for (size_t i = 0; i < (packets - 1) * PACKET_20MS; i++) {
        const auto t = static_cast<double>(i) / SAMPLE_RATE_HZ;
        auto value = 0.0;
        for (const auto frequency : {261.63, 329.63, 392.0}) {
            value += 6000.0 * std::sin(2 * std::numbers::pi * frequency * t);
        }
        signal[i] = static_cast<int16_t>(std::lround(value));
    }
    return signal;
}

// Plays `signal` as the output reads it, a block at a time. Each packet is pushed once the read
// position reaches its arrival, `arrivals` in the order they are pushed. What played, from the start.
std::vector<int16_t> play(Buffer& b, const std::vector<int16_t>& signal,
                          const std::vector<std::pair<uint64_t, uint32_t>>& arrivals, size_t samples) {
    std::vector<int16_t> played;
    size_t next = 0;

    for (uint64_t at = 0; at < samples; at += BLOCK) {
        for (; next < arrivals.size() && arrivals[next].first <= at; next++) {
            const auto counter = arrivals[next].second;
            const auto from = signal.begin() + static_cast<std::ptrdiff_t>(counter * PACKET_20MS);
            const auto packet = make_packet(counter, std::vector<int16_t>(from, from + PACKET_20MS));
            EXPECT_NE(b.buffer.push(SERVER, packet.data(), packet.size()), PushResult::LateOrDuplicate) << counter;
        }

        const auto block = b.read(BLOCK);
        played.insert(played.end(), block.begin(), block.end());
    }

    return played;
}

}  // namespace

TEST(StreamBuffer, TheRampIsARaisedCosineOver4Ms) {
    Buffer b;

    EXPECT_EQ(b.buffer.ramp_samples(), RAMP);

    // Packet 1 of a held level is lost.
    b.push(0, 10000, PACKET_20MS);
    b.push(2, 10000, PACKET_20MS);

    const auto played = b.read(LEAD + 3 * PACKET_20MS);
    const auto gap = LEAD + PACKET_20MS;

    for (size_t i = 0; i < RAMP; i++) {
        const auto gain = 0.5 * (1.0 - std::cos(std::numbers::pi * (static_cast<double>(i) + 0.5) / RAMP));

        // In at the stream's start, out before the gap, and in after it.
        EXPECT_NEAR(played[LEAD + i], 10000 * gain, 1) << i;
        EXPECT_NEAR(played[gap - 1 - i], 10000 * gain, 1) << i;
        EXPECT_NEAR(played[gap + PACKET_20MS + i], 10000 * gain, 1) << i;
    }

    // Outside the ramps the level holds, and the gap is silent.
    EXPECT_EQ(played[LEAD + RAMP], 10000);
    EXPECT_EQ(played[gap - RAMP - 1], 10000);
    EXPECT_EQ(played[gap], 0);
    EXPECT_EQ(played[gap + PACKET_20MS - 1], 0);
    EXPECT_EQ(played[gap + PACKET_20MS + RAMP], 10000);
}

TEST(StreamBuffer, TheRampIs4MsUpToItsLimit) {
    EXPECT_EQ(Buffer({.sample_rate_hz = 16000}).buffer.ramp_samples(), 64u);
    EXPECT_EQ(Buffer({.sample_rate_hz = 8000}).buffer.ramp_samples(), 32u);
    EXPECT_EQ(Buffer({.sample_rate_hz = 96000}).buffer.ramp_samples(), StreamBuffer::MAX_RAMP_SAMPLES);
}

TEST(StreamBuffer, RampsAtIntercomsRate) {
    // 20 ms packets at 16 kHz, with packet 1 lost.
    Buffer b({.sample_rate_hz = 16000, .depth_ms = 400, .lead_ms = 200, .grace_ms = 100});

    b.push(0, 8000, 320);
    b.push(2, 8000, 320);

    const auto expected = Audio()
                              .silence(3200)
                              .ramp_in(8000, 64, 64)
                              .add(320 - 2 * 64, 8000)
                              .ramp_out(8000, 64, 64)
                              .silence(320)
                              .ramp_in(8000, 64, 64)
                              .add(320 - 2 * 64, 8000)
                              .ramp_out(8000, 64, 64)
                              .samples;
    EXPECT_EQ(b.read(expected.size()), expected);
}

// What a stream of the chord plays: the lead's silence, the chord, and a block of silence after.
std::vector<int16_t> lead_then(const std::vector<int16_t>& signal) {
    auto expected = Audio().silence(LEAD).samples;
    expected.insert(expected.end(), signal.begin(), signal.end());
    expected.insert(expected.end(), BLOCK, 0);
    return expected;
}

TEST(StreamBuffer, ACleanStreamPlaysExactly) {
    Buffer b;

    // 30 packets of a chord, each pushed 200 ms ahead of its place.
    const auto signal = chord(31);
    std::vector<std::pair<uint64_t, uint32_t>> arrivals;
    for (uint32_t counter = 0; counter < 31; counter++) {
        arrivals.emplace_back(uint64_t{counter} * PACKET_20MS, counter);
    }

    EXPECT_EQ(play(b, signal, arrivals, LEAD + signal.size() + BLOCK), lead_then(signal));

    EXPECT_EQ(b.stats().gaps_filled, 0u);
    EXPECT_EQ(b.stats().reordered, 0u);
}

TEST(StreamBuffer, AReorderedStreamPlaysExactly) {
    Buffer b;

    const auto signal = chord(31);
    const auto on_time = [](uint32_t counter) { return uint64_t{counter} * PACKET_20MS; };

    // Packets 2, 4, 6 and 8 come 10 ms before the ones ahead of them. Packet 20 comes last, in the
    // block before the one that reaches the ramp before its place.
    constexpr uint32_t HELD = 20;
    const auto last_chance = (LEAD + HELD * PACKET_20MS - RAMP) / BLOCK * BLOCK;

    std::vector<std::pair<uint64_t, uint32_t>> arrivals{{0, 0}};
    for (uint32_t counter = 1; counter < 31; counter++) {
        if (counter == HELD) {
            continue;
        }
        if (counter < 9 && counter % 2 == 1) {
            arrivals.emplace_back(on_time(counter), counter + 1);
            arrivals.emplace_back(on_time(counter) + PACKET_20MS / 2, counter);
            counter++;
            continue;
        }
        arrivals.emplace_back(on_time(counter), counter);
    }
    arrivals.emplace_back(last_chance, HELD);
    std::stable_sort(arrivals.begin(), arrivals.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

    EXPECT_EQ(play(b, signal, arrivals, LEAD + signal.size() + BLOCK), lead_then(signal));

    EXPECT_EQ(b.stats().reordered, 5u);
    EXPECT_EQ(b.stats().gaps_filled, 0u);
    EXPECT_EQ(b.stats().late_or_duplicate, 0u);
}

TEST(StreamBuffer, APacketThatComesOnceTheRampBeforeItsPlaceHasBegunRampsIn) {
    // Packet 1 comes just before the reader's block reaches the ramp before its place: it plays as
    // it came.
    {
        Buffer b;

        b.push(0, value_of(0));
        b.push(2, value_of(2));

        auto played = b.read(LEAD + PACKET - RAMP);
        EXPECT_EQ(b.push(1, value_of(1)), PushResult::Reordered);
        const auto rest = b.read(RAMP + 2 * PACKET);
        played.insert(played.end(), rest.begin(), rest.end());

        const auto expected = Audio()
                                  .silence(LEAD)
                                  .ramp_in(value_of(0))
                                  .add(PACKET - RAMP, value_of(0))
                                  .add(PACKET, value_of(1))
                                  .add(PACKET - RAMP, value_of(2))
                                  .ramp_out(value_of(2));
        EXPECT_EQ(played, expected.samples);
    }

    // A sample later, packet 0 has begun to ramp out. Packet 1 is still in time for its place, so it
    // plays, but it ramps in.
    {
        Buffer b;

        b.push(0, value_of(0));
        b.push(2, value_of(2));

        auto played = b.read(LEAD + PACKET - RAMP + 1);
        EXPECT_EQ(b.push(1, value_of(1)), PushResult::Reordered);
        const auto rest = b.read(RAMP - 1 + 2 * PACKET);
        played.insert(played.end(), rest.begin(), rest.end());

        const auto expected = Audio()
                                  .silence(LEAD)
                                  .ramp_in(value_of(0))
                                  .add(PACKET - 2 * RAMP, value_of(0))
                                  .ramp_out(value_of(0))
                                  .ramp_in(value_of(1))
                                  .add(PACKET - RAMP, value_of(1))
                                  .add(PACKET - RAMP, value_of(2))
                                  .ramp_out(value_of(2));
        EXPECT_EQ(played, expected.samples);

        EXPECT_EQ(b.stats().reordered, 1u);
        EXPECT_EQ(b.stats().gaps_filled, 0u);
    }
}

TEST(StreamBuffer, ThePacketAfterAnEndThatRampedOutRampsIn) {
    Buffer b;

    b.push(0, value_of(0));
    b.push(1, value_of(1));

    // The reader reaches the end of packet 1 with nothing after it, so it ramps out.
    auto played = b.read(LEAD + 2 * PACKET - RAMP + 1);

    // Packet 2 comes before the stream runs dry: in order, but after a ramp out.
    EXPECT_EQ(b.push(2, value_of(2)), PushResult::Placed);
    const auto rest = b.read(RAMP - 1 + PACKET);
    played.insert(played.end(), rest.begin(), rest.end());

    const auto expected = Audio()
                              .silence(LEAD)
                              .ramp_in(value_of(0))
                              .add(PACKET - RAMP, value_of(0))
                              .add(PACKET - RAMP, value_of(1))
                              .ramp_out(value_of(1))
                              .alone(value_of(2));
    EXPECT_EQ(played, expected.samples);

    EXPECT_EQ(b.stats().underruns, 0u);
}

TEST(StreamBuffer, AGapThatShowsOnceTheEndHasRampedOutRampsInAfterIt) {
    Buffer b;

    b.push(0, value_of(0));
    b.push(1, value_of(1));

    auto played = b.read(LEAD + 2 * PACKET - RAMP + 1);

    // Packet 3 shows that packet 2 is missing. Packet 4 follows it.
    EXPECT_EQ(b.push(3, value_of(3)), PushResult::Placed);
    EXPECT_EQ(b.push(4, value_of(4)), PushResult::Placed);
    const auto rest = b.read(RAMP - 1 + 3 * PACKET);
    played.insert(played.end(), rest.begin(), rest.end());

    const auto expected = Audio()
                              .silence(LEAD)
                              .ramp_in(value_of(0))
                              .add(PACKET - RAMP, value_of(0))
                              .add(PACKET - RAMP, value_of(1))
                              .ramp_out(value_of(1))
                              .silence(PACKET)
                              .ramp_in(value_of(3))
                              .add(PACKET - RAMP, value_of(3))
                              .add(PACKET - RAMP, value_of(4))
                              .ramp_out(value_of(4));
    EXPECT_EQ(played, expected.samples);

    EXPECT_EQ(b.stats().gaps_filled, 1u);
}

TEST(StreamBuffer, APacketInsideAGapRampsBothWays) {
    Buffer b;

    // Packets 1 to 3 are missing. Packet 2 comes, and then packet 1.
    b.push(0, value_of(0));
    b.push(4, value_of(4));
    EXPECT_EQ(b.push(2, value_of(2)), PushResult::Reordered);
    EXPECT_EQ(b.push(1, value_of(1)), PushResult::Reordered);

    // Packet 3 alone is lost.
    const auto expected = Audio()
                              .silence(LEAD)
                              .ramp_in(value_of(0))
                              .add(PACKET - RAMP, value_of(0))
                              .add(PACKET, value_of(1))
                              .add(PACKET - RAMP, value_of(2))
                              .ramp_out(value_of(2))
                              .silence(PACKET)
                              .alone(value_of(4))
                              .samples;
    EXPECT_EQ(b.read(expected.size()), expected);

    EXPECT_EQ(b.stats().gaps_filled, 1u);
}

TEST(StreamBuffer, APacketAfterPlacesThatPlayedAsSilenceRampsIn) {
    Buffer b;

    b.push(0, value_of(0));
    b.push(4, value_of(4));

    // Into packet 1's place.
    auto played = b.read(LEAD + PACKET + 1);

    // Packet 2 is in time for its place, after a silence.
    EXPECT_EQ(b.push(2, value_of(2)), PushResult::Reordered);
    const auto rest = b.read(4 * PACKET - 1);
    played.insert(played.end(), rest.begin(), rest.end());

    const auto expected =
        Audio().silence(LEAD).alone(value_of(0)).silence(PACKET).alone(value_of(2)).silence(PACKET).alone(value_of(4));
    EXPECT_EQ(played, expected.samples);

    EXPECT_EQ(b.stats().gaps_filled, 2u);
}

TEST(StreamBuffer, AnEdgeNearZeroDoesNotRamp) {
    // 32 is near zero: the stream starts and ends as it is, and so does the audio either side of a
    // gap.
    {
        Buffer b;

        std::vector<int16_t> first(PACKET, 10000);
        first.front() = 32;
        first.back() = -32;
        std::vector<int16_t> second(PACKET, -10000);
        second.front() = -32;
        second.back() = 32;

        const auto p0 = make_packet(0, first);
        const auto p2 = make_packet(2, second);
        b.buffer.push(SERVER, p0.data(), p0.size());
        b.buffer.push(SERVER, p2.data(), p2.size());

        auto expected = Audio().silence(LEAD).samples;
        expected.insert(expected.end(), first.begin(), first.end());
        expected.insert(expected.end(), PACKET, 0);
        expected.insert(expected.end(), second.begin(), second.end());
        EXPECT_EQ(b.read(expected.size()), expected);
    }

    // 33 is not: each edge ramps across its packet's samples as they are.
    {
        Buffer b;

        std::vector<int16_t> first(PACKET, 10000);
        first.front() = 33;
        const auto p0 = make_packet(0, first);
        b.buffer.push(SERVER, p0.data(), p0.size());

        const auto played = b.read(LEAD + PACKET);
        EXPECT_EQ(played[LEAD], ramped(33, 0, RAMP));
        EXPECT_EQ(played[LEAD + 1], ramped(10000, 1, RAMP));
        EXPECT_EQ(played[LEAD + RAMP], 10000);
        EXPECT_EQ(played[LEAD + PACKET - 1], ramped(10000, 0, RAMP));
    }
}

TEST(StreamBuffer, AGapRampsItsOwnSourceAlone) {
    Buffer b;

    // The server loses packet 2. The other source plays through.
    for (const uint32_t counter : {0u, 1u, 3u, 4u}) {
        b.push(counter, 10000, PACKET, SERVER);
    }
    for (uint32_t counter = 0; counter < 5; counter++) {
        b.push(counter, 5000, PACKET, OTHER);
    }

    const auto server = Audio()
                            .silence(LEAD)
                            .ramp_in(10000)
                            .add(2 * PACKET - 2 * RAMP, 10000)
                            .ramp_out(10000)
                            .silence(PACKET)
                            .ramp_in(10000)
                            .add(2 * PACKET - 2 * RAMP, 10000)
                            .ramp_out(10000);
    const auto other = Audio().silence(LEAD).ramp_in(5000).add(5 * PACKET - 2 * RAMP, 5000).ramp_out(5000);

    const auto played = b.read(LEAD + 5 * PACKET);
    EXPECT_EQ(played, mix(server, other));

    // In the gap and either side of it, the other source holds its level.
    EXPECT_EQ(played[LEAD + 2 * PACKET - 1], 5000 + ramped(10000, 0, RAMP));
    EXPECT_EQ(played[LEAD + 2 * PACKET], 5000);
    EXPECT_EQ(played[LEAD + 3 * PACKET - 1], 5000);
}

TEST(StreamBuffer, APacketShorterThanTheRampRampsAcrossItsLength) {
    Buffer b;

    // 100 samples between two gaps keep 50 to ramp in after the first and 50 to ramp out before the
    // second.
    b.push(0, 10000, 400);
    b.push(2, 10000, 100);
    b.push(4, 10000, 400);

    const auto played = b.read(LEAD + 5 * 400);
    // The mean packet is packet 0's 400 samples when packet 2 comes, so its place is 400 after
    // packet 0's end.
    const auto at = LEAD + 2 * 400;

    const auto expected = Audio().ramp_in(10000, 50).ramp_out(10000, 50).samples;
    EXPECT_EQ(std::vector<int16_t>(played.begin() + static_cast<std::ptrdiff_t>(at),
                                   played.begin() + static_cast<std::ptrdiff_t>(at + 100)),
              expected);
    EXPECT_EQ(played[at - 1], 0);
    EXPECT_EQ(played[at + 100], 0);
}

TEST(StreamBuffer, TheOldestGapPastTheLimitRampsAtOnce) {
    Buffer b;

    // Every other packet is lost, one gap more than are kept.
    constexpr size_t SHORT = 400;
    for (uint32_t counter = 0; counter <= 2 * (StreamBuffer::MAX_GAPS + 1); counter += 2) {
        b.push(counter, value_of(counter), SHORT);
    }

    // The first gap can no longer be filled, and has already ramped either side. The second still
    // can, and packets 2 to 4 then play back to back.
    EXPECT_EQ(b.push(1, value_of(1), SHORT), PushResult::LateOrDuplicate);
    EXPECT_EQ(b.push(3, value_of(3), SHORT), PushResult::Reordered);

    Audio expected;
    expected.silence(LEAD).alone(value_of(0), SHORT).silence(SHORT);
    expected.ramp_in(value_of(2))
        .add(SHORT - RAMP, value_of(2))
        .add(SHORT, value_of(3))
        .add(SHORT - RAMP, value_of(4))
        .ramp_out(value_of(4));
    for (uint32_t counter = 6; counter <= 2 * (StreamBuffer::MAX_GAPS + 1); counter += 2) {
        expected.silence(SHORT).alone(value_of(counter), SHORT);
    }
    EXPECT_EQ(b.read(expected.samples.size()), expected.samples);
}
