// Smoke test for the Go c-archive bridge (third_party/doubletake/bridge).
//
// Drives the bridge exactly the way jit.airplay.send~ will -- discover, open,
// pair, start, push Annex-B H.264 -- but from plain C, so a failure here is
// unambiguously the bridge's and not the Max object's. Video comes from an
// ffmpeg pipe, matching the Go-side spike that validated the protocol.
//
// Build (see build_smoke.sh):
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

#include "libairplaysend.h"

static void on_status(long long session, int code, const char* message) {
    printf("[status] session=%lld code=%d: %s\n", session, code, message);
    fflush(stdout);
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

    printf("=== capability check ===\n");
    printf("supports video: %d, needs PIN: %d\n",
           AirPlaySupportsVideo(h), AirPlayNeedsPIN(h));

    if (AirPlaySupportsVideo(h) != 1) {
        fprintf(stderr, "receiver cannot take video (no FairPlay SAP bit)\n");
        AirPlayClose(h);
        return 1;
    }

    printf("=== pair ===\n");
    int rc = AirPlayPair(h, (char*)pin);
    if (rc == AIRPLAY_ERR_PINREQUIRED) {
        AirPlayStartPINDisplay(h);
        fprintf(stderr, "PIN required -- re-run: %s %s <code>\n", argv[0], host);
        AirPlayClose(h);
        return 3;
    }
    if (rc != AIRPLAY_OK) {
        fprintf(stderr, "pair failed: %d\n", rc);
        AirPlayClose(h);
        return 1;
    }

    // Prove credentials round-trip, so the Max object can skip PIN next time.
    char* creds = AirPlayGetCredentials(h);
    if (creds && strlen(creds) > 0) {
        printf("=== credentials (persist these) ===\n%.40s...\n", creds);
        AirPlayFreeString(creds);
    }

    printf("=== start (fairplay + setup mirror) ===\n");
    rc = AirPlayStart(h, 30, 8000, 0 /* no audio for this smoke test */);
    if (rc != AIRPLAY_OK) {
        fprintf(stderr, "AirPlayStart failed: %d\n", rc);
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
    size_t total = 0;
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), ff)) > 0) {
        int prc = AirPlayPushVideo(h, (char*)buf, (int)n);
        if (prc != AIRPLAY_OK) {
            fprintf(stderr, "AirPlayPushVideo failed: %d\n", prc);
            break;
        }
        total += n;
    }
    pclose(ff);

    printf("=== pushed %zu bytes of H.264 ===\n", total);
    printf("=== close ===\n");
    AirPlayClose(h);
    printf("=== DONE (visual check: test pattern should have appeared) ===\n");
    return 0;
}
