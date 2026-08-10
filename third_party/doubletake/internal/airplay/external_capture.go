package airplay

// LOCAL ADDITION for jit.airplay -- not part of upstream doubletake.
//
// Upstream builds ScreenCapture/AudioCapture around a GStreamer subprocess,
// which is Linux-only (X11/PipeWire). jit.airplay.send~ instead produces the
// frames itself: video encoded from a Jitter matrix or GL texture with
// VideoToolbox, and audio from an MSP multichannel signal inlet.
//
// Both capture types are consumed through a single method -- StreamFrames()
// only ever calls capture.Read(), and StreamAudio() only ever calls
// capture.ReadFrame() -- so wrapping an arbitrary reader is sufficient to
// substitute an in-process frame source for the subprocess. The struct fields
// are unexported, hence these constructors living inside the package.
//
// The validation spike used exactly this technique with an ffmpeg pipe; see
// prototype/airplay-send-spike/FINDINGS.md.

import (
	"io"
	"time"
)

// SetIODeadline bounds how long a blocking request on this client's socket may
// take. LOCAL ADDITION -- not part of upstream doubletake.
//
// Needed because GetInfo() (and the other plain httpRequest callers) take no
// context, so a receiver that completes the TCP handshake and then stops
// responding would block its caller forever. Upstream runs inside a daemon
// where that is survivable; here the caller is a Max external, where a stuck
// goroutine leaks a session that can never be closed.
//
// Pass 0 to clear the deadline again.
func (c *AirPlayClient) SetIODeadline(d time.Duration) {
	if c == nil || c.conn == nil {
		return
	}
	if d <= 0 {
		_ = c.conn.SetDeadline(time.Time{})
		return
	}
	_ = c.conn.SetDeadline(time.Now().Add(d))
}

// featureScreenMirroring is AirPlay feature bit 7. This is the bit that
// actually distinguishes a receiver able to accept a *video* mirroring stream
// from one that can only take audio.
//
// Determined empirically (see prototype/airplay-send-spike/FINDINGS.md), after
// two more obvious-looking signals turned out to be wrong:
//
//   - FairPlay SAP (bit 25) is set on HomePods too, so SupportsFairPlaySAP()
//     is not a mirroring test.
//   - /info's supportedFormats.screenStream is reported as the *same* non-zero
//     value (21235712) by both an Apple TV and a HomePod, and
//     hasUDPMirroringSupport is true on both.
//
// Observed: AppleTV6,2 = 1; AudioAccessory5,1 = 0; Sonos Five = 0.
const featureScreenMirroring uint64 = 1 << 7

// SupportsScreenMirroring reports whether this receiver can accept a video
// mirroring stream. LOCAL ADDITION -- not part of upstream doubletake.
func (d *AirPlayDevice) SupportsScreenMirroring() bool {
	return d != nil && d.Features&featureScreenMirroring != 0
}

// SupportsScreenMirroring reports whether this receiver can accept a video
// mirroring stream. LOCAL ADDITION -- not part of upstream doubletake.
func (i *ReceiverInfo) SupportsScreenMirroring() bool {
	return i != nil && i.Features&featureScreenMirroring != 0
}

// NewExternalCapture adapts any reader of Annex-B H.264 into a *ScreenCapture.
//
// waitCh is left open for the lifetime of the capture: ScreenCapture.Read()
// selects on it to detect subprocess exit, and an open channel makes that
// select fall through to the underlying reader every time. EOF and errors are
// then reported by the reader itself, which is what a pipe-based source wants.
func NewExternalCapture(r io.ReadCloser) *ScreenCapture {
	return &ScreenCapture{
		stdout: r,
		waitCh: make(chan struct{}),
	}
}

// NewExternalAudioCapture adapts a reader of interleaved stereo S16LE PCM at
// 44100 Hz into an *AudioCapture. ReadFrame() consumes it 352 frames
// (1408 bytes) at a time and ALAC-encodes each packet.
func NewExternalAudioCapture(r io.ReadCloser) *AudioCapture {
	return &AudioCapture{
		pcmPipe: r,
		waitCh:  make(chan struct{}),
	}
}
