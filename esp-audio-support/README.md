# Audio playback support for the ESP32

A stream of 16-bit mono PCM over UDP, buffered against the network's jitter, mixed from several
sources and played on an I2S amplifier such as the MAX98357.

The pure core is in `src/core/`. It includes the C++ standard library only, and `test/` builds it
natively:

- `StreamBuffer`: the jitter buffer. Each packet is a 4-byte big-endian counter, then 16-bit
  little-endian PCM. It places each packet by its counter and plays a lost one as silence, ramped
  at its edges, and it mixes the streams of several sources, each keyed by an opaque `SourceId` the
  caller picks. It counts what it does in `stats()`.
- `Gain`: the volume, from 0 to 1, as a gain in dB. 0 mutes.
- `AutoVolume`: an optional stage that holds the level at or below a target.
- `ToneSource`: bursts of a sine, a local source the player mixes in.
- `PeakingFilter`: a peaking EQ, one biquad, the player's notch on a speaker's resonance.

The ESP-IDF side is in `src/`, with its headers in `src/include/`:

- `I2SOutput`: the I2S channel, TX only, on its own task.
- `UDPReceiver`: a UDP port on its own task, each datagram handed on with its sender, and a `send()`
  from the same port.
- `AudioPlayer`: the stream buffer and a tone, through the notch and the volume, out on an
  `I2SOutput`, with the stream in on a `UDPReceiver` once `listen()` opens it.

ToiletAutomation and Intercom use it. Intercom also sends its microphone from the player's port and
feeds its echo canceller from the output's played-samples tap.

`sdkconfig.defaults` holds two lwIP settings the stream needs. A firmware that uses the component
lists it in its `SDKCONFIG_DEFAULTS`. An existing `sdkconfig` keeps its old values, so delete it once
to take them.

- The UDP receive queue holds 32 datagrams, not 6, so a burst does not overflow it (Intercom's
  finding H5).
- IPv4 reassembly is on. A sender on a path with an MTU under 1500 sends a 1472-byte datagram in
  two fragments, and lwIP drops fragments without it. A KubeCoder pod's MTU is 1430.

## The wire

Each datagram is a 4-byte big-endian counter, then 16-bit little-endian PCM, at most 1472 bytes in
all. The counter goes up by one a packet.

A sender keeps its packets one length. The stream buffer places a lost or late packet where the
stream's mean packet puts it, and cuts a late packet that is longer than that place. With packets of
one length the place is exact. Packets of two lengths, such as 1468 and 452 bytes for each 20 ms at
48 kHz, also tend to arrive out of order: from a KubeCoder pod, most short ones came before the long
one sent ahead of them. Each such long packet then lost a third of itself, and the stream ran dry
every half second. Two packets of 960 bytes play clean.

## `StreamBufferConfig`

| Field | Default | What it is |
|---|---|---|
| `sample_rate_hz` | 48000 | The streams' sample rate. |
| `depth_ms` | 1000 | The ring's length: the most audio the buffer holds ahead of the read position. A counter that jumps by more than this, either way, starts a new stream. |
| `lead_ms` | 200 | How far ahead of the read position a stream's first packet lands. At most the depth. |
| `grace_ms` | 500 | How long a stream that ran dry waits for its next packet. The next packet within it resumes the stream and counts an underrun. After it, the stream has ended. |

A stream that keeps ahead of real time sits on top of the lead, so the depth must hold the lead,
the sender's lead over real time, and the jitter. IntercomServer keeps 500 ms ahead: the defaults
then buffer 700 ms and leave 300 ms spare. At 48 kHz the ring takes 96 KB a second, and at 16 kHz
32 KB.

`StreamBuffer::ring_samples(config)` gives the ring's length in samples. The caller allocates the
ring, so it picks PSRAM or internal RAM, and passes it to the constructor. `StreamBuffer` is not
thread-safe: the caller holds a lock around it.

### The ramps

A hard cut from a sample to silence is a step, and a step clicks: on Intercom's bench, held chords
with 1% of their packets lost crackled, with nothing counted wrong but the gaps. So where a source's
stream meets silence, that source alone ramps, before the sources mix: out before a gap and in after
it, in at a stream's start and on resuming after an underrun, and out at its end. The ramp is a
raised cosine over 4 ms: 192 samples at 48 kHz, and no more above it, and 64 at 16 kHz. It starts
and ends flat, and a lost 20 ms packet dips for 28 ms instead of clicking. An edge whose sample at
the silence is within 32 of zero, -60 dBFS, has no step to hide and does not ramp.

Until the reader gets there, a gap may still fill and a stream may still go on. Each source keeps
the samples at its edges out of the ring: its stream's last 4 ms, and 4 ms either side of each gap,
on the heap. When the reader's block reaches an edge with the silence still there, the edge ramps;
when a packet fills the gap first, the edges go in as they are.

- A packet that comes before the reader's block reaches the ramp before its place, in order or not,
  plays exactly as it came. A clean or reordered stream that starts and ends near zero plays
  bit-exact.
- One that comes after that, still in time for its place, plays but ramps in.
- One whose place has played counts as late, as before. The silence it left ramped on both sides.
- A stream that runs dry ramps out when the reader reaches its end, since a gap and an end look the
  same from there. A packet within the grace resumes it at the lead, ramped in. A stream that ends
  after the grace has ramped out already.
- A stream's first packet ramps in unless its first sample is near zero.
- A packet shorter than the ramp ramps across its length.

## `Gain`

`Gain(volume, min_db, max_db)` maps a volume above 0 linearly onto `min_db` to `max_db`, by default
-40 dB to 0 dB, so 0.5 is -20 dB. A change of the volume ramps across the next block.

## `PeakingFilter`

`PeakingFilter(sample_rate_hz)` is one biquad, the RBJ Audio EQ Cookbook's peaking EQ. It cuts or
lifts a band around a centre frequency by a gain in dB and leaves the rest of the spectrum near
0 dB. Q sets the width: `f0 / (2 Q)` either side of the centre, the gain is half of it in dB. A lift
saturates at full scale.

`set(frequency_hz, gain_db, q)` answers whether it took the setting:

- a gain of 0 dB turns it off, whatever the frequency and Q, and the samples pass untouched;
- a frequency outside 0 to half the sample rate, a Q that is not positive, or a value that is not
  finite is refused, and the filter stays as it was, on or off;
- a change while it is on keeps the filter's state, so it does not click.

Its use is a cut of 10 to 20 dB where a case rattles. Intercom's bench case resonates at 225 Hz,
and Intercom cuts 10 dB at 223 Hz, Q 6 (its audio plan, W11.3).

## `AudioPlayer`

`AudioPlayer::begin(config)` allocates the ring and starts the output, idle. Each block the output
asks for goes through these steps, in order:

1. the stream buffer's next block;
2. `AutoVolume`, when it is on;
3. the tone, mixed in;
4. the notch, a `PeakingFilter`, when it is on;
5. the volume, last, so it sets the level of the tone as well as the stream.

The output's played-samples tap sees each block as it leaves, so an echo canceller's reference has
the notch in it. The output plays while the stream buffer has a stream, its grace included, or the
tone plays. It stops when neither has anything. Every function may be called from any task: a lock
guards the buffer, the tone, the notch and the volume against the output's task.

- `set_volume(volume)`, `get_volume()` and `get_volume_db()`: the volume, from 0 to 1, as `Gain`
  maps it.
- `set_notch(frequency_hz, gain_db, q)` and `get_notch(frequency_hz, gain_db, q)`: the notch, at
  once, also while playing, as `PeakingFilter::set()` takes it. `set_notch()` answers whether it took
  the setting, and a refused one leaves the notch as it was. `get_notch()` answers 0 for all three
  while it is off.
- `play_tone(frequency_hz, duration_ms, level, count, pause_ms)`: bursts of a sine, `level` of full
  scale before the volume. It replaces a tone that still plays.
- `push(source, packet, length)`: a stream's packet into the stream buffer.
- `listen(port)`: opens the UDP port on a `UDPReceiver` and pushes each datagram, its source the
  sender's IPv4 address and port. Call it once the network is up. It turns Wi-Fi modem power save
  off first, for good: with it on, the access point holds the packets until the next beacon, and
  they come in bursts with gaps of 100 to 300 ms (Intercom's finding H1).
- `send(to, data, length)`: a datagram from the port `listen()` opened, so it leaves from the port
  the stream comes in on. IntercomServer takes an intercom's microphone only from there. It is false
  before `listen()`, while the port opens again after an error, or when lwIP refuses it.
- `is_playing()`: whether the output plays, from a stream's first packet or a tone until both have
  ended, the stream's grace included.
- `on_playing_changed(handler)`: a handler of a change of `is_playing()`, on the output's task. It
  runs before the output starts and after it has stopped, so its time costs no audio, but it delays
  the first block. A handler that publishes over MQTT hands that to a task of its own.
- `get_stats()`: the stream buffer's counters, how far it reaches ahead, and the output's and the
  receiver's counters.

The stream's first packet starts the output, and the output stops once the stream has run dry and
waited out its grace. The log has a line for each stream's start, with its sender and first counter,
and for its end, with what it counted from start to end. An underrun logs a warning, at most one in
10 s, with the count since the last.

### `AudioPlayerConfig`

| Field | Default | What it is |
|---|---|---|
| `i2s_port` | `I2S_NUM_0` | The I2S port. |
| `bclk_gpio`, `ws_gpio`, `dout_gpio` | none | The amplifier's BCLK, LRC and DIN. |
| `format` | `PHILIPS` | `PHILIPS` or `MSB`. ToiletAutomation's board was brought up on Philips, and Intercom's boards use MSB. |
| `dma_ms` | 30 | What the output's DMA holds, as `I2SOutput` has it. |
| `sample_rate_hz` | 48000 | The stream's rate, and the output's. |
| `depth_ms`, `lead_ms`, `grace_ms` | 1000, 200, 500 | The stream buffer's, as `StreamBufferConfig` has them. |
| `buffer_in_psram` | false | Whether the ring goes in PSRAM rather than internal RAM. |
| `volume` | 1 | The volume it starts at. |
| `min_db`, `max_db` | -40, 0 | The range in dB that the volume maps onto. |
| `auto_volume`, `auto_volume_target_db` | false, -18 | `AutoVolume` on the stream, and its target. |
| `notch_hz`, `notch_db`, `notch_q` | 0, 0, 4 | The notch at `begin()`, as `set_notch()` takes it. A gain of 0 dB leaves it off, and so does a setting it refuses, with a warning in the log. |
| `task_priority`, `task_core` | 7, no affinity | The output's task. |
| `receiver_task_priority`, `receiver_task_core` | 8, no affinity | The receiver's task, above the output's, so a burst of packets drains from lwIP's queue before it overflows (Intercom's finding H5). |

## `I2SOutput`

`I2SOutput::begin(config, source, tap)` sets the channel up and starts its task, which sleeps until
`start()`. The task then works like this:

1. It takes a block from its source. When the source has nothing, it goes back to sleep, so a start
   that comes while the output plays does nothing.
2. It preloads the DMA with silence, so the amplifier has its clocks before the first sample.
3. It enables the channel and writes the block. The blocking write sets the pace from there.
4. When the source has nothing more, it writes the DMA's depth of silence, so the last block plays
   out, and disables the channel. That stops the clocks, and the MAX98357 mutes.

The stream goes out in the left slot, the one a MAX98357 with its SD pin high plays. The DMA holds
`dma_ms` of audio, 30 ms by default, in six buffers: 240 frames each at 48 kHz, ESP-IDF's default,
and 80 at 16 kHz. It is sized in time because 240 frames are 90 ms at 16 kHz, which Intercom played
with (its finding L6). A buffer the task did not refill in time plays as silence and counts as an
underrun in `get_stats()`.

`on_playing_changed(handler)` tells when the output starts and stops, on its task: after the preload
and before the channel is enabled, and after the channel is disabled.

**The grace is the stream buffer's alone.** A stream that runs dry plays silence for the grace while
it waits for its next packet (Intercom's finding H3), and the output runs on through it. The output
has no grace of its own: its silence after the last block is the DMA draining, not a wait.

**The played-samples tap** (`I2SOutputTap`) is optional, and both of its functions run on the
output's task:

- `samples(samples, count, time_us)`: each block just before it is written, with the `esp_timer`
  time at which its first sample plays;
- `reset()`: the output starts or has stopped, so the samples after it do not follow on from the
  ones before.

Intercom feeds its echo canceller's reference from it: `samples()` goes to its
`feed_reference_samples` and `reset()` to its `reset_feed_buffer`.

## `UDPReceiver`

`UDPReceiver::begin(config, handler)` starts a task that binds the port on every IPv4 interface and
blocks on it. Each datagram goes to the handler, on the receiver's task, with its sender's address.
A datagram longer than 1472 bytes is cut to that. A socket that fails to open, to bind or to receive
closes and opens again a second later, and counts an error in `get_stats()`.

`send(to, data, length)` sends from the bound socket, so the datagram leaves from the port. Any task
may call it. A lock guards the socket, so a send never meets one that is closing. With no socket
bound, before `begin()` or while it opens again, it sends nothing: lwIP would bind another port. A
send that fails counts in `get_stats()`, and the log has a line for the failures at most once in
10 s, with the count since the last.

| Field | Default | What it is |
|---|---|---|
| `port` | 11106 | The port, Intercom's. |
| `task_priority`, `task_core` | 8, no affinity | Its task, 4 KB of stack. |

## Tests

`test/` is a GoogleTest build of the pure core. Its configure fails when the core includes anything
but the C++ standard library. esp-libs has no gates of its own, so ToiletAutomation's
`kc project test` runs it:

    cmake -S test -B build-test -G Ninja && cmake --build build-test && ctest --test-dir build-test --output-on-failure
