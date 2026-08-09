# Finding: the UxPlay-raop + VideoToolbox pipeline works

**Date:** 2026-08-09
**Conclusion:** Confirmed end-to-end. Running the vendored UxPlay `raop`
protocol library (`third_party/uxplay-raop/`) as its own independent AirPlay
mirroring target — bypassing macOS's built-in, capture-protected AirPlay
Receiver entirely — successfully:

1. Advertised itself via mDNS/Bonjour under a configurable name
   (`jit.airplay spike`), visible in iOS's Screen Mirroring picker.
2. Accepted a real connection from an iPhone (`AirPlay/950.7.1` user agent).
3. Received raw H.264 Annex-B NALs via `raop`'s `video_process` callback.
4. Decoded them with VideoToolbox (`VTDecompressionSession`, fed via
   `CMVideoFormatDescriptionCreateFromH264ParameterSets` off the delivered
   SPS/PPS) into real `CVPixelBuffer`s at 498x1080.
5. PNG snapshots of those buffers show the iPhone's actual screen content
   (confirmed visually — the Screen Mirroring picker itself, including the
   "jit.airplay spike" entry and its connected checkmark).

This is the opposite outcome from `prototype/scap-poc/FINDINGS.md` (macOS's
own AirPlay Receiver + ScreenCaptureKit, which was capture-blocked at the OS
level). Terminating the AirPlay protocol ourselves, rather than compositing
through macOS's protected receiver surface, avoids that block entirely.

## Bug found and fixed along the way

`raop_start()` (-> `httpd_start()`) returns **1 on success**, not 0. An
initial `if (raop_start(...) != 0)` check treated success as failure. Fixed
to `< 0`. Worth remembering for the real external's `start`/`stop` message
handlers.

## Multi-instance: confirmed working

Ran two `airplay-spike` processes simultaneously (`jit.airplay spike A` /
`...B`, distinct random MACs, dynamic ports each). Both appeared
independently in iOS's Screen Mirroring picker, and two different physical
devices (an iPhone -> A, an iPad -> B) connected to them **at the same
time**, each decoding its own distinct video independently (confirmed
visually: A showed the iPhone's screen at 498x1080, B showed the iPad's
completely different home screen at 1646x1080, both mid-stream
simultaneously). This is the core multi-feed goal, proven at the protocol
level before any Max SDK code exists.

## Audio decode: confirmed working

Decoded AirPlay Screen Mirroring's audio (AAC-ELD, 44100Hz/stereo/480
samples-per-frame, ct=8) to PCM via AudioToolbox's `AudioConverter`, using
the fixed AAC-ELD `AudioSpecificConfig` magic-cookie bytes (`f8 e8 50 00`)
that UxPlay's own GStreamer renderer uses for the same format (confirmed by
reading `renderers/audio_renderer_gstreamer.c` directly, not vendored here
since it's GStreamer-specific). Wrote a WAV file; `afinfo` parses it cleanly
(2ch/44100Hz/Int16) and the samples are real audio (peak near full-scale,
healthy RMS, only ~1% silence) - confirmed by ear via the sent WAV file.

Two bugs found and fixed along the way, both worth remembering for the real
external:
1. **`AudioConverterFillComplexBuffer` needs `AudioConverterReset()` before
   each independent single-packet decode call.** Without it, only the
   *first* call ever produces output (`out_packets` silently comes back 0,
   no error) - the input proc's "no more data" signal after handing over
   one packet apparently latches as a soft-EOF that persists across calls
   on the same `AudioConverterRef` otherwise.
2. **WAV header field-width bug**: declared `fmt_size` as `uint16_t` but
   wrote it with `fwrite(..., 4, 1, ...)` (a stack over-read of 2 garbage
   bytes past the variable). The RIFF/WAVE spec requires every chunk-size
   field to be 4 bytes wide regardless of its value - the fix was widening
   the variable's type to `uint32_t`, not shrinking the `fwrite` size.
   `afinfo`/Python's `wave` module both reject a malformed header outright,
   which is how this got caught.

## Not yet tested in this pass

- Long-running stability / reconnect behavior.

## Next step

Proceed to the Max external scaffold per the Phase 1 plan's roadmap section,
modeled on `jit.rtmp.receive_tilde` (mutex-guarded frame handoff + `queue<>`
for video, lock-free ring buffer for audio, `multichanneloutputs`
trampoline).
