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

	// Video frames are handed to StreamFrames() through a pipe: StreamFrames
	// only ever calls capture.Read(), so an in-process pipe is a complete
	// substitute for doubletake's Linux-only GStreamer capture. This is the
	// same technique the validation spike used.
	videoWriter *io.PipeWriter
	audioWriter *io.PipeWriter

	streamErr error
	streamWG  sync.WaitGroup
}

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

// AirPlayOpen connects to a receiver and fetches /info. Returns a session
// handle (> 0) or a negative status code.
//
//export AirPlayOpen
func AirPlayOpen(host *C.char, port C.int) C.longlong {
	goHost := C.GoString(host)
	ctx, cancel := context.WithCancel(context.Background())

	client := airplay.NewAirPlayClient(goHost, int(port))

	connectCtx, connectCancel := context.WithTimeout(ctx, 10*time.Second)
	defer connectCancel()
	if err := client.Connect(connectCtx); err != nil {
		cancel()
		report(0, C.AIRPLAY_ERR_GENERIC, "connect %s:%d: %v", goHost, int(port), err)
		return C.AIRPLAY_ERR_GENERIC
	}

	info, err := client.GetInfo()
	if err != nil {
		client.Close()
		cancel()
		report(0, C.AIRPLAY_ERR_GENERIC, "get /info from %s: %v", goHost, err)
		return C.AIRPLAY_ERR_GENERIC
	}

	s := &session{
		client: client,
		ctx:    ctx,
		cancel: cancel,
		info:   info,
		host:   goHost,
		port:   int(port),
	}

	registryMu.Lock()
	nextHandle++
	h := nextHandle
	registry[h] = s
	registryMu.Unlock()

	report(h, C.AIRPLAY_OK, "connected to %s (%s), fairplay=%v pin=%v",
		info.Name, info.Model, info.SupportsFairPlaySAP(), info.RequiresPINPairing())
	return C.longlong(h)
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
// The user then supplies that code to AirPlayPair.
//
//export AirPlayStartPINDisplay
func AirPlayStartPINDisplay(h C.longlong) C.int {
	s, ok := lookup(h)
	if !ok {
		return C.AIRPLAY_ERR_BADHANDLE
	}
	s.mu.Lock()
	defer s.mu.Unlock()

	if err := s.client.StartPINDisplay(); err != nil {
		report(int64(h), C.AIRPLAY_ERR_GENERIC, "pair-pin-start: %v", err)
		return C.AIRPLAY_ERR_GENERIC
	}
	report(int64(h), C.AIRPLAY_OK, "pairing code displayed on receiver")
	return C.AIRPLAY_OK
}

// AirPlayPair performs pairing. Pass an empty pin for transient (PIN-less)
// pairing; receivers with device verification enabled will return
// AIRPLAY_ERR_PINREQUIRED, at which point the caller should invoke
// AirPlayStartPINDisplay, collect the code, and call this again.
//
//export AirPlayPair
func AirPlayPair(h C.longlong, pin *C.char) C.int {
	s, ok := lookup(h)
	if !ok {
		return C.AIRPLAY_ERR_BADHANDLE
	}
	s.mu.Lock()
	defer s.mu.Unlock()

	goPin := C.GoString(pin)
	if err := s.client.Pair(s.ctx, goPin); err != nil {
		code := classify(err)
		report(int64(h), code, "pair: %v", err)
		return code
	}
	report(int64(h), C.AIRPLAY_OK, "pairing OK")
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
// runs pair-verify against them, skipping the PIN flow. Returns AIRPLAY_OK on
// success; on failure the caller should fall back to the normal PIN path.
//
//export AirPlayRestoreCredentials
func AirPlayRestoreCredentials(h C.longlong, pairingID *C.char, seedHex *C.char) C.int {
	s, ok := lookup(h)
	if !ok {
		return C.AIRPLAY_ERR_BADHANDLE
	}
	s.mu.Lock()
	defer s.mu.Unlock()

	var seed []byte
	if _, err := fmt.Sscanf(C.GoString(seedHex), "%x", &seed); err != nil || len(seed) != ed25519.SeedSize {
		report(int64(h), C.AIRPLAY_ERR_GENERIC, "restore credentials: malformed key seed")
		return C.AIRPLAY_ERR_GENERIC
	}

	priv := ed25519.NewKeyFromSeed(seed)
	s.client.PairingID = C.GoString(pairingID)
	s.client.PairKeys = &airplay.PairKeys{
		Ed25519Public:  priv.Public().(ed25519.PublicKey),
		Ed25519Private: priv,
	}

	if err := s.client.PairVerify(s.ctx); err != nil {
		report(int64(h), C.AIRPLAY_ERR_GENERIC, "pair-verify with saved credentials: %v", err)
		return C.AIRPLAY_ERR_GENERIC
	}
	report(int64(h), C.AIRPLAY_OK, "paired from saved credentials")
	return C.AIRPLAY_OK
}

// AirPlayStart runs the FairPlay SAP handshake, sets up the mirror session,
// and starts the streaming goroutines. After this returns AIRPLAY_OK the
// caller may push frames.
//
//export AirPlayStart
func AirPlayStart(h C.longlong, fps C.int, bitrateKbps C.int, withAudio C.int) C.int {
	s, ok := lookup(h)
	if !ok {
		return C.AIRPLAY_ERR_BADHANDLE
	}
	s.mu.Lock()
	defer s.mu.Unlock()

	if s.started {
		return C.AIRPLAY_OK
	}

	if err := s.client.FairPlaySetup(s.ctx); err != nil {
		code := classify(err)
		report(int64(h), code, "fairplay setup: %v", err)
		return code
	}

	// The video pipe must exist before SetupMirror: modern receivers start a
	// ~30s deadline for first frame at SETUP time, so the streaming goroutine
	// should be ready to write the moment setup returns.
	videoReader, videoWriter := io.Pipe()
	s.videoWriter = videoWriter

	mirror, err := s.client.SetupMirror(s.ctx, airplay.StreamConfig{
		FPS:     int(fps),
		Bitrate: int(bitrateKbps),
		NoAudio: withAudio == 0,
	})
	if err != nil {
		videoWriter.Close()
		s.videoWriter = nil
		report(int64(h), C.AIRPLAY_ERR_GENERIC, "setup mirror: %v", err)
		return C.AIRPLAY_ERR_GENERIC
	}
	s.mirror = mirror

	capture := airplay.NewExternalCapture(videoReader)
	s.streamWG.Add(1)
	go func() {
		defer s.streamWG.Done()
		err := mirror.StreamFrames(s.ctx, capture, 0)
		if err != nil && s.ctx.Err() == nil {
			s.mu.Lock()
			s.streamErr = err
			s.mu.Unlock()
			report(int64(h), C.AIRPLAY_ERR_GENERIC, "video stream ended: %v", err)
		}
	}()

	if withAudio != 0 && mirror.HasAudio() {
		audioReader, audioWriter := io.Pipe()
		s.audioWriter = audioWriter
		audioCapture := airplay.NewExternalAudioCapture(audioReader)
		s.streamWG.Add(1)
		go func() {
			defer s.streamWG.Done()
			err := mirror.StreamAudio(s.ctx, audioCapture, mirror.AudioStream())
			if err != nil && s.ctx.Err() == nil {
				report(int64(h), C.AIRPLAY_ERR_GENERIC, "audio stream ended: %v", err)
			}
		}()
	}

	s.started = true
	report(int64(h), C.AIRPLAY_OK, "streaming started (fps=%d, audio=%v)",
		int(fps), withAudio != 0 && mirror.HasAudio())
	return C.AIRPLAY_OK
}

// AirPlayPushVideo hands one chunk of Annex-B H.264 to the encoder pipeline.
// Chunks need not align to access-unit boundaries; doubletake's parser
// reassembles them. Returns AIRPLAY_OK or a negative status.
//
//export AirPlayPushVideo
func AirPlayPushVideo(h C.longlong, data *C.char, length C.int) C.int {
	s, ok := lookup(h)
	if !ok {
		return C.AIRPLAY_ERR_BADHANDLE
	}
	s.mu.Lock()
	w := s.videoWriter
	started := s.started
	closed := s.closed
	s.mu.Unlock()

	if closed || !started || w == nil {
		return C.AIRPLAY_ERR_NOTREADY
	}
	if length <= 0 {
		return C.AIRPLAY_OK
	}

	// C.GoBytes copies, so the caller's buffer is free to be reused on return.
	if _, err := w.Write(C.GoBytes(unsafe.Pointer(data), length)); err != nil {
		return C.AIRPLAY_ERR_GENERIC
	}
	return C.AIRPLAY_OK
}

// AirPlayPushAudio hands interleaved stereo S16LE PCM at 44100 Hz to the audio
// pipeline. The receiver's packet size is 352 frames (1408 bytes); callers may
// write any length, as the reader blocks until a full packet is available.
//
//export AirPlayPushAudio
func AirPlayPushAudio(h C.longlong, data *C.char, length C.int) C.int {
	s, ok := lookup(h)
	if !ok {
		return C.AIRPLAY_ERR_BADHANDLE
	}
	s.mu.Lock()
	w := s.audioWriter
	started := s.started
	closed := s.closed
	s.mu.Unlock()

	if closed || !started || w == nil {
		return C.AIRPLAY_ERR_NOTREADY
	}
	if length <= 0 {
		return C.AIRPLAY_OK
	}

	if _, err := w.Write(C.GoBytes(unsafe.Pointer(data), length)); err != nil {
		return C.AIRPLAY_ERR_GENERIC
	}
	return C.AIRPLAY_OK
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
	videoWriter, audioWriter := s.videoWriter, s.audioWriter
	mirror, client, cancel := s.mirror, s.client, s.cancel
	s.mu.Unlock()

	// Close the pipes first so the streaming goroutines see EOF and unwind,
	// then cancel the context, then tear down the session and socket.
	if videoWriter != nil {
		videoWriter.Close()
	}
	if audioWriter != nil {
		audioWriter.Close()
	}
	if cancel != nil {
		cancel()
	}
	s.streamWG.Wait()
	if mirror != nil {
		mirror.Close()
	}
	if client != nil {
		client.Close()
	}
	return C.AIRPLAY_OK
}
