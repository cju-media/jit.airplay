# jit.airplay

https://github.com/user-attachments/assets/5493334a-b633-4969-8edd-d4e45e00439b

Two Max/MSP/Jitter externals for AirPlay screen mirroring, one in each
direction:

- **`jit.airplay.receive~`** - receives a mirroring stream (from an iPhone/iPad,
  or another Mac) as a `jit_matrix` + multichannel MSP audio signal. Multiple
  instances can run at once, each appearing as its own independent AirPlay
  target in the sender's picker - see
  [`prototype/airplay-spike/FINDINGS.md`](prototype/airplay-spike/FINDINGS.md)
  for proof this works with two simultaneous real devices.
- **`jit.airplay.send~`** - sends a `jit_matrix` (or GL texture) plus
  multichannel MSP audio *to* a real AirPlay receiver, appearing to it as a
  screen-mirroring sender. Confirmed against an Apple TV; see
  [`prototype/airplay-send-spike/FINDINGS.md`](prototype/airplay-send-spike/FINDINGS.md).

The two halves are not mirror images of each other. The vendored UxPlay `raop`
library behind the receive side is receiver-only in a cryptographic sense: it
answers FairPlay challenges from a hardcoded table and only ever *decrypts* the
sender's wrapped AES key. A sender has to construct a valid challenge and *wrap*
that key, which nothing in `playfair/` can do. The send side therefore comes
from a different upstream project entirely - see below.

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

## Object: `jit.airplay.send~`

Sends video + audio to a real AirPlay receiver (Apple TV etc.).

**Inlets:** 1) `jit_matrix` / `jit_gl_texture` + messages, 2) multichannel
signal (audio).

**Attributes:**
- `@fps <1-60>` - frame rate declared to the receiver, and the rate incoming
  matrices are paced to (default 60). **Set this to match the rate your patch
  actually delivers.** Pacing a faster source down to a lower rate beats against
  it and looks choppy on the receiver even though nothing is being dropped; the
  object warns on the console when it detects this.
- `@bitrate <kbps>` - video bitrate (default 8000).
- `@audio <0/1>` - send audio (default 1). Audio is ALAC at 44100Hz stereo;
  other driver rates are resampled.
- `@perfstats <0/1>` - print per-stage throughput every ~3s: matrices arriving,
  frames encoded, frames sent, frames paced out, main-thread cost per frame, and
  bytes dropped. Off by default.

**Messages:** `discover` (list receivers out the left outlet, for a umenu),
`connect`, `pair` / `pin <code>` (first-time pairing), `start`, `stop`,
`forget` (discard saved credentials).

**Outlets:** 1) device list for a `umenu`, 2) status messages.

**Pairing:** Apple TVs require one-time onscreen-code pairing, so this is not
fire-and-forget on first use: `connect`, then `pair` to make the TV show a code,
then `pin <code>`. Credentials are saved per host, so only the first session
needs a human reading a code off a screen.

**Discovery** only lists video-capable receivers. This is feature bit 7, *not*
FairPlay SAP (bit 25) - HomePods set bit 25 too, and, more trappingly, report
the same non-zero `supportedFormats.screenStream` value as an Apple TV.

[`patchers/jit.airplay.send-test.maxpat`](patchers/jit.airplay.send-test.maxpat)
is a working example: `jit.movie` → `jit.matrix` → the object, an `mc.cycle~`
tone into the audio inlet, and controls for the whole discover/pair/start flow.

## Build

```bash
cmake -B build
cmake --build build
```

`build` is a symlink to `build.nosync`, which is where the output actually
lands. This repo lives under `~/Documents`, which iCloud Drive syncs, and
iCloud's file provider races with CMake's rapid directory create/rename/delete
- it resolves the conflict by leaving empty duplicate directories behind
(`CMakeFiles 2`, `jit 2.airplay`, and so on, several per build). iCloud skips
anything whose name ends in `.nosync`, so the real build directory is named
that way and the `build` symlink keeps the usual commands working.

**To wipe the build:** `rm -rf build.nosync && mkdir build.nosync` (not just
`rm -rf build.nosync` on its own). `build` is a *tracked* symlink pointing at
`build.nosync`, not something CMake generates, so deleting only the target
leaves `build` dangling - and CMake's own directory bootstrap does not follow a
dangling symlink to create what it points at (confirmed: this is a real macOS
`mkdir`/CMake behavior, not a hypothetical), so the next `cmake -B build` fails
with an unrelated-looking `pkgRedirects` error. Recreating the empty directory
immediately keeps the symlink resolvable.

Needs `libplist`, `openssl`, and `fdk-aac` from Homebrew (`brew install
libplist openssl@3 fdk-aac`), plus **Go** (`brew install go`) for the send
object's protocol bridge.

The build assembles a complete Max package under `build/jit.airplay/`:

```
build/jit.airplay/
  externals/            built .mxo files
  patchers/  -> ../../patchers    (symlink, so edits are live)
  package-info.json
```

That directory *is* the package, so linking it into Max is one symlink:

```bash
ln -s "$(pwd)/build/jit.airplay" ~/Documents/"Max 9"/Packages/jit.airplay
```

Nothing needs re-copying after a rebuild, and adding a `docs/`, `help/`,
`extras/`, `media/` or `init/` folder to the repo picks it up automatically on
the next configure.

Pairing credentials are stored in `~/Library/Application Support/jit.airplay/`,
deliberately *not* in the package's own `support/` folder - the package lives in
the build directory, so `rm -rf build` would otherwise discard the pairing and
force you back to reading a PIN off a television.

Then **fully quit and relaunch Max** (it only loads an external's compiled
code once per app launch) - and if this is the first time adding the
object, also run **Options → Rebuild the Max File Search Database**.

[`patchers/jit.airplay-test.maxpat`](patchers/jit.airplay-test.maxpat) is a
minimal working example: `jit.airplay.receive~` → `jit.pwindow` (video) +
`mc.dac~` (audio), with `start`/`stop` messages and a `print` on the status
outlet.

## Status: `jit.airplay.send~`

Working end-to-end in Max against a real Apple TV (AppleTV6,2, tvOS 26.6):
discovery, pairing, video and audio all confirmed, audio clean, video smooth
with `@fps` matched to the source rate.

Five bugs were found only by running it inside Max, none of which the standalone
protocol tests could have caught. Full write-up in
[`prototype/airplay-send-spike/FINDINGS.md`](prototype/airplay-send-spike/FINDINGS.md);
the two most transferable:

- **A live sender must never block its host.** The bridge originally used
  `io.Pipe` (whose writer blocks until a reader consumes) and made synchronous
  RTSP calls on Max's main thread. Since video is pushed while Jitter's global
  critical section is held, this deadlocked Max outright. Everything is now
  asynchronous, and frame buffers **drop rather than block** - a dropped packet
  is a click, a blocked write is a hung application.
- **"Dropping frames" wasn't dropping any frames.** Per-stage counters showed
  57.7 matrices/sec in, 27.7 encoded, 27.7 sent, zero dropped. The source ran at
  57.7fps against `@fps 30`, so the pacer took every other matrix - a rate
  *beating* against the target, not a rate being lost. Fixed by pacing to the
  nearest deadline rather than the first frame past it, defaulting `@fps` to 60,
  and warning when source and declared rates diverge.

Still untested: multi-instance, reconnect, credential persistence across a Max
restart, the `jit_gl_texture` input path, and A/V sync measurement.

## Status: `jit.airplay.receive~`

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
