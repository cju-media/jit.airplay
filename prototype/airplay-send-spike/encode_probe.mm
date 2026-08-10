// Isolates jit.airplay.send~'s video encode path from Max.
//
// The Apple TV accepted the session and played audio, then closed the data
// connection with "broken pipe" on a non-IDR frame -- i.e. it rejected the
// video. Audio working proves the handshake, FairPlay and transport are fine,
// so the suspect is the one component that had never been exercised: Jitter
// ARGB matrix -> CVPixelBuffer -> VideoToolbox -> Annex-B.
//
// This reproduces exactly that path against synthetic frames and writes the
// result to a file, so ffprobe can say whether the bitstream is well-formed
// independently of AirPlay. Keep the conversion code here byte-identical to
// the object's.
//
// Build:
//   clang++ -std=c++17 -ObjC++ -o encode_probe encode_probe.mm \
//     -framework VideoToolbox -framework CoreMedia -framework CoreVideo \
//     -framework CoreFoundation
// Run:
//   ./encode_probe /tmp/probe.h264 && ffprobe -v error -show_streams /tmp/probe.h264

#include <VideoToolbox/VideoToolbox.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>

static FILE*                g_out          = nullptr;
static int                  g_frames_out   = 0;
static int                  g_keyframes    = 0;
static int32_t              g_nal_len_size = -1;  // what VideoToolbox actually uses

// --- identical to the object's append_annexb -------------------------------
static void append_annexb(std::vector<uint8_t>& out, const uint8_t* avcc, size_t len) {
    static const uint8_t kStartCode[4] = { 0x00, 0x00, 0x00, 0x01 };
    size_t offset = 0;
    while (offset + 4 <= len) {
        uint32_t nal_len = ((uint32_t)avcc[offset] << 24) | ((uint32_t)avcc[offset + 1] << 16)
                         | ((uint32_t)avcc[offset + 2] << 8) | (uint32_t)avcc[offset + 3];
        offset += 4;
        if (nal_len == 0 || offset + nal_len > len)
            break;
        out.insert(out.end(), kStartCode, kStartCode + 4);
        out.insert(out.end(), avcc + offset, avcc + offset + nal_len);
        offset += nal_len;
    }
}
// ---------------------------------------------------------------------------

static void output_cb(void*, void*, OSStatus status, VTEncodeInfoFlags, CMSampleBufferRef sb) {
    if (status != noErr || !sb || !CMSampleBufferDataIsReady(sb))
        return;

    bool keyframe = true;
    if (CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sb, false)) {
        if (CFArrayGetCount(att) > 0) {
            auto d = (CFDictionaryRef)CFArrayGetValueAtIndex(att, 0);
            CFBooleanRef ns = nullptr;
            if (CFDictionaryGetValueIfPresent(d, kCMSampleAttachmentKey_NotSync, (const void**)&ns) && ns)
                keyframe = !CFBooleanGetValue(ns);
        }
    }

    std::vector<uint8_t> annexb;

    if (keyframe) {
        ++g_keyframes;
        CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sb);
        size_t count = 0;
        int32_t nal_len_size = 0;
        if (fmt && CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                       fmt, 0, nullptr, nullptr, &count, &nal_len_size) == noErr) {
            g_nal_len_size = nal_len_size;
            static const uint8_t kStartCode[4] = { 0x00, 0x00, 0x00, 0x01 };
            for (size_t i = 0; i < count; ++i) {
                const uint8_t* ps = nullptr;
                size_t ps_len = 0;
                if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                        fmt, i, &ps, &ps_len, nullptr, nullptr) == noErr && ps) {
                    annexb.insert(annexb.end(), kStartCode, kStartCode + 4);
                    annexb.insert(annexb.end(), ps, ps + ps_len);
                    printf("  [ps %zu] len=%zu nal_type=%d\n", i, ps_len, ps[0] & 0x1F);
                }
            }
        }
    }

    if (CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb)) {
        size_t total = 0;
        char*  data  = nullptr;
        if (CMBlockBufferGetDataPointer(bb, 0, nullptr, &total, &data) == kCMBlockBufferNoErr && data)
            append_annexb(annexb, (const uint8_t*)data, total);
    }

    if (!annexb.empty()) {
        fwrite(annexb.data(), 1, annexb.size(), g_out);
        ++g_frames_out;
        if (g_frames_out <= 3) {
            printf("  frame %d: %s, %zu bytes, first 8: %02x %02x %02x %02x %02x %02x %02x %02x\n",
                   g_frames_out, keyframe ? "IDR" : "non-IDR", annexb.size(),
                   annexb[0], annexb[1], annexb[2], annexb[3],
                   annexb[4], annexb[5], annexb[6], annexb[7]);
        }
    }
}

int main(int argc, char** argv) {
    const char* path = (argc > 1) ? argv[1] : "/tmp/probe.h264";
    const int W = 1280, H = 720, FPS = 30, N = 90;

    g_out = fopen(path, "wb");
    if (!g_out) { fprintf(stderr, "cannot open %s\n", path); return 1; }

    CFMutableDictionaryRef src = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    int32_t pf = kCVPixelFormatType_32BGRA;
    CFNumberRef pfn = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pf);
    CFDictionarySetValue(src, kCVPixelBufferPixelFormatTypeKey, pfn);
    CFRelease(pfn);

    VTCompressionSessionRef enc = nullptr;
    OSStatus st = VTCompressionSessionCreate(kCFAllocatorDefault, W, H, kCMVideoCodecType_H264,
                                             nullptr, src, nullptr, &output_cb, nullptr, &enc);
    CFRelease(src);
    if (st != noErr || !enc) { fprintf(stderr, "VTCompressionSessionCreate failed: %d\n", (int)st); return 1; }

    VTSessionSetProperty(enc, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_Baseline_AutoLevel);
    int32_t bps = 8000 * 1000;
    CFNumberRef b = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &bps);
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_AverageBitRate, b);
    CFRelease(b);
    int32_t kfi = FPS;
    CFNumberRef k = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &kfi);
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_MaxKeyFrameInterval, k);
    CFRelease(k);
    VTCompressionSessionPrepareToEncodeFrames(enc);

    // Pixel pool built the same way the object builds it.
    CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    pfn = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pf);
    CFDictionarySetValue(attrs, kCVPixelBufferPixelFormatTypeKey, pfn); CFRelease(pfn);
    int32_t w32 = W, h32 = H;
    CFNumberRef wn = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &w32);
    CFDictionarySetValue(attrs, kCVPixelBufferWidthKey, wn); CFRelease(wn);
    CFNumberRef hn = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &h32);
    CFDictionarySetValue(attrs, kCVPixelBufferHeightKey, hn); CFRelease(hn);

    CVPixelBufferPoolRef pool = nullptr;
    if (CVPixelBufferPoolCreate(kCFAllocatorDefault, nullptr, attrs, &pool) != kCVReturnSuccess) {
        fprintf(stderr, "pool create failed\n"); return 1;
    }
    CFRelease(attrs);

    // Synthetic "Jitter" ARGB matrix: a moving vertical bar, so a decode that
    // silently produces a static or garbage image is still obvious.
    std::vector<uint8_t> matrix((size_t)W * H * 4);

    for (int f = 0; f < N; ++f) {
        int bar = (f * 13) % W;
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                uint8_t* p = &matrix[((size_t)y * W + x) * 4];
                bool on = (x >= bar && x < bar + 80);
                p[0] = 255;                       // A
                p[1] = on ? 255 : (uint8_t)(x * 255 / W);  // R
                p[2] = on ? 255 : (uint8_t)(y * 255 / H);  // G
                p[3] = on ? 255 : 64;             // B
            }
        }

        CVPixelBufferRef pb = nullptr;
        if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb) != kCVReturnSuccess) break;
        CVPixelBufferLockBaseAddress(pb, 0);
        auto* dst_base = (uint8_t*)CVPixelBufferGetBaseAddress(pb);
        size_t dst_stride = CVPixelBufferGetBytesPerRow(pb);
        size_t src_stride = (size_t)W * 4;
        for (int y = 0; y < H; ++y) {
            const uint8_t* s_row = matrix.data() + y * src_stride;
            uint8_t*       d_row = dst_base + (size_t)y * dst_stride;
            for (int x = 0; x < W; ++x) {
                const uint8_t* s = s_row + x * 4;
                uint8_t*       d = d_row + x * 4;
                d[0] = s[3]; d[1] = s[2]; d[2] = s[1]; d[3] = s[0];  // ARGB -> BGRA
            }
        }
        CVPixelBufferUnlockBaseAddress(pb, 0);

        CMTime pts = CMTimeMake(f, FPS);
        VTCompressionSessionEncodeFrame(enc, pb, pts, kCMTimeInvalid, nullptr, nullptr, nullptr);
        CVPixelBufferRelease(pb);
    }

    VTCompressionSessionCompleteFrames(enc, kCMTimeInvalid);
    VTCompressionSessionInvalidate(enc);
    CFRelease(enc);
    CVPixelBufferPoolRelease(pool);
    fclose(g_out);

    printf("wrote %s: %d frames (%d keyframes), VideoToolbox NAL length size = %d\n",
           path, g_frames_out, g_keyframes, g_nal_len_size);
    if (g_nal_len_size != 4)
        printf("  *** NAL length size is NOT 4 -- append_annexb assumes 4 and is WRONG ***\n");
    return 0;
}
