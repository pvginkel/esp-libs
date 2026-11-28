#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

// The configuration of a StreamBuffer. The streams are 16-bit mono PCM.
struct StreamBufferConfig {
    // The streams' sample rate.
    uint32_t sample_rate_hz = 48000;
    // The ring's length: the most audio the buffer holds ahead of the read position. A stream that
    // keeps ahead of real time sits on top of the lead, so the depth holds the lead, the sender's
    // lead over real time and the jitter. IntercomServer keeps 500 ms ahead, so the default leaves
    // 300 ms over the default lead.
    uint32_t depth_ms = 1000;
    // How far ahead of the read position a stream's first packet lands. At most the depth.
    uint32_t lead_ms = 200;
    // How long a stream that ran dry waits for its next packet before it ends. The player plays
    // silence meanwhile.
    uint32_t grace_ms = 500;
};

// What a StreamBuffer has counted since it was made.
struct StreamBufferStats {
    // Well-formed packets received, whatever became of them.
    uint32_t packets{};
    // Packets that never came, played as silence in their place.
    uint32_t gaps_filled{};
    // Packets that came after a later one, still in time for their place.
    uint32_t reordered{};
    // Packets dropped because their place had been played, or had been filled already.
    uint32_t late_or_duplicate{};
    // Packets dropped because they fell past the ring's end, or came from a source too many.
    uint32_t overflows{};
    // Packets dropped because they held no whole sample after the counter.
    uint32_t invalid{};
    // Streams started: a source's first packet, a jump in its counter, or a packet after its
    // stream ended.
    uint32_t new_streams{};
    // Streams that ran dry and went on within the grace.
    uint32_t underruns{};
};

// What became of a packet.
enum class PushResult {
    // In its stream, where its counter puts it.
    Placed,
    // It started a stream, the lead ahead of the read position.
    NewStream,
    // It went on with a stream that had run dry, the lead ahead of the read position: an underrun.
    Resumed,
    // It filled a gap, in time for its place.
    Reordered,
    LateOrDuplicate,
    Overflow,
    Invalid,
};

// An opaque key for a sender, which the caller picks: its address and port, for one.
using SourceId = uint64_t;

// The jitter buffer: the packets of several sources in, one mixed 16-bit mono stream out.
//
// A packet is a 4-byte big-endian counter, then 16-bit little-endian PCM. Each source has its own
// counter and its own stream:
//
// - A source's first packet starts its stream, the lead ahead of the read position.
// - Each packet lands where its counter puts it. The packet after the last one lands right after
//   it, so packets of any length play back to back. A missing packet is taken to be as long as the
//   stream's mean packet. Its place plays as silence unless it comes before that place is read.
// - A jump in the counter bigger than the depth, either way, starts a new stream instead. A sender
//   that restarts counts from 0 again, and filling that jump would play minutes of silence.
// - A stream runs dry when the read position passes its last sample. Its next packet within the
//   grace resumes it, the lead ahead, and counts an underrun. After the grace, the stream has
//   ended, and the source's next packet starts a new one.
// - Where a stream meets silence, the stream ramps: out before a gap and in after it, out at its
//   end and in at its start, the source alone before the sources mix. A hard cut between a sample
//   and silence is a step, and a step clicks. The ramp is a raised cosine over 4 ms: it starts and
//   ends flat, so it has no corner of its own to click, and a lost 20 ms packet dips for 28 ms.
//   An edge whose sample at the silence is near zero has no step to hide and plays as it is.
// - Until the reader gets there, a gap may still fill and a stream may still go on, so each source
//   keeps the samples at its edges out of the ring: its stream's last ones, and those either side of
//   each gap. When the reader's block reaches an edge with the silence still there, the edge ramps;
//   when a packet fills the gap first, the edges go in as they are. So a packet that comes before
//   the reader's block reaches the ramp before its place, in order or not, plays exactly as it
//   came. One that comes after that, still in time for its place, ramps in, as does a stream that
//   starts or resumes.
// - The sources mix by adding, saturating at the 16-bit limits.
//
// The ring is the caller's, so the caller picks its memory. The class is not thread-safe: the
// receiver and the player run on different tasks, so the caller holds a lock around it.
class StreamBuffer {
public:
    static constexpr size_t HEADER_BYTES = 4;
    // At most this many sources play at once. A packet from one more is an overflow.
    static constexpr size_t MAX_SOURCES = 8;
    // At most this many gaps stay open per source. Past it, the oldest can no longer be filled.
    static constexpr size_t MAX_GAPS = 32;
    // The ramp at an edge of a silence: 4 ms, at most MAX_RAMP_SAMPLES, which is 4 ms at 48 kHz. An
    // edge shorter than that, of a packet shorter than it, ramps across its length.
    static constexpr uint32_t RAMP_MS = 4;
    static constexpr size_t MAX_RAMP_SAMPLES = 192;
    // An edge whose sample at the silence is this close to zero does not ramp: -60 dBFS.
    static constexpr int16_t NEAR_ZERO = 32;

private:
    // Up to a ramp's length of one source's samples where its audio may meet silence, held out of
    // the ring until the reader knows whether it does.
    struct Edge {
        uint64_t position{};
        size_t length{};
        std::array<int16_t, MAX_RAMP_SAMPLES> samples{};
    };

    // A run of missing packets, `count` places of `slot` samples from `position`.
    struct Gap {
        uint32_t first;
        uint32_t count;
        uint64_t position;
        uint32_t slot;
        // The audio before the first place was cut: it ramped out, or a place before it played as
        // silence. The packet that fills the first place ramps in.
        bool cut{};
        // The samples that end before the gap and those that start after it, when it holds any. On
        // the heap, so a gap stays small: the receiver's task has 4 KB of stack.
        std::unique_ptr<Edge> before{};
        std::unique_ptr<Edge> after{};
    };

    enum class Ramp { None, In, Out };

    struct Source {
        SourceId id{};
        // The counter after the last packet placed in order.
        uint32_t next_counter{};
        // The position after the stream's last sample.
        uint64_t end{};
        // What the stream has placed, for its mean packet.
        uint64_t placed_samples{};
        uint32_t placed_packets{};
        // In counter order, which is also position order.
        std::vector<Gap> gaps;
        // The stream's last samples.
        Edge tail;
        // The tail ramped out: the reader reached it with nothing after it. The next packet in order
        // ramps in.
        bool cut{};
    };

    int16_t* _ring;
    size_t _capacity;
    uint64_t _lead;
    uint64_t _grace;
    size_t _ramp_samples;
    // The ramp in, a Q15 gain a sample.
    std::vector<uint16_t> _ramp;
    // Positions count samples from the buffer's start, and never wrap.
    uint64_t _read{};
    std::vector<Source> _sources;
    StreamBufferStats _stats{};

public:
    // The ring's length in samples, for the caller to allocate.
    static size_t ring_samples(const StreamBufferConfig& config);

    // `ring` holds ring_samples(config) samples and outlives the buffer.
    StreamBuffer(const StreamBufferConfig& config, int16_t* ring);

    StreamBuffer(const StreamBuffer&) = delete;
    StreamBuffer& operator=(const StreamBuffer&) = delete;

    PushResult push(SourceId source, const uint8_t* packet, size_t length);

    // The next `samples` samples of the mix, silence where no stream has any, and moves the read
    // position past them.
    void read(int16_t* out, size_t samples);

    // Whether a stream plays or waits out its grace. The player plays while this is true.
    bool playing() const { return !_sources.empty(); }

    // How far the furthest stream reaches ahead of the read position.
    size_t buffered_samples() const;

    size_t capacity() const { return _capacity; }
    size_t ramp_samples() const { return _ramp_samples; }
    uint64_t read_position() const { return _read; }
    const StreamBufferStats& stats() const { return _stats; }

    // Ends every stream and empties the ring. The stats stay.
    void reset();

private:
    Source* find(SourceId id);
    bool fits(uint64_t position, size_t samples) const { return position + samples <= _read + _capacity; }
    void start(Source& source, uint32_t counter, const uint8_t* pcm, size_t samples);
    void end_stream(Source& source);
    void lay(Source& source, uint64_t position, const uint8_t* pcm, size_t samples, Edge* head, Edge* tail,
             bool ramp_in);
    Gap& add_gap(Source& source, Gap&& gap);
    PushResult fill_gap(Source& source, uint32_t counter, const uint8_t* pcm, size_t samples);
    void settle_until(Source& source, uint64_t until);
    bool settle(Edge& edge, Ramp ramp);
    bool settle(std::unique_ptr<Edge>& edge, Ramp ramp);
    int16_t ramped(int16_t sample, size_t index, size_t length) const;
    template <typename Sample>
    void mix_into(uint64_t position, size_t count, Sample sample);
    static uint32_t mean_packet(const Source& source);
};
