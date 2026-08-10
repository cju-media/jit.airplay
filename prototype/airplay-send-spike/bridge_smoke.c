// Smoke test for the Go c-archive bridge (third_party/doubletake/bridge).
//
// Drives the bridge the way jit.airplay.send~ does -- discover, open, pair,
// start, push Annex-B H.264 -- but from plain C, so a failure here is
// unambiguously the bridge's and not the Max object's. Video comes from an
// ffmpeg pipe, matching the Go-side spike that validated the protocol.
//
// The bridge API is fully asynchronous (every network operation returns
// immediately and reports through the status callback), because its real
// caller is a Max external whose main thread must never block. This test
// therefore mirrors the object's own structure: fire an operation, then wait
// for the corresponding event. It is deliberately not a synchronous wrapper --
// waiting the way the object waits is part of what is being tested.
//
// Build (from this directory):
//   clang -o bridge_smoke bridge_smoke.c ../../build-go/libairplaysend.a \
//         -I../../build-go -framework CoreFoundation -framework Security \
//         -lresolv
//
// Run:
//   ./bridge_smoke <host> [pin]

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>

#include "libairplaysend.h"

static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cond  = PTHREAD_COND_INITIALIZER;
static int             g_last_event = 0;

static void on_status(long long session, int code, const char* message) {
    printf("[event %d] session=%lld: %s\n", code, session, message);
    fflush(stdout);
    pthread_mutex_lock(&g_mutex);
    g_last_event = code;
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_mutex);
}

// Waits up to timeout_sec for one of two events. Returns the event seen, or 0
// on timeout.
static int wait_event(int want_a, int want_b, int timeout_sec) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += timeout_sec;

    int seen = 0;
    pthread_mutex_lock(&g_mutex);
    for (;;) {
        if (g_last_event == want_a || g_last_event == want_b) {
            seen = g_last_event;
            g_last_event = 0;
            break;
        }
        if (pthread_cond_timedwait(&g_cond, &g_mutex, &deadline) != 0)
            break;  // timed out
    }
    pthread_mutex_unlock(&g_mutex);
    return seen;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <host> [pin]\n", argv[0]);
        return 2;
    }
    const char* host = argv[1];
    const char* pin = (argc > 2) ? argv[2] : "";

    AirPlaySetStatusCallback(on_status);

    printf("=== discover (2s) ===\n");
    char* devices = AirPlayDiscover(2000);
    if (devices) {
        printf("%s", devices);
        AirPlayFreeString(devices);
    }

    printf("=== open %s ===\n", host);
    long long h = AirPlayOpen((char*)host, 7000);
    if (h <= 0) {
        fprintf(stderr, "AirPlayOpen failed: %lld\n", h);
        return 1;
    }
    AirPlayBeginOpen(h);

    if (wait_event(AIRPLAY_EVT_OPENED, AIRPLAY_EVT_OPEN_FAILED, 20) != AIRPLAY_EVT_OPENED) {
        fprintf(stderr, "could not open session\n");
        AirPlayClose(h);
        return 1;
    }

    printf("=== capability check ===\n");
    printf("supports video: %d, needs PIN: %d\n",
           AirPlaySupportsVideo(h), AirPlayNeedsPIN(h));
    if (AirPlaySupportsVideo(h) != 1) {
        fprintf(stderr, "receiver cannot take video\n");
        AirPlayClose(h);
        return 1;
    }

    printf("=== pair ===\n");
    AirPlayPair(h, (char*)pin);
    int ev = wait_event(AIRPLAY_EVT_PAIRED, AIRPLAY_EVT_PIN_NEEDED, 30);
    if (ev == AIRPLAY_EVT_PIN_NEEDED) {
        AirPlayStartPINDisplay(h);
        wait_event(AIRPLAY_EVT_PIN_SHOWN, AIRPLAY_EVT_PAIR_FAILED, 15);
        fprintf(stderr, "PIN required -- re-run: %s %s <code>\n", argv[0], host);
        AirPlayClose(h);
        return 3;
    }
    if (ev != AIRPLAY_EVT_PAIRED) {
        fprintf(stderr, "pairing failed or timed out\n");
        AirPlayClose(h);
        return 1;
    }

    char* creds = AirPlayGetCredentials(h);
    if (creds && strlen(creds) > 0) {
        printf("=== credentials (persist these) ===\n%.40s...\n", creds);
        AirPlayFreeString(creds);
    }

    printf("=== start (fairplay + setup mirror) ===\n");
    AirPlayStart(h, 30, 8000, 0 /* no audio in this smoke test */);
    if (wait_event(AIRPLAY_EVT_STARTED, AIRPLAY_EVT_START_FAILED, 45) != AIRPLAY_EVT_STARTED) {
        fprintf(stderr, "could not start streaming\n");
        AirPlayClose(h);
        return 1;
    }

    printf("=== pushing H.264 for ~20s ===\n");
    FILE* ff = popen(
        "ffmpeg -hide_banner -loglevel error -re -f lavfi "
        "-i testsrc=size=1280x720:rate=30 -c:v libx264 -profile:v baseline "
        "-preset ultrafast -tune zerolatency -pix_fmt yuv420p -g 30 -bf 0 "
        "-t 20 -f h264 -", "r");
    if (!ff) {
        fprintf(stderr, "failed to start ffmpeg\n");
        AirPlayClose(h);
        return 1;
    }

    unsigned char buf[32768];
    size_t total = 0, dropped = 0, n;
    while ((n = fread(buf, 1, sizeof(buf), ff)) > 0) {
        if (AirPlayPushVideo(h, (char*)buf, (int)n) == AIRPLAY_OK)
            total += n;
        else
            dropped += n;   // buffer full or session gone; never blocks
    }
    pclose(ff);

    printf("=== pushed %zu bytes (%zu dropped) ===\n", total, dropped);
    printf("=== close ===\n");
    AirPlayClose(h);
    printf("=== DONE (visual check: test pattern should have appeared) ===\n");
    return 0;
}
