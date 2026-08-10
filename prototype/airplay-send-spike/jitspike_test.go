package airplay

// Spike for the jit.airplay.send~ project: validate that the AirPlay *sender*
// protocol works end-to-end from macOS against a real Apple TV, before
// committing to a C++ port of this protocol layer into a Max external.
//
// Lives as a test file inside package airplay (rather than a cmd/ program) so
// it can build a *ScreenCapture around an arbitrary io.ReadCloser -- the
// struct's fields are unexported. StreamFrames() only ever calls
// capture.Read(), so an ffmpeg process producing Annex-B H.264 on stdout is a
// drop-in substitute for the Linux-only GStreamer screen capture.
//
// Run with:
//   AIRPLAY_HOST=Living-Room-TV.local go test ./internal/airplay/ \
//       -run TestJitSpikeSend -v -timeout 300s

import (
	"context"
	"fmt"
	"io"
	"os"
	"os/exec"
	"strconv"
	"testing"
	"time"
)

func spikeEnv(key, fallback string) string {
	if v := os.Getenv(key); v != "" {
		return v
	}
	return fallback
}

// startFFmpegH264 produces a synthetic test pattern as Annex-B H.264 on stdout,
// standing in for doubletake's GStreamer capture pipeline. baseline profile +
// short keyframe interval keeps it close to what a real mirroring encoder emits.
func startFFmpegH264(ctx context.Context, w, h, fps int) (*exec.Cmd, io.ReadCloser, error) {
	args := []string{
		"-hide_banner", "-loglevel", "error",
		"-re",
		"-f", "lavfi",
		"-i", fmt.Sprintf("testsrc=size=%dx%d:rate=%d", w, h, fps),
		"-c:v", "libx264",
		"-profile:v", "baseline",
		"-preset", "ultrafast",
		"-tune", "zerolatency",
		"-pix_fmt", "yuv420p",
		"-g", strconv.Itoa(fps), // keyframe every second
		"-bf", "0",
		"-f", "h264",
		"-",
	}
	cmd := exec.CommandContext(ctx, "ffmpeg", args...)
	cmd.Stderr = os.Stderr
	stdout, err := cmd.StdoutPipe()
	if err != nil {
		return nil, nil, err
	}
	if err := cmd.Start(); err != nil {
		return nil, nil, err
	}
	return cmd, stdout, nil
}

func TestJitSpikeSend(t *testing.T) {
	host := spikeEnv("AIRPLAY_HOST", "")
	if host == "" {
		t.Skip("set AIRPLAY_HOST to run the jit.airplay.send~ protocol spike")
	}
	port, _ := strconv.Atoi(spikeEnv("AIRPLAY_PORT", "7000"))
	width, _ := strconv.Atoi(spikeEnv("SPIKE_W", "1280"))
	height, _ := strconv.Atoi(spikeEnv("SPIKE_H", "720"))
	fps, _ := strconv.Atoi(spikeEnv("SPIKE_FPS", "30"))
	seconds, _ := strconv.Atoi(spikeEnv("SPIKE_SECONDS", "20"))

	// dbg() output in this package is gated behind this package var; turn it on
	// so a failed handshake is diagnosable rather than just "connection closed".
	DebugMode = os.Getenv("SPIKE_QUIET") == ""

	ctx, cancel := context.WithTimeout(context.Background(), time.Duration(seconds+60)*time.Second)
	defer cancel()

	t.Logf("=== STEP 1: connect to %s:%d ===", host, port)
	client := NewAirPlayClient(host, port)
	if err := client.Connect(ctx); err != nil {
		t.Fatalf("Connect: %v", err)
	}
	defer client.Close()

	t.Logf("=== STEP 2: GET /info ===")
	info, err := client.GetInfo()
	if err != nil {
		t.Fatalf("GetInfo: %v", err)
	}
	dw, dh := info.DisplaySize()
	t.Logf("receiver: model=%q name=%q features=0x%x display=%dx%d",
		info.Model, info.Name, info.Features, dw, dh)
	t.Logf("  SupportsFairPlaySAP=%v RequiresPINPairing=%v RequiresPassword=%v PrefersLegacyPairing=%v",
		info.SupportsFairPlaySAP(), info.RequiresPINPairing(), info.RequiresPassword(),
		info.PrefersLegacyPairing())

	pin := spikeEnv("AIRPLAY_PIN", "")
	if info.RequiresPINPairing() && pin == "" {
		// This receiver has device verification enabled. Ask it to show its
		// onscreen code and stop here; the operator re-runs with AIRPLAY_PIN set.
		t.Logf("=== receiver requires PIN pairing: triggering onscreen code ===")
		if err := client.StartPINDisplay(); err != nil {
			t.Fatalf("StartPINDisplay: %v", err)
		}
		t.Fatalf("PIN displayed on %q -- re-run with AIRPLAY_PIN=<code>", info.Name)
	}

	t.Logf("=== STEP 3: pair (pin=%q) ===", pin)
	if err := client.Pair(ctx, pin); err != nil {
		t.Fatalf("Pair: %v", err)
	}
	t.Logf("pairing OK")

	t.Logf("=== STEP 4: FairPlay SAP handshake ===")
	if err := client.FairPlaySetup(ctx); err != nil {
		t.Fatalf("FairPlaySetup: %v", err)
	}
	t.Logf("FairPlay SAP OK -- this is the step with no equivalent in the vendored UxPlay raop code")

	t.Logf("=== STEP 5: start synthetic H.264 source (%dx%d @ %dfps) ===", width, height, fps)
	ffCmd, ffOut, err := startFFmpegH264(ctx, width, height, fps)
	if err != nil {
		t.Fatalf("start ffmpeg: %v", err)
	}
	defer func() {
		_ = ffOut.Close()
		_ = ffCmd.Process.Kill()
		_ = ffCmd.Wait()
	}()

	// StreamFrames only calls capture.Read(); waitCh must be non-nil but stay
	// open so Read() falls through its select to the underlying reader.
	capture := &ScreenCapture{
		stdout: ffOut,
		waitCh: make(chan struct{}),
	}

	t.Logf("=== STEP 6: SETUP mirror session ===")
	session, err := client.SetupMirror(ctx, StreamConfig{
		FPS:     fps,
		Bitrate: 8000,
		NoAudio: os.Getenv("SPIKE_AUDIO") == "",
	})
	if err != nil {
		t.Fatalf("SetupMirror: %v", err)
	}
	defer session.Close()
	t.Logf("mirror session established: dataPort=%d hasAudio=%v", session.DataPort, session.HasAudio())

	t.Logf("=== STEP 7: stream frames for %ds ===", seconds)
	streamCtx, streamCancel := context.WithTimeout(ctx, time.Duration(seconds)*time.Second)
	defer streamCancel()

	err = session.StreamFrames(streamCtx, capture, 0)
	if err != nil && streamCtx.Err() == nil {
		t.Fatalf("StreamFrames: %v", err)
	}
	t.Logf("=== SPIKE COMPLETE: streamed without error for %ds ===", seconds)
	t.Logf("VISUAL CHECK REQUIRED: the test pattern should have appeared on %s", host)
}
