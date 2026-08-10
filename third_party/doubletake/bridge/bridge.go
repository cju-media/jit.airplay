// Package main is the C-ABI bridge between jit.airplay.send~ (C++/Max) and
// doubletake's AirPlay sender protocol layer (Go).
//
// It is built with `-buildmode=c-archive`, producing libairplaysend.a plus a
// generated libairplaysend.h. See ../../../jit.airplay.send_tilde/ for the Max
// object that consumes it, and ../../../prototype/airplay-send-spike/FINDINGS.md
// for how this protocol path was validated against real hardware.
//
// Why a bridge rather than a C++ port: doubletake's client-side FairPlay SAP
// and SRP-6a pairing are the two pieces with no equivalent in the vendored
// UxPlay receiver code, and they are exactly the pieces where a hand-port's
// bugs would be silent and near-undebuggable. Keeping them as the already-
// validated Go implementation means the bytes on the wire stay identical to
// what passed against a real Apple TV.
//
// This package must live inside the doubletake module: the protocol lives
// under internal/, which Go will not let another module import.
//
// # Threading contract
//
// Every exported function is safe to call from any thread, but callers must
// not call into a single session concurrently except for AirPlaySendClose,
// which is safe at any time and idempotent. Frame-push calls are expected from
// Max's scheduler/low-priority thread, never the audio thread -- the same rule
// jit.decklink.send~ follows for its DeckLink SDK calls.
//
// # Memory contract
//
// Strings returned to C are heap-allocated with C.CString and must be released
// by the caller with AirPlayFreeString. Byte buffers passed *in* are copied
// before the call returns; the caller may reuse them immediately.
package main

/*
#include <stdlib.h>

// Status codes reported through the status callback and returned by calls.
enum {
	AIRPLAY_OK              =  0,
	AIRPLAY_ERR_GENERIC     = -1,
	AIRPLAY_ERR_BADHANDLE   = -2,
	AIRPLAY_ERR_PINREQUIRED = -3,  // caller must show a PIN prompt
	AIRPLAY_ERR_NOFAIRPLAY  = -4,  // receiver lacks the FairPlay SAP feature bit
	AIRPLAY_ERR_NOTREADY    = -5   // called out of order (e.g. push before setup)
};

// Asynchronous completion events, delivered through the status callback.
//
// Every operation that touches the network is asynchronous, because the only
// caller is a Max external and Max's main thread must never block: an RTSP
// round-trip freezes the UI even when it succeeds, and an unresponsive
// receiver would wedge the whole application. The synchronous entry points
// therefore only queue work and return immediately; the real outcome arrives
// here.
enum {
	AIRPLAY_EVT_OPENED      = 100, // connected, /info fetched, capabilities known
	AIRPLAY_EVT_OPEN_FAILED = 101,
	AIRPLAY_EVT_PAIRED      = 102,
	AIRPLAY_EVT_PAIR_FAILED = 103,
	AIRPLAY_EVT_PIN_NEEDED  = 104, // pairing needs the receiver's onscreen code
	AIRPLAY_EVT_PIN_SHOWN   = 105, // receiver is now displaying its code
	AIRPLAY_EVT_STARTED     = 106, // FairPlay done, mirror session live
	AIRPLAY_EVT_START_FAILED= 107,
	AIRPLAY_EVT_ENDED       = 108  // stream stopped on its own (error or teardown)
};

// Status/log callback. `session` is the handle the event belongs to (0 for
// global events). `message` is owned by the bridge and is only valid for the
// duration of the call -- copy it if you need to keep it.
typedef void (*airplay_status_cb)(long long session, int code, const char* message);

static void airplay_invoke_status(airplay_status_cb cb, long long session, int code, const char* message) {
	if (cb != NULL) {
		cb(session, code, message);
	}
}
*/
import "C"

import (
	"context"
	"crypto/ed25519"
	"errors"
	"fmt"
	"io"
	"sync"
	"time"
	"unsafe"

	"doubletake/internal/airplay"
)

func main() {} // required for -buildmode=c-archive

// ---------------------------------------------------------------------------
// frameBuffer: a bounded byte queue whose writer never blocks.
//
// This replaces the io.Pipe the first version used, which deadlocked Max. An
// io.Pipe is unbuffered: Write does not return until a reader has consumed the
// bytes. Two things make that fatal here:
//
//   - StreamAudio deliberately waits for the first video frame before it reads
//     anything, so any audio pushed before video is flowing blocks forever.
//   - Video is pushed from Max's main thread while Jitter's global critical
//     section is held, so a stalled consumer deadlocks the whole application.
//
// Dropping data is always the right answer for a live stream: a dropped audio
// packet is a click, a dropped video chunk glitches until the next keyframe,
// but a blocked write freezes Max. Read still blocks, which is what the
// consuming goroutines want.
// ---------------------------------------------------------------------------

type frameBuffer struct {
	mu      sync.Mutex
	cond    *sync.Cond
	buf     []byte
	max     int
	closed  bool
	dropped int64
}

func newFrameBuffer(max int) *frameBuffer {
	fb := &frameBuffer{max: max}
	fb.cond = sync.NewCond(&fb.mu)
	return fb
}

// Push appends data, dropping it wholesale if that would exceed the cap.
// Never blocks. Reports whether the data was accepted.
func (fb *frameBuffer) Push(data []byte) bool {
	fb.mu.Lock()
	defer fb.mu.Unlock()
	if fb.closed {
		return false
	}
	// Drop the incoming chunk rather than a prefix of the buffer: truncating
	// mid-stream would splice a partial NAL onto the next one, which corrupts
	// the bitstream far more durably than losing one chunk outright.
	if len(fb.buf)+len(data) > fb.max {
		fb.dropped += int64(len(data))
		return false
	}
	fb.buf = append(fb.buf, data...)
	fb.cond.Signal()
	return true
}

func (fb *frameBuffer) Read(p []byte) (int, error) {
	fb.mu.Lock()
	defer fb.mu.Unlock()
	for len(fb.buf) == 0 && !fb.closed {
		fb.cond.Wait()
	}
	if len(fb.buf) == 0 && fb.closed {
		return 0, io.EOF
	}
	n := copy(p, fb.buf)
	fb.buf = fb.buf[n:]
	return n, nil
}

func (fb *frameBuffer) Close() error {
	fb.mu.Lock()
	fb.closed = true
	fb.buf = nil
	fb.mu.Unlock()
	fb.cond.Broadcast() // wake every blocked reader so they can unwind
	return nil
}

func (fb *frameBuffer) takeDropped() int64 {
	fb.mu.Lock()
	defer fb.mu.Unlock()
	d := fb.dropped
	fb.dropped = 0
	return d
}

// ---------------------------------------------------------------------------
// Session registry
//
// Handles are opaque int64s rather than pointers so the C++ side can hold them
// in a Max object without worrying about Go's moving GC or pointer-passing
// rules (cgo forbids storing Go pointers in C memory).
// ---------------------------------------------------------------------------

type session struct {
	mu sync.Mutex

	client  *airplay.AirPlayClient
	mirror  *airplay.MirrorSession
	ctx     context.Context
	cancel  context.CancelFunc
	info    *airplay.ReceiverInfo
	host    string
	port    int
	started bool
	closed  bool

	// Frames reach StreamFrames()/StreamAudio() through these: both only ever
	// call Read() on their capture, so a bounded in-process buffer is a
	// complete substitute for doubletake's Linux-only GStreamer capture. This
	// is the same substitution the validation spike used, but with a
	// never-blocking writer -- see frameBuffer for why that matters.
	video *frameBuffer
	audio *frameBuffer

	streamWG sync.WaitGroup
}

// Cap the queues by what a stall can usefully absorb. Video is one second of a
// generous bitrate; audio is a few hundred milliseconds, past which stale
// samples are worse than silence.
const (
	videoBufferBytes = 4 << 20 // 4 MB
	audioBufferBytes = 1 << 18 // 256 KB ~= 1.5s of 44.1k stereo S16
)

var (
	registryMu sync.RWMutex
	registry   = map[int64]*session{}
	nextHandle int64

	statusCB C.airplay_status_cb
)

func lookup(h C.longlong) (*session, bool) {
	registryMu.RLock()
	defer registryMu.RUnlock()
	s, ok := registry[int64(h)]
	return s, ok
}

// report sends a message to the host. Safe to call with cb unset.
func report(handle int64, code C.int, format string, args ...interface{}) {
	registryMu.RLock()
	cb := statusCB
	registryMu.RUnlock()
	if cb == nil {
		return
	}
	msg := C.CString(fmt.Sprintf(format, args...))
	defer C.free(unsafe.Pointer(msg))
	C.airplay_invoke_status(cb, C.longlong(handle), code, msg)
}

// classify maps Go errors onto the C status codes the Max object branches on,
// so the C++ side never has to string-match error text.
func classify(err error) C.int {
	switch {
	case err == nil:
		return C.AIRPLAY_OK
	case errors.Is(err, airplay.ErrPINRequired):
		return C.AIRPLAY_ERR_PINREQUIRED
	case errors.Is(err, airplay.ErrFairPlayUnsupported):
		return C.AIRPLAY_ERR_NOFAIRPLAY
	default:
		return C.AIRPLAY_ERR_GENERIC
	}
}

//export AirPlaySetStatusCallback
func AirPlaySetStatusCallback(cb C.airplay_status_cb) {
	registryMu.Lock()
	statusCB = cb
	registryMu.Unlock()
}

//export AirPlayFreeString
func AirPlayFreeString(s *C.char) {
	C.free(unsafe.Pointer(s))
}

// ---------------------------------------------------------------------------
// Discovery
// ---------------------------------------------------------------------------

// AirPlayDiscover browses for receivers and returns a newline-separated table:
//
//	name\tmodel\thost\tport\tsupports_video
//
// supports_video reflects feature bit 7 (screen mirroring), NOT FairPlay SAP:
// HomePods set the FairPlay bit and report a non-zero supportedFormats
// .screenStream identical to an Apple TV's, yet cannot take video. See
// SupportsScreenMirroring() for the evidence. Most _airplay._tcp advertisers
// on a typical home network are audio-only, so the Max object should filter on
// this rather than letting a user pick a device that fails deep in the
// handshake.
//
// Caller must release the result with AirPlayFreeString.
//
//export AirPlayDiscover
func AirPlayDiscover(timeoutMS C.int) *C.char {
	ctx, cancel := context.WithTimeout(context.Background(),
		time.Duration(timeoutMS)*time.Millisecond)
	defer cancel()

	devices, err := airplay.DiscoverAirPlayDevices(ctx)
	if err != nil {
		report(0, C.AIRPLAY_ERR_GENERIC, "discover: %v", err)
		return C.CString("")
	}

	out := ""
	for _, d := range devices {
		supportsVideo := "0"
		if d.SupportsScreenMirroring() {
			supportsVideo = "1"
		}
		host := d.IP
		port := d.Port
		if port == 0 {
			port = 7000
		}
		out += fmt.Sprintf("%s\t%s\t%s\t%d\t%s\n", d.Name, d.Model, host, port, supportsVideo)
	}
	return C.CString(out)
}

// ---------------------------------------------------------------------------
// Session lifecycle
// ---------------------------------------------------------------------------

// AirPlayOpen allocates a session and returns its handle (> 0). It performs no
// I/O: nothing happens until AirPlayBeginOpen is called.
//
// The split exists to close a race. Events are routed to the caller by session
// handle, so the caller must be able to register that handle *before* any
// event can fire. If a single call both allocated the handle and started
// connecting, a fast failure (an unresolvable host, say) could report
// AIRPLAY_EVT_OPEN_FAILED before the caller had even seen the handle, and the
// event would be silently dropped.
//
//export AirPlayOpen
func AirPlayOpen(host *C.char, port C.int) C.longlong {
	goHost := C.GoString(host)
	ctx, cancel := context.WithCancel(context.Background())

	s := &session{
		client: airplay.NewAirPlayClient(goHost, int(port)),
		ctx:    ctx,
		cancel: cancel,
		host:   goHost,
		port:   int(port),
	}

	registryMu.Lock()
	nextHandle++
	h := nextHandle
	registry[h] = s
	registryMu.Unlock()

	return C.longlong(h)
}

// AirPlayBeginOpen starts connecting the session allocated by AirPlayOpen.
// Returns immediately; the outcome arrives as AIRPLAY_EVT_OPENED or
// AIRPLAY_EVT_OPEN_FAILED. Call only after registering the handle.
//
//export AirPlayBeginOpen
func AirPlayBeginOpen(h C.longlong) C.int {
	s, ok := lookup(h)
	if !ok {
		return C.AIRPLAY_ERR_BADHANDLE
	}
	goHost, port, ctx := s.host, s.port, s.ctx

	go func() {
		connectCtx, connectCancel := context.WithTimeout(ctx, 10*time.Second)
		defer connectCancel()

		if err := s.client.Connect(connectCtx); err != nil {
			report(int64(h), C.AIRPLAY_EVT_OPEN_FAILED, "connect %s:%d: %v", goHost, port, err)
			return
		}
		// GetInfo takes no context, so bound it at the socket instead - without
		// this a receiver that accepts the TCP connection and then goes quiet
		// would leave this goroutine (and the session) stuck forever.
		s.client.SetIODeadline(10 * time.Second)
		info, err := s.client.GetInfo()
		s.client.SetIODeadline(0)
		if err != nil {
			report(int64(h), C.AIRPLAY_EVT_OPEN_FAILED, "get /info from %s: %v", goHost, err)
			return
		}

		s.mu.Lock()
		s.info = info
		s.mu.Unlock()

		report(int64(h), C.AIRPLAY_EVT_OPENED, "connected to %s (%s), video=%v pin=%v",
			info.Name, info.Model, info.SupportsScreenMirroring(), info.RequiresPINPairing())
	}()

	return C.AIRPLAY_OK
}

// AirPlayNeedsPIN reports whether the receiver requires onscreen-code pairing.
// 1 = yes, 0 = no, negative = error.
//
//export AirPlayNeedsPIN
func AirPlayNeedsPIN(h C.longlong) C.int {
	s, ok := lookup(h)
	if !ok {
		return C.AIRPLAY_ERR_BADHANDLE
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.info != nil && s.info.RequiresPINPairing() {
		return 1
	}
	return 0
}

// AirPlaySupportsVideo reports whether the receiver can accept a mirroring
// video stream (feature bit 7). Audio-only receivers such as HomePods return 0
// here even though they pass a FairPlay-SAP check.
//
//export AirPlaySupportsVideo
func AirPlaySupportsVideo(h C.longlong) C.int {
	s, ok := lookup(h)
	if !ok {
		return C.AIRPLAY_ERR_BADHANDLE
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.info != nil && s.info.SupportsScreenMirroring() {
		return 1
	}
	return 0
}

// AirPlayStartPINDisplay asks the receiver to show its onscreen pairing code.
// Returns immediately; completion arrives as AIRPLAY_EVT_PIN_SHOWN.
//
//export AirPlayStartPINDisplay
func AirPlayStartPINDisplay(h C.longlong) C.int {
	s, ok := lookup(h)
	if !ok {
		return C.AIRPLAY_ERR_BADHANDLE
	}
	go func() {
		s.mu.Lock()
		defer s.mu.Unlock()
		if err := s.client.StartPINDisplay(); err != nil {
			report(int64(h), C.AIRPLAY_EVT_PAIR_FAILED, "pair-pin-start: %v", err)
			return
		}
		report(int64(h), C.AIRPLAY_EVT_PIN_SHOWN, "pairing code displayed on receiver")
	}()
	return C.AIRPLAY_OK
}

// AirPlayPair performs pairing. Pass an empty pin for transient (PIN-less)
// pairing. Returns immediately; the outcome arrives as AIRPLAY_EVT_PAIRED,
// AIRPLAY_EVT_PIN_NEEDED (call AirPlayStartPINDisplay, collect the code, and
// call this again with it), or AIRPLAY_EVT_PAIR_FAILED.
//
//export AirPlayPair
func AirPlayPair(h C.longlong, pin *C.char) C.int {
	s, ok := lookup(h)
	if !ok {
		return C.AIRPLAY_ERR_BADHANDLE
	}
	goPin := C.GoString(pin)
	go func() {
		s.mu.Lock()
		defer s.mu.Unlock()
		if err := s.client.Pair(s.ctx, goPin); err != nil {
			if errors.Is(err, airplay.ErrPINRequired) {
				report(int64(h), C.AIRPLAY_EVT_PIN_NEEDED, "receiver requires its onscreen pairing code")
				return
			}
			report(int64(h), C.AIRPLAY_EVT_PAIR_FAILED, "pair: %v", err)
			return
		}
		report(int64(h), C.AIRPLAY_EVT_PAIRED, "pairing OK")
	}()
	return C.AIRPLAY_OK
}

// AirPlayGetCredentials returns the pairing credentials for persisting, as
// "pairingID\t<hex ed25519 seed>\t<hex ed25519 public>". Saving these and
// restoring them via AirPlayRestoreCredentials before AirPlayPair lets later
// sessions skip the onscreen-code step entirely.
//
// Caller must release the result with AirPlayFreeString.
//
//export AirPlayGetCredentials
func AirPlayGetCredentials(h C.longlong) *C.char {
	s, ok := lookup(h)
	if !ok {
		return C.CString("")
	}
	s.mu.Lock()
	defer s.mu.Unlock()

	if s.client.PairKeys == nil {
		return C.CString("")
	}
	return C.CString(fmt.Sprintf("%s\t%x\t%x",
		s.client.PairingID,
		s.client.PairKeys.Ed25519Private.Seed(),
		s.client.PairKeys.Ed25519Public))
}

// AirPlayRestoreCredentials installs previously saved pairing credentials and
// runs pair-verify against them, skipping the PIN flow. Returns immediately;
// the outcome arrives as AIRPLAY_EVT_PAIRED or AIRPLAY_EVT_PIN_NEEDED (on
// failure, so the caller simply falls through to the normal PIN path).
//
//export AirPlayRestoreCredentials
func AirPlayRestoreCredentials(h C.longlong, pairingID *C.char, seedHex *C.char) C.int {
	s, ok := lookup(h)
	if !ok {
		return C.AIRPLAY_ERR_BADHANDLE
	}
	goPairingID := C.GoString(pairingID)
	goSeed := C.GoString(seedHex)

	go func() {
		s.mu.Lock()
		defer s.mu.Unlock()

		var seed []byte
		if _, err := fmt.Sscanf(goSeed, "%x", &seed); err != nil || len(seed) != ed25519.SeedSize {
			report(int64(h), C.AIRPLAY_EVT_PIN_NEEDED, "saved credentials are malformed; pairing again")
			return
		}
		priv := ed25519.NewKeyFromSeed(seed)
		s.client.PairingID = goPairingID
		s.client.PairKeys = &airplay.PairKeys{
			Ed25519Public:  priv.Public().(ed25519.PublicKey),
			Ed25519Private: priv,
		}
		if err := s.client.PairVerify(s.ctx); err != nil {
			report(int64(h), C.AIRPLAY_EVT_PIN_NEEDED, "saved credentials rejected (%v); pairing again", err)
			return
		}
		report(int64(h), C.AIRPLAY_EVT_PAIRED, "paired from saved credentials")
	}()
	return C.AIRPLAY_OK
}

// AirPlayStart runs the FairPlay SAP handshake, sets up the mirror session,
// and starts the streaming goroutines. Returns immediately; wait for
// AIRPLAY_EVT_STARTED before expecting pushed frames to go anywhere.
//
// Frames pushed before the session is live are dropped rather than queued, so
// it is harmless (if wasteful) for the caller to start pushing straight away.
//
//export AirPlayStart
func AirPlayStart(h C.longlong, fps C.int, bitrateKbps C.int, withAudio C.int) C.int {
	s, ok := lookup(h)
	if !ok {
		return C.AIRPLAY_ERR_BADHANDLE
	}

	go func() {
		s.mu.Lock()
		if s.started || s.closed {
			s.mu.Unlock()
			return
		}
		client, ctx := s.client, s.ctx
		s.mu.Unlock()

		if err := client.FairPlaySetup(ctx); err != nil {
			report(int64(h), C.AIRPLAY_EVT_START_FAILED, "fairplay setup: %v", err)
			return
		}

		// Buffers must exist before SetupMirror: modern receivers start a ~30s
		// first-frame deadline at SETUP time, so the streaming goroutines need
		// somewhere to read from the moment setup returns.
		video := newFrameBuffer(videoBufferBytes)
		audio := newFrameBuffer(audioBufferBytes)

		mirror, err := client.SetupMirror(ctx, airplay.StreamConfig{
			FPS:     int(fps),
			Bitrate: int(bitrateKbps),
			NoAudio: withAudio == 0,
		})
		if err != nil {
			video.Close()
			audio.Close()
			report(int64(h), C.AIRPLAY_EVT_START_FAILED, "setup mirror: %v", err)
			return
		}

		s.mu.Lock()
		s.mirror = mirror
		s.video = video
		s.audio = audio
		s.started = true
		s.mu.Unlock()

		s.streamWG.Add(1)
		go func() {
			defer s.streamWG.Done()
			err := mirror.StreamFrames(ctx, airplay.NewExternalCapture(video), 0)
			if err != nil && ctx.Err() == nil {
				report(int64(h), C.AIRPLAY_EVT_ENDED, "video stream ended: %v", err)
			}
		}()

		hasAudio := withAudio != 0 && mirror.HasAudio()
		if hasAudio {
			s.streamWG.Add(1)
			go func() {
				defer s.streamWG.Done()
				err := mirror.StreamAudio(ctx, airplay.NewExternalAudioCapture(audio), mirror.AudioStream())
				if err != nil && ctx.Err() == nil {
					report(int64(h), C.AIRPLAY_EVT_ENDED, "audio stream ended: %v", err)
				}
			}()
		}

		report(int64(h), C.AIRPLAY_EVT_STARTED, "streaming started (fps=%d, audio=%v)", int(fps), hasAudio)
	}()

	return C.AIRPLAY_OK
}

// AirPlayPushVideo hands one chunk of Annex-B H.264 to the encoder pipeline.
// Chunks need not align to access-unit boundaries; doubletake's parser
// reassembles them.
//
// Never blocks: if the session is not live yet, or the buffer is full because
// the consumer stalled, the chunk is dropped. The caller is Max's main thread
// holding Jitter's global lock, so blocking here would deadlock the host.
//
//export AirPlayPushVideo
func AirPlayPushVideo(h C.longlong, data *C.char, length C.int) C.int {
	s, ok := lookup(h)
	if !ok {
		return C.AIRPLAY_ERR_BADHANDLE
	}
	s.mu.Lock()
	fb := s.video
	ready := s.started && !s.closed
	s.mu.Unlock()

	if !ready || fb == nil {
		return C.AIRPLAY_ERR_NOTREADY
	}
	if length <= 0 {
		return C.AIRPLAY_OK
	}
	// C.GoBytes copies, so the caller's buffer is free to be reused on return.
	if !fb.Push(C.GoBytes(unsafe.Pointer(data), length)) {
		return C.AIRPLAY_ERR_GENERIC
	}
	return C.AIRPLAY_OK
}

// AirPlayPushAudio hands interleaved stereo S16LE PCM at 44100 Hz to the audio
// pipeline. The consumer reads it 352 frames (1408 bytes) at a time.
//
// Never blocks, for the same reason as AirPlayPushVideo, and additionally
// because StreamAudio does not read at all until the first video frame has
// been sent -- an audio push before then would otherwise block forever.
//
//export AirPlayPushAudio
func AirPlayPushAudio(h C.longlong, data *C.char, length C.int) C.int {
	s, ok := lookup(h)
	if !ok {
		return C.AIRPLAY_ERR_BADHANDLE
	}
	s.mu.Lock()
	fb := s.audio
	ready := s.started && !s.closed
	s.mu.Unlock()

	if !ready || fb == nil {
		return C.AIRPLAY_ERR_NOTREADY
	}
	if length <= 0 {
		return C.AIRPLAY_OK
	}
	if !fb.Push(C.GoBytes(unsafe.Pointer(data), length)) {
		return C.AIRPLAY_ERR_GENERIC
	}
	return C.AIRPLAY_OK
}

// AirPlayTakeDroppedVideo returns the number of video bytes dropped since the
// last call, and resets the counter. Non-zero means the consuming goroutine
// could not keep up and frameBuffer discarded chunks -- which distinguishes
// "the sender is behind" from "the source never produced the frames".
//
//export AirPlayTakeDroppedVideo
func AirPlayTakeDroppedVideo(h C.longlong) C.longlong {
	s, ok := lookup(h)
	if !ok {
		return 0
	}
	s.mu.Lock()
	fb := s.video
	s.mu.Unlock()
	if fb == nil {
		return 0
	}
	return C.longlong(fb.takeDropped())
}

// AirPlayTakeDroppedAudio is the audio counterpart of AirPlayTakeDroppedVideo.
//
//export AirPlayTakeDroppedAudio
func AirPlayTakeDroppedAudio(h C.longlong) C.longlong {
	s, ok := lookup(h)
	if !ok {
		return 0
	}
	s.mu.Lock()
	fb := s.audio
	s.mu.Unlock()
	if fb == nil {
		return 0
	}
	return C.longlong(fb.takeDropped())
}

// AirPlayClose tears down a session. Idempotent and safe to call from any
// thread, including while frames are in flight.
//
//export AirPlayClose
func AirPlayClose(h C.longlong) C.int {
	registryMu.Lock()
	s, ok := registry[int64(h)]
	if ok {
		delete(registry, int64(h))
	}
	registryMu.Unlock()
	if !ok {
		return C.AIRPLAY_ERR_BADHANDLE
	}

	s.mu.Lock()
	if s.closed {
		s.mu.Unlock()
		return C.AIRPLAY_OK
	}
	s.closed = true
	video, audio := s.video, s.audio
	mirror, client, cancel := s.mirror, s.client, s.cancel
	s.mu.Unlock()

	// Close the buffers and cancel the context synchronously: both are
	// non-blocking, and doing them here guarantees that once this function
	// returns, no further work can be queued against the session.
	if video != nil {
		video.Close()
	}
	if audio != nil {
		audio.Close()
	}
	if cancel != nil {
		cancel()
	}

	// Everything that can block goes on a goroutine. Waiting for the streaming
	// goroutines to unwind means waiting on socket writes that have no
	// deadline, and this is called from Max's main thread -- including from
	// the object's destructor, where a hang would freeze Max on patcher close.
	// The session is already out of the registry, so late events from those
	// goroutines find no listener and are dropped.
	go func() {
		s.streamWG.Wait()
		if mirror != nil {
			mirror.Close()
		}
		if client != nil {
			client.Close()
		}
	}()
	return C.AIRPLAY_OK
}
