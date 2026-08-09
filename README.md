# jit.airplay

A Max/MSP/Jitter external that receives an AirPlay mirroring stream (from an
iPhone/iPad, or another Mac) as a `jit_matrix` + multichannel MSP audio
signal. Multiple instances can run at once, each appearing as its own
independent AirPlay target in the sender's picker - see
[`prototype/airplay-spike/FINDINGS.md`](prototype/airplay-spike/FINDINGS.md)
for proof this actually works with two simultaneous real devices.

## How it works

This does **not** use macOS's built-in AirPlay Receiver (System Settings →
General → AirDrop & Handoff). That feature's rendered output is
capture-protected at the OS level - confirmed the hard way in
[`prototype/scap-poc/FINDINGS.md`](prototype/scap-poc/FINDINGS.md), where
neither ScreenCaptureKit nor even macOS's own screenshot tool could capture
it while a mirror was visibly active.

Instead, `jit.airplay.receive~` runs its own AirPlay protocol server - a
vendored copy of [UxPlay](https://github.com/FDH2/UxPlay)'s `raop` library
(see [`third_party/uxplay-raop/`](third_party/uxplay-raop), sourced via the
[mika314/obs-airplay](https://github.com/mika314/obs-airplay) OBS plugin,
which pointed at this same approach: link directly against `raop`, supply
your own video/audio callbacks, and decode yourself instead of using
UxPlay's GStreamer renderer). Each object instance:

1. Advertises itself as an AirPlay target via mDNS, under a randomly
   generated device identity (`@random_mac 1`, the default) so multiple
   instances don't collide in iOS's AirPlay-target cache.
2. Accepts a connection and receives raw H.264 (video) and AAC-ELD (audio).
3. Decodes video with VideoToolbox directly to a `jit_matrix`, and audio
   with AudioToolbox to a multichannel signal outlet.

**Read [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) before doing
anything with this beyond personal/hobbyist use.** The vendored protocol
layer is mostly LGPL-2.1, but the FairPlay authentication handshake it
depends on is GPLv3 and re-implements a reverse-engineered, DMCA-adjacent
authentication bypass that's been passed around the open-source AirPlay
receiver community (shairport, RPiPlay, UxPlay, ...) for over a decade.

## Object: `jit.airplay.receive~`

**Arguments:** `[jit.airplay.receive~ <name>]` - optional, sets `@name`.

**Attributes:**
- `@name <symbol>` - AirPlay name this instance advertises (default
  `jit.airplay`). Give each simultaneous instance a distinct name.
- `@random_mac <0/1>` - advertise under a random device identity instead of
  this Mac's real MAC (default 1). Needed for running multiple instances.
- `@channels <1-16>` - width of the multichannel audio outlet (default 2).
  The source is always stereo; requesting more just silence-pads the rest.

**Messages:** `start` (advertise + accept a connection), `stop`.

**Outlets:**
1. `jit_matrix` - decoded video frame.
2. multichannel signal - decoded audio.
3. status/error messages (connection lifecycle, errors).

**Multi-instance:** just add more than one `jit.airplay.receive~` in a
patch, each with a distinct `@name`. Each is a fully independent AirPlay
target/connection/decoder.

## Build

```bash
cmake -B build
cmake --build build
```

Needs `libplist`, `openssl`, and `fdk-aac` from Homebrew (`brew install
libplist openssl@3 fdk-aac`). Output lands at
`build/externals/jit.airplay.receive~.mxo`.

Copy or symlink into a Max package, e.g.:

```bash
mkdir -p ~/Documents/"Max 9"/Packages/jit.airplay
ln -s "$(pwd)/build/externals" ~/Documents/"Max 9"/Packages/jit.airplay/externals
```

Then **fully quit and relaunch Max** (it only loads an external's compiled
code once per app launch) - and if this is the first time adding the
object, also run **Options → Rebuild the Max File Search Database**.

[`patchers/jit.airplay-test.maxpat`](patchers/jit.airplay-test.maxpat) is a
minimal working example: `jit.airplay.receive~` → `jit.pwindow` (video) +
`mc.dac~` (audio), with `start`/`stop` messages and a `print` on the status
outlet.

## Status

Working end-to-end in Max: connection, video (`jit.pwindow`), and audio all
confirmed with a real device. See
[`prototype/airplay-spike/FINDINGS.md`](prototype/airplay-spike/FINDINGS.md)
for the standalone CLI spike this was built from.

Three real bugs found and fixed after first testing in Max, all audio:

1. Decoded at a fixed 44100Hz (AirPlay's native rate) and handed straight
   to the ring buffer with no resampling, so it played back pitch-shifted
   whenever Max's audio driver wasn't also running at 44100Hz (changing
   Max's sample rate audibly changed the pitch - a dead giveaway).
2. Fixing that by combining AAC decode + sample-rate conversion in one
   `AudioConverter` introduced audible clicking every ~11ms - `reset()`ing
   the converter every packet (required for the AAC decode stage) also
   wiped the sample-rate converter's filter continuity.
3. Splitting those into two separate converters (one reset per call, one
   never reset) fixed the clicking but introduced a persistent crunchy/
   aliased artifact instead. Recording and inspecting the waveform showed
   periodic large jumps spaced almost exactly one AAC-ELD frame apart
   (480 samples) *even with the source and target rates matching 1:1* (so
   the resampler was a no-op) - meaning the real culprit was resetting the
   **AAC decoder itself** every packet, not the resample stage.
   AudioToolbox's `AudioConverter` applies priming/edge effects at the
   start and end of *every* `FillComplexBuffer` call regardless of reset,
   which is fundamentally the wrong tool for decoding one small packet at
   a time as they arrive over the network - there's no way to feed it
   continuously the way a real streaming decoder needs. Replaced it
   entirely with **fdk-aac** (`aacDecoder_Fill`/`aacDecoder_DecodeFrame`,
   the same library [obs-airplay](https://github.com/mika314/obs-airplay)
   uses for this exact format) - one persistent decoder instance, fed
   packet-by-packet, never reset, which is its actual intended usage
   pattern. Sample-rate conversion to Max's live rate still happens
   afterward via a small self-contained linear-interpolation resampler
   (`linear_resampler` in the source) that carries its own phase/
   continuity state explicitly across calls - lower quality than a proper
   polyphase resampler, but no hidden per-call artifacts.

Also shrunk the audio ring buffer from ~5.9s of capacity down to ~340ms
(it only dropped stale audio once completely full, so a small producer/
consumer rate mismatch could silently balloon latency for seconds), and
set VideoToolbox's `RealTime` property so it prioritizes low latency over
maximum throughput instead of letting an internal decode backlog grow.

All confirmed fixed by ear (and cross-checked by recording + inspecting
the waveform for the periodic-jump signature the AAC-decoder-reset bug
left behind) as of 2026-08-09: correct pitch regardless of Max's sample
rate, consistent low latency, no clicking/crunch.

Also confirmed directly in Max (not just the standalone spike) as of the
same day:
- **Multi-instance**: two `jit.airplay.receive~` objects, distinct
  `@name`s, two real devices (iPhone + iPad) connected and streaming
  simultaneously - correct video/audio from both at once.
- **Reconnect**: stopping and restarting AirPlay mirroring from the phone
  works cleanly with no `stop`/`start` message needed on the object side -
  freely switching connections repeatedly just works.

See the code comments in
[`jit.airplay.receive_tilde/source/jit.airplay.receive_tilde.cpp`](jit.airplay.receive_tilde/source/jit.airplay.receive_tilde.cpp)
for remaining known simplifications worth hardening later (a couple of
narrow threading races around start/stop timing, no reconnect handling
beyond what `raop` gives for free).
