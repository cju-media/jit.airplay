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
clang -o bridge_smoke bridge_smoke.c ../../build-go/libairplaysend.a \
      -I../../build-go -framework CoreFoundation -framework Security -lresolv
./bridge_smoke Bedroom-3.local [pin]
```

Note the archive is ~14 MB; the linked binary is far smaller, but the Go
runtime and its GC threads do end up inside the Max process.

## Not yet tested

- **Audio.** The session negotiated `hasAudio=true`, but the spike ran with
  `NoAudio: true`; no audio was actually sent. The sender-side audio path
  (buffered stream, ChaCha key published via `shk`) is still unvalidated.
- **Reconnect / long-running stability**, and what happens when the Apple TV
  drops the session or another sender takes it over.
- **Credential persistence** across runs (the spike re-paired with a fresh PIN).
- **VideoToolbox as the encoder.** The spike used `ffmpeg`/`libx264`; the real
  external will encode from a Jitter matrix with VideoToolbox instead.

## Next step

Port the protocol layer to C++ for the Max external, using doubletake as the
reference implementation and this spike as the known-good baseline to diff
against when the port misbehaves. Structure per
[`jit.decklink.send~`](https://github.com/CameronJohnston/jit.decklink)'s
formatting, with `jit_matrix` + `jit_gl_texture` video input and MC audio in,
mirroring how `jit.airplay.receive~` was built from the receive spike.
