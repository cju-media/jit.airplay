# Finding: the AirPlay *sender* protocol works from macOS against a real Apple TV

**Date:** 2026-08-09
**Conclusion:** Confirmed end-to-end, visually. A macOS process can pair with,
authenticate to, and stream encrypted H.264 to a stock Apple TV as an AirPlay
mirroring **sender**. This clears the way for `jit.airplay.send~`.

This is the mirror image of [`../airplay-spike/FINDINGS.md`](../airplay-spike/FINDINGS.md),
which proved the *receive* direction.

## The blocker, and what removed it

The vendored [`third_party/uxplay-raop/`](../../third_party/uxplay-raop) library
that made `jit.airplay.receive~` possible is **receiver-only**, and not just in
the trivial "it opens a listening socket" sense. The asymmetry is in the
cryptography:

- A **receiver**'s FairPlay job is easy. Its `/fp-setup` replies are literally a
  hardcoded table (`reply_message[4][142]` in `fairplay_playfair.c`), and it
  *decrypts* the 72-byte `ekey` the sender supplies — that is all
  `playfair_decrypt()` does.
- A **sender**'s FairPlay job is the hard half: it must construct a valid m1/m3
  exchange and *wrap* the AES key so the receiver's FairPlay can unwrap it.
  Nothing in `playfair/` runs in that direction.

So the receiver work gave us no head start on sending. The missing piece came
from [omarroth/doubletake](https://github.com/omarroth/doubletake), an AirPlay 2
sender written in Go, which implements client-side FairPlay SAP outright
(`internal/airplay/fpsap.go`, `fpsap_tables.go`, `fairplay_sap.go`,
`fairplay_message.go`). **LGPL-3.0-or-later** — see the licensing note below.

## What was actually tested

A Go test file added inside a shallow clone of doubletake
([`jitspike_test.go`](jitspike_test.go), kept here for reproducibility). It
lives *inside* `package airplay` rather than in a `cmd/` program for one
specific reason: `StreamFrames()` takes a `*ScreenCapture`, whose fields are
unexported, and doubletake's real capture path is Linux-only (X11/PipeWire via
GStreamer). From inside the package the spike can construct
`&ScreenCapture{stdout: ..., waitCh: ...}` around **any** reader —
`StreamFrames()` only ever calls `capture.Read()`. An `ffmpeg` process emitting
Annex-B H.264 from `testsrc` is then a drop-in substitute, so no GStreamer or
Linux display server is needed.

```
AIRPLAY_HOST=Bedroom-3.local AIRPLAY_PIN=<code> \
  go test ./internal/airplay/ -run TestJitSpikeSend -v -timeout 300s
```

Result: **PASS**, 20 seconds streamed with no errors, and the test pattern was
visually confirmed on the TV.

```
receiver: model="AppleTV6,2" name="Bedroom (3)" features=0x3c177fde4a7fdfd5
  SupportsFairPlaySAP=true RequiresPINPairing=true RequiresPassword=false
  PrefersLegacyPairing=false
pairing OK
FairPlay SAP OK
mirror session established: dataPort=57472 hasAudio=true
=== SPIKE COMPLETE: streamed without error for 20s ===
```

Target: Apple TV 4K (`AppleTV6,2`), tvOS 26.6, `srcvers=960.13.1`.

## Things worth remembering

**Only two devices on this network can receive mirroring at all.** Of 14
`_airplay._tcp` advertisers, 12 are HomePods (`AudioAccessory5,1` / `6,1`) or
Sonos (`model=Five`) and are audio-only. The two Apple TVs (`AppleTV6,2`,
"Living Room TV" and "Bedroom (3)") are the only valid `send~` video targets.
Check `model=` before assuming a discovered receiver can take video.

**Video capability is feature bit 7, and two more obvious signals are wrong.**
This cost a bug: the first implementation filtered on FairPlay SAP (bit 25) and
happily offered HomePods as video targets. Probing all three device classes
directly (`zz_probe_test.go`, `PROBE_HOSTS=...`) settled it:

| Device                    | bit 7 | bit 25 | `supportedFormats.screenStream` | `hasUDPMirroringSupport` |
|---------------------------|:-----:|:------:|---------------------------------|:------------------------:|
| `AppleTV6,2`              | **1** |   1    | 21235712                        | true                     |
| `AudioAccessory5,1`       | **0** |   1    | 21235712 *(identical!)*         | true                     |
| Sonos `Five`              | **0** |   0    | absent                          | absent                   |

So neither FairPlay SAP nor `screenStream` nor `hasUDPMirroringSupport`
discriminates — a HomePod reports the *same* non-zero `screenStream` value as
an Apple TV. Only **feature bit 7 (screen mirroring)** does. `send~` filters on
this during discovery; see `SupportsScreenMirroring()` in
`third_party/doubletake/internal/airplay/external_capture.go`.

**PIN pairing is required, and it is a two-step interaction.** `statusFlags`
bit 9 (`0x200`) means the receiver wants a one-time onscreen code. The flow is
`POST /pair-pin-start` (shows the code on the TV) → operator reads it → SRP-6a
exchange with that PIN. This has a direct consequence for the Max external:
**`jit.airplay.send~` cannot be a fire-and-forget object on first use.** It
needs a `pair` message that triggers the code, a way to feed the code back in,
and persistent credential storage so subsequent sessions skip it. doubletake
stores ed25519 keys + pairing ID per device ID (`credentials.go`) and does
exactly this.

**`display=0x0` in `/info`.** The Apple TV reported no display size, so the
codec-frame presentation dimensions must fall back to the content size (as
doubletake's `sendCodecFrame` already does). Getting this wrong doesn't fail
the handshake — it just anchors the picture at the top-left instead of
centering it.

## Wire format the C++ port must reproduce

Video goes over the data TCP connection as a 128-byte header + payload:

| Offset  | Contents                                                        |
|---------|-----------------------------------------------------------------|
| `[0:4]` | payload size, LE `uint32` (includes the 16-byte Poly1305 tag when ChaCha is used) |
| `[4]`   | `0x00` = encrypted video, `0x01` = SPS/PPS codec packet (unencrypted) |
| `[5]`   | `0x10` = IDR keyframe, `0x00` = non-IDR                          |
| `[6:8]` | payload option: `0x00 0x00` encrypted, `0x16 0x01` for the h264 SPS+PPS packet |
| `[8:16]`| NTP network time, LE                                             |
| `[40:48]`| timeline ID (zero for NTP, receiver ClockID for PTP)            |

On the **codec packet only**, float32-LE dimensions at `16/20` (content),
`40/44` (source), `56/60` (presentation/display).

Payload is AVCC — 4-byte big-endian length per NAL, no start codes. One frame =
all VCL NALs of one access unit concatenated, sent as a single encrypted frame.

Encryption is either AES-128-CTR with
`key = SHA-512("AirPlayStreamKey<id>" + shk)[:16]`,
`iv = SHA-512("AirPlayStreamIV<id>" + shk)[:16]`,
or ChaCha20-Poly1305 with the **128-byte header as AAD** and a 64-bit-counter /
64-bit-nonce layout (expressed in IETF terms as `nonce = [0,0,0,0] || LE64(n)`).

## Licensing

doubletake is **LGPL-3.0-or-later** (GPL-3.0-or-later for v0.3.2 and earlier).
A C++ port of its protocol layer into `jit.airplay.send~` is a derivative work.
This is not a new *class* of problem for this repo — `third_party/uxplay-raop/`
already carries GPLv3 components (`crypto.c`, `playfair/`) under a documented
personal/hobbyist posture — but it must be recorded in
[`../../THIRD_PARTY_NOTICES.md`](../../THIRD_PARTY_NOTICES.md) before this goes
anywhere beyond personal use.

## The C bridge is validated too

The Max object will not port this protocol layer to C++. Instead
[`third_party/doubletake/bridge/`](../../third_party/doubletake/bridge/) exposes
it over a C ABI, built with `go build -buildmode=c-archive` into
`libairplaysend.a` + a generated header. Rationale: client-side FairPlay SAP and
SRP-6a are exactly the code where a hand-port's bugs would be silent and
near-undebuggable, so keeping the validated implementation byte-identical is
worth the Go runtime living inside Max. It also sits better with LGPL §4's
relinking requirement than a static hand-port would.

The bridge feeds frames in through an `io.Pipe` rather than a subprocess, using
the same substitution trick as the spike (`NewExternalCapture` /
`NewExternalAudioCapture` in
[`external_capture.go`](../../third_party/doubletake/internal/airplay/external_capture.go),
a clearly-marked local addition).

[`bridge_smoke.c`](bridge_smoke.c) drives the whole thing from plain C —
discover, open, capability check, pair, credential export, start, push H.264,
close — so a failure there is unambiguously the bridge's rather than the Max
object's. Confirmed working against Bedroom (3): 1,325,141 bytes of H.264
pushed over ~20s, test pattern visible on the TV, clean teardown with no hang.

```
clang -o bridge_smoke bridge_smoke.c \
      ../../build/jit.airplay.send_tilde/go/libairplaysend.a \
      -I../../build/jit.airplay.send_tilde/go \
      -framework CoreFoundation -framework Security -lresolv
./bridge_smoke Bedroom-3.local [pin]
```

Note the archive is ~14 MB; the linked binary is far smaller, but the Go
runtime and its GC threads do end up inside the Max process.

## Live testing in Max: five real bugs, and what they taught

The object built and the protocol was proven, but nothing had run inside Max.
Everything below was found there, in order, and every one of them was invisible
to the standalone tests.

**1. Max froze solid on `connect` (deadlock).** Two causes, both mine. `io.Pipe`
is *unbuffered* -- `Write` blocks until a reader consumes -- and `StreamAudio`
deliberately waits for the first video frame before reading anything, so any
audio pushed beforehand blocked forever. Worse, video was pushed from Max's main
thread while Jitter's global critical section was held, so a stalled consumer
deadlocked the whole application. Separately, every bridge call did synchronous
RTSP on the main thread, and `GetInfo()` had no timeout at all. Fixed by
replacing the pipes with a bounded `frameBuffer` that **drops rather than
blocks**, making every network operation asynchronous with results delivered
through the status callback, and bounding I/O with socket deadlines. A live
sender should never block its host: a dropped packet is a click, a blocked write
is a hung application.

Diagnostic note: `sample Max` showed the main thread parked in
`jit_global_critical_enter` for every one of 2325 samples, with no other thread
visibly holding it. The absence of an obvious holder is what pointed at a
blocked cgo call rather than a Jitter-side lock inversion.

**2. Audio never started unless DSP was already on at `start`.** Turning DSP on
afterwards did nothing; the session had to be stopped and restarted. The
receiver's buffered-audio stream is opened by `StreamAudio`'s initial clock
announce and then expects samples to keep arriving -- with DSP off, nothing was
ever pushed, so it starved immediately and never recovered. Fixed by making the
audio path emit a **continuous** stream, padding with silence when MSP has
produced nothing.

**3. That fix introduced a periodic click.** The first version paced audio to an
exact `steady_clock` target. But the samples come from the audio device's clock,
a different oscillator: the two drift, and every few seconds the gap grew large
enough to inject silence into an otherwise continuous stream. Fixed with a slack
band -- silence only when the stream falls 250ms behind (genuine starvation), and
a 500ms cap the other way so latency cannot creep. **When samples are flowing,
the device clock is the authority.**

**4. Choppy video with nothing being dropped.** This is the one worth
remembering. `@perfstats 1` reported:

```
matrices in: 57.7/sec, frames encoded: 27.7/sec, frames sent: 27.7/sec | dropped: 0
```

Nothing lost at any stage, yet visibly choppy. The source ran at 57.7fps while
`@fps 30` was declared, so the pacer accepted roughly every other matrix --
~34.6ms spacing, an actual 27.7/sec, and irregular double-accepts. A rate
**beating** against the target, not a rate being lost. Two fixes: the pacer now
picks the matrix *nearest* each deadline rather than the first one past it, and
`@fps` defaults to 60. Setting `@fps 60` against this 57.7fps source was
"noticeably smoother" -- the decisive test.

The object now warns on the console when the measured source rate exceeds `@fps`
by more than 25%, deliberately *not* gated behind `@perfstats`: anyone hitting
this has no reason to have turned diagnostics on, and the symptom gives no hint
of the cause.

**5. `jit.bfg` in the test patcher produced nothing.** It outputs 1-plane
float32; this object requires 4-plane char (ARGB). Not a bug in the object, but
it wasted a test cycle -- the patcher now uses `jit.movie`.

Also worth recording: the per-frame ARGB->BGRA channel swap runs on Max's main
thread for every frame. Moving it from a scalar loop to
`vImagePermuteChannels_ARGB8888` took it to **0.43 ms/frame** at 720p, which
also proved CPU was *not* the cause of the choppiness and let attention move to
the rate mismatch that was.

**Measurement is what made this tractable.** Four candidate causes for "drops
frames" -- slow source, slow encoder, buffer overflow, network -- have four
different fixes, and the per-stage counters distinguished them in one console
line. Adding them before theorising would have been faster.

## Status

Working end-to-end in Max against a real Apple TV: video and audio both
confirmed, audio clean, video smooth with `@fps` matched to the source rate.

## Not yet tested

- **Multi-instance.** Two `jit.airplay.send~` objects to the two Apple TVs
  simultaneously. The bridge is written for it (one opaque session handle per
  object, no shared mutable state beyond the registry), but it has not been run.
- **Reconnect / long-running stability**, and what happens when the Apple TV
  drops the session or another sender takes it over.
- **Credential persistence across a Max restart.** Saving and same-session reuse
  work; a cold start has not been checked.
- **GL texture input.** The `jit_gl_texture` path and its hidden
  `jit.gl.asyncread` helper are written but untested -- only `jit_matrix` has
  been exercised.
- **A/V sync** has not been measured, only observed as "looks right".
- **Non-44.1kHz driver rates.** The resampler runs whenever Max is not at
  44100Hz, but testing has not deliberately swept driver sample rates.

One known design limitation: doubletake stamps each frame with an NTP time when
VideoToolbox *finishes* encoding, not when the frame was captured, so variable
encode latency becomes timing jitter at the receiver. It was not the cause of
the choppiness (that was the rate mismatch above) and is not visibly a problem
now, but it is the next thing to look at if sync issues appear. Fixing it means
threading a capture timestamp through `mirror.go`'s `sendFrame`.
