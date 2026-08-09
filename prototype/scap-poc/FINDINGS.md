# Finding: macOS's built-in AirPlay Receiver is not capturable

**Date:** 2026-08-09
**Conclusion:** The "enable System Settings → AirPlay Receiver, then grab frames with
ScreenCaptureKit" approach does not work. macOS appears to deliberately protect the
AirPlay Receiver's rendered mirror content from screen capture, the same way DRM
video playback is protected. This is a system-level block, not a bug in this
prototype.

## Evidence

1. **ScreenCaptureKit (`SCStream`)**, capturing the display macOS was actively
   rendering the AirPlay mirror to (confirmed by the purple session-indicator icon
   appearing in the menu bar):
   - Produced only the ordinary desktop, or solid **black** frames, never the
     mirrored phone content.
   - The stream eventually died with
     `SCStreamErrorDomain Code=-3805 "Failed during stream due to application
     connection being interrupted"`.
2. **Native macOS screenshot** (Cmd+Shift+3/4) taken *while the user could visually
   see the phone mirrored on screen*: macOS itself refused, with
   **"Screenshot cannot be saved."**

(2) is the clean confirmation: this isn't a ScreenCaptureKit quirk, it's the OS
refusing to let *any* capture path (including its own first-party screenshot tool)
read that surface.

## Implication

This kills the "zero reverse-engineering, just use Apple's OS feature" plan for
`jit.airplay.receive~`. It also explains why ProPresenter's AirCast Receiver needs
its own installable plug-in rather than just toggling System Settings — they are
almost certainly terminating the AirPlay protocol themselves (own server / licensed
component), not compositing through macOS's protected receiver surface.

## Path forward being evaluated

Use a third-party AirPlay receiver app that implements its own protocol server
(e.g. AirServer, which has a built-in Syphon server and advertises multiple
simultaneous mirror sessions), and receive its output in Max via the existing
free `jit.gl.syphonclient` object (Syphon/Jitter package on GitHub) - potentially
no custom C code needed for the core pipeline. Open question: whether such apps
expose one Syphon server per connected device (needed for the multi-feed goal) or
one composited output. Needs a hands-on trial to confirm.
