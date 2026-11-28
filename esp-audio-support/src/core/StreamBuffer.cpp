#include "StreamBuffer.h"

#include <algorithm>
#include <cmath>
#include <numbers>

#include "Mix.h"

namespace {

uint64_t ms_to_samples(uint32_t sample_rate_hz, uint32_t ms) { return uint64_t{sample_rate_hz} * ms / 1000; }

uint32_t read_counter(const uint8_t* packet) {
    return uint32_t{packet[0]} << 24 | uint32_t{packet[1]} << 16 | uint32_t{packet[2]} << 8 | uint32_t{packet[3]};
}

int16_t read_sample(const uint8_t* pcm, size_t index) {
    return static_cast<int16_t>(static_cast<uint16_t>(pcm[index * 2] | pcm[index * 2 + 1] << 8));
}

bool near_zero(int16_t sample) { return sample >= -StreamBuffer::NEAR_ZERO && sample <= StreamBuffer::NEAR_ZERO; }

}  // namespace

template <typename Sample>
void StreamBuffer::mix_into(uint64_t position, size_t count, Sample sample) {
    auto index = static_cast<size_t>(position % _capacity);

    for (size_t i = 0; i < count; i++) {
        mix_sample(_ring[index], sample(i));

        if (++index == _capacity) {
            index = 0;
        }
    }
}

size_t StreamBuffer::ring_samples(const StreamBufferConfig& config) {
    return static_cast<size_t>(std::max<uint64_t>(ms_to_samples(config.sample_rate_hz, config.depth_ms), 1));
}

StreamBuffer::StreamBuffer(const StreamBufferConfig& config, int16_t* ring)
    : _ring(ring),
      _capacity(ring_samples(config)),
      _lead(std::min<uint64_t>(ms_to_samples(config.sample_rate_hz, config.lead_ms), _capacity)),
      _grace(ms_to_samples(config.sample_rate_hz, config.grace_ms)),
      _ramp_samples(
          static_cast<size_t>(std::min<uint64_t>(ms_to_samples(config.sample_rate_hz, RAMP_MS), MAX_RAMP_SAMPLES))),
      _ramp(_ramp_samples) {
    _sources.reserve(MAX_SOURCES);

    // A raised cosine, each gain taken at the middle of its sample, so a ramp in and its ramp out
    // mirror each other.
    for (size_t i = 0; i < _ramp_samples; i++) {
        const auto phase = std::numbers::pi * (static_cast<double>(i) + 0.5) / static_cast<double>(_ramp_samples);
        _ramp[i] = static_cast<uint16_t>(std::min(std::lround(16384.0 * (1.0 - std::cos(phase))), 32767L));
    }

    std::fill(_ring, _ring + _capacity, int16_t{0});
}

PushResult StreamBuffer::push(SourceId id, const uint8_t* packet, size_t length) {
    if (length < HEADER_BYTES + 2 || (length - HEADER_BYTES) % 2 != 0) {
        _stats.invalid++;
        return PushResult::Invalid;
    }

    _stats.packets++;

    const auto counter = read_counter(packet);
    const auto pcm = packet + HEADER_BYTES;
    const auto samples = (length - HEADER_BYTES) / 2;

    auto source = find(id);

    if (!source) {
        if (_sources.size() >= MAX_SOURCES || !fits(_read + _lead, samples)) {
            _stats.overflows++;
            return PushResult::Overflow;
        }

        auto& added = _sources.emplace_back();
        added.id = id;
        start(added, counter, pcm, samples);
        _stats.new_streams++;
        return PushResult::NewStream;
    }

    // How far the counter is ahead of the stream's next, in either direction, and how much audio
    // that jump spans.
    const auto ahead = static_cast<int32_t>(counter - source->next_counter);
    const auto jump = static_cast<uint32_t>(ahead < 0 ? -static_cast<int64_t>(ahead) : ahead);
    const auto jump_samples = uint64_t{jump} * mean_packet(*source);

    // A packet that would not fit the lead ahead leaves the stream as it is.
    const auto restart = [&](PushResult result) {
        if (!fits(_read + _lead, samples)) {
            _stats.overflows++;
            return PushResult::Overflow;
        }

        start(*source, counter, pcm, samples);

        if (result == PushResult::Resumed) {
            _stats.underruns++;
        } else {
            _stats.new_streams++;
        }
        return result;
    };

    if (source->end <= _read) {
        // The stream ran dry and waits out its grace: whatever follows on resumes it.
        if (ahead >= 0) {
            return restart(PushResult::Resumed);
        }
        if (jump_samples > _capacity) {
            return restart(PushResult::NewStream);
        }

        _stats.late_or_duplicate++;
        return PushResult::LateOrDuplicate;
    }

    if (jump_samples > _capacity) {
        return restart(PushResult::NewStream);
    }

    if (ahead < 0) {
        return fill_gap(*source, counter, pcm, samples);
    }

    const auto slot = mean_packet(*source);
    const auto position = source->end + uint64_t{jump} * slot;

    if (!fits(position, samples)) {
        _stats.overflows++;
        return PushResult::Overflow;
    }

    if (jump > 0) {
        // The missing places are a gap, with the stream's last samples before it and the packet's
        // first after it.
        auto& gap = add_gap(*source, Gap{.first = source->next_counter,
                                         .count = jump,
                                         .position = source->end,
                                         .slot = slot,
                                         .cut = source->cut});
        if (source->tail.length > 0) {
            gap.before = std::make_unique<Edge>(source->tail);
        }
        gap.after = std::make_unique<Edge>();

        lay(*source, position, pcm, samples, gap.after.get(), &source->tail, false);
    } else {
        // The packet goes on from the stream's last samples, which go in as they are. When the reader
        // has ramped them out, the packet ramps in.
        settle(source->tail, Ramp::None);

        lay(*source, position, pcm, samples, nullptr, &source->tail, source->cut);
    }

    source->cut = false;
    source->end = position + samples;
    source->next_counter = counter + 1;

    return PushResult::Placed;
}

void StreamBuffer::read(int16_t* out, size_t samples) {
    // The edges the block reaches go in first, ramped where the silence is still there.
    for (auto& source : _sources) {
        settle_until(source, _read + samples);
    }

    // Past the ring's length the ring holds nothing, so a longer read ends in silence.
    for (size_t done = 0; done < samples;) {
        const auto index = static_cast<size_t>((_read + done) % _capacity);
        const auto chunk = std::min(samples - done, _capacity - index);

        std::copy(_ring + index, _ring + index + chunk, out + done);
        std::fill(_ring + index, _ring + index + chunk, int16_t{0});

        done += chunk;
    }

    _read += samples;

    std::erase_if(_sources,
                  [this](const Source& source) { return source.end <= _read && _read - source.end >= _grace; });
}

size_t StreamBuffer::buffered_samples() const {
    uint64_t result = 0;

    for (const auto& source : _sources) {
        if (source.end > _read) {
            result = std::max(result, source.end - _read);
        }
    }

    return static_cast<size_t>(result);
}

void StreamBuffer::reset() {
    _sources.clear();

    std::fill(_ring, _ring + _capacity, int16_t{0});
}

StreamBuffer::Source* StreamBuffer::find(SourceId id) {
    const auto it = std::find_if(_sources.begin(), _sources.end(), [id](const Source& s) { return s.id == id; });

    return it == _sources.end() ? nullptr : &*it;
}

void StreamBuffer::start(Source& source, uint32_t counter, const uint8_t* pcm, size_t samples) {
    // A stream that jumps still has its tail ahead of the read position: it plays out and ramps out,
    // mixed with the new stream.
    end_stream(source);

    source.placed_samples = 0;
    source.placed_packets = 0;

    const auto position = _read + _lead;

    // From silence, so it ramps in.
    lay(source, position, pcm, samples, nullptr, &source.tail, true);
    source.end = position + samples;
    source.next_counter = counter + 1;
}

void StreamBuffer::end_stream(Source& source) {
    // Nothing comes for the stream's gaps any more, so what it holds goes in, ramped.
    for (auto& gap : source.gaps) {
        _stats.gaps_filled += gap.count;

        settle(gap.before, Ramp::Out);
        settle(gap.after, Ramp::In);
    }

    source.gaps.clear();

    settle(source.tail, Ramp::Out);
    source.cut = false;
}

void StreamBuffer::lay(Source& source, uint64_t position, const uint8_t* pcm, size_t samples, Edge* head, Edge* tail,
                       bool ramp_in) {
    // A packet after a silence ramps in now: nothing can come before it any more. Those that may meet
    // a silence keep their first or last samples out of the ring, as an edge. A packet shorter than
    // two ramps that keeps both splits itself between them.
    const auto ramp = ramp_in && !near_zero(read_sample(pcm, 0)) ? std::min(samples, _ramp_samples) : 0;
    const auto both = head && tail;
    const auto held_head = head ? std::min(both ? samples - samples / 2 : samples, _ramp_samples) : 0;
    const auto held_tail = tail ? std::min(both ? samples / 2 : samples, _ramp_samples) : 0;

    const auto sample = [&](size_t index) {
        const auto value = read_sample(pcm, index);
        return index < ramp ? ramped(value, index, ramp) : value;
    };

    if (head) {
        head->position = position;
        head->length = held_head;
        for (size_t i = 0; i < held_head; i++) {
            head->samples[i] = sample(i);
        }
    }

    mix_into(position + held_head, samples - held_head - held_tail, [&](size_t i) { return sample(held_head + i); });

    if (tail) {
        const auto from = samples - held_tail;

        tail->position = position + from;
        tail->length = held_tail;
        for (size_t i = 0; i < held_tail; i++) {
            tail->samples[i] = sample(from + i);
        }
    }

    source.placed_samples += samples;
    source.placed_packets++;
}

StreamBuffer::Gap& StreamBuffer::add_gap(Source& source, Gap&& gap) {
    if (source.gaps.size() >= MAX_GAPS) {
        // The oldest gap plays as silence, but a packet that comes for it is no longer placed.
        auto& oldest = source.gaps.front();

        _stats.gaps_filled += oldest.count;

        settle(oldest.before, Ramp::Out);
        settle(oldest.after, Ramp::In);

        source.gaps.erase(source.gaps.begin());
    }

    return source.gaps.emplace_back(std::move(gap));
}

PushResult StreamBuffer::fill_gap(Source& source, uint32_t counter, const uint8_t* pcm, size_t samples) {
    const auto it = std::find_if(source.gaps.begin(), source.gaps.end(),
                                 [counter](const Gap& gap) { return counter - gap.first < gap.count; });

    if (it == source.gaps.end()) {
        _stats.late_or_duplicate++;
        return PushResult::LateOrDuplicate;
    }

    const auto at = static_cast<size_t>(it - source.gaps.begin());
    const auto index = counter - it->first;
    const auto count = it->count;
    const auto slot = it->slot;
    const auto position = it->position + uint64_t{index} * slot;

    Edge* head = nullptr;
    Edge* tail = nullptr;

    // The gap splits around the place it filled. The places after it stay a gap, with the packet's
    // last samples before them; with none, the audio after the gap goes on from the packet.
    if (index + 1 < count) {
        source.gaps.insert(
            source.gaps.begin() + static_cast<std::ptrdiff_t>(at) + 1,
            Gap{.first = counter + 1, .count = count - index - 1, .position = position + slot, .slot = slot});

        auto& rest = source.gaps[at + 1];
        rest.after = std::move(source.gaps[at].after);
        rest.before = std::make_unique<Edge>();
        tail = rest.before.get();
    } else {
        settle(source.gaps[at].after, Ramp::None);
    }

    // The places before it stay a gap, with the packet's first samples after them. With none, the
    // packet goes on from the audio before the gap, or ramps in when that has ramped out.
    auto& gap = source.gaps[at];
    const auto ramp_in = index == 0 && gap.cut;

    if (index > 0) {
        gap.count = index;
        gap.after = std::make_unique<Edge>();
        head = gap.after.get();
    } else {
        settle(gap.before, Ramp::None);
    }

    // The packet keeps to its place, so a longer one does not run into the next.
    lay(source, position, pcm, std::min<size_t>(samples, slot), head, tail, ramp_in);

    if (index == 0) {
        source.gaps.erase(source.gaps.begin() + static_cast<std::ptrdiff_t>(at));
    }

    _stats.reordered++;
    return PushResult::Reordered;
}

void StreamBuffer::settle_until(Source& source, uint64_t until) {
    // Gaps run in position order, so past the first one that the block leaves open, nothing reaches
    // the block.
    while (!source.gaps.empty()) {
        auto& gap = source.gaps.front();

        // The audio before the gap reaches the block with the gap still there.
        if (gap.before && gap.before->position < until) {
            gap.cut = settle(gap.before, Ramp::Out);
        }

        if (gap.position >= until) {
            break;
        }

        // A gap's place, once its first sample is read, plays as silence.
        const auto passed =
            static_cast<uint32_t>(std::min<uint64_t>(gap.count, (until - gap.position + gap.slot - 1) / gap.slot));

        _stats.gaps_filled += passed;

        gap.first += passed;
        gap.count -= passed;
        gap.position += uint64_t{passed} * gap.slot;
        gap.cut = true;

        if (gap.count > 0) {
            break;
        }

        // The audio after the gap follows a silence.
        settle(gap.after, Ramp::In);
        source.gaps.erase(source.gaps.begin());
    }

    // The stream's end reaches the block with nothing after it.
    if (source.tail.length > 0 && source.tail.position < until) {
        source.cut = settle(source.tail, Ramp::Out);
    }
}

bool StreamBuffer::settle(Edge& edge, Ramp ramp) {
    const auto length = edge.length;
    if (length == 0) {
        return false;
    }

    const auto at_silence = ramp == Ramp::In ? edge.samples[0] : edge.samples[length - 1];
    const auto ramps = ramp != Ramp::None && !near_zero(at_silence);

    mix_into(edge.position, length, [&](size_t i) {
        if (!ramps) {
            return edge.samples[i];
        }
        return ramped(edge.samples[i], ramp == Ramp::In ? i : length - 1 - i, length);
    });

    edge.length = 0;

    return ramps;
}

bool StreamBuffer::settle(std::unique_ptr<Edge>& edge, Ramp ramp) {
    if (!edge) {
        return false;
    }

    const auto ramps = settle(*edge, ramp);
    edge.reset();

    return ramps;
}

int16_t StreamBuffer::ramped(int16_t sample, size_t index, size_t length) const {
    // A shorter ramp takes the gain at the same fraction of the way.
    const auto point = length == _ramp_samples ? index : (2 * index + 1) * _ramp_samples / (2 * length);

    return static_cast<int16_t>((int32_t{sample} * _ramp[point] + (1 << 14)) >> 15);
}

uint32_t StreamBuffer::mean_packet(const Source& source) {
    if (source.placed_packets == 0) {
        return 1;
    }

    return static_cast<uint32_t>((source.placed_samples + source.placed_packets / 2) / source.placed_packets);
}
