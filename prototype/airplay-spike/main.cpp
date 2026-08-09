// airplay-spike
//
// Standalone spike (no Max SDK involved yet): runs the vendored UxPlay
// `raop` protocol library as its own independent AirPlay mirroring target,
// decodes the delivered H.264 with VideoToolbox (not UxPlay's own
// GStreamer renderer, which we don't link at all), and dumps periodic PNG
// snapshots to prove real pixels flow end-to-end before any of this is
// wired into the actual jit.airplay.receive~ Max external.
//
// Usage:
//   ./airplay-spike [--name "jit.airplay spike"] [--duration 60] [--out ./captures]
//
// Then, on an iPhone/iPad on the same network: Control Center -> Screen
// Mirroring -> pick the advertised name above.

extern "C" {
#include "raop.h"
#include "dnssd.h"
#include "stream.h"
#include "logger.h"
}

#include <VideoToolbox/VideoToolbox.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <CoreFoundation/CoreFoundation.h>
#include <AudioToolbox/AudioToolbox.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if_dl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

std::string g_out_dir     = "./captures";
std::string g_server_name = "jit.airplay spike";
int         g_duration_s  = 60;

// ---------------------------------------------------------------------------
// A random, locally-administered MAC gives this process its own AirPlay
// device identity, distinct from the real machine's MAC and from any other
// simultaneously-running instance - iOS caches AirPlay targets by identity
// and will collide/misbehave if two receivers share one. Same algorithm as
// obs-airplay's random_mac() (airplay.cpp), which is itself the standard
// "locally administered, unicast" MAC construction (bits: multicast=0,
// local=1 in the first octet).
// ---------------------------------------------------------------------------
std::string random_mac() {
    char        str[3];
    int         octet = rand() % 64;
    octet             = (octet << 1) + 1; // local
    octet             = (octet << 1) + 0; // unicast
    std::snprintf(str, sizeof(str), "%02x", octet);
    std::string mac(str);
    for (int i = 1; i < 6; ++i) {
        mac += ':';
        octet = rand() % 256;
        std::snprintf(str, sizeof(str), "%02x", octet);
        mac += str;
    }
    return mac;
}

std::vector<char> parse_hw_addr(const std::string& str) {
    std::vector<char> hw_addr;
    for (size_t i = 0; i < str.length(); i += 3)
        hw_addr.push_back((char)std::strtol(str.substr(i, 2).c_str(), nullptr, 16));
    return hw_addr;
}

// ---------------------------------------------------------------------------
// PNG snapshot dump - CoreGraphics/ImageIO only, no AppKit/Cocoa needed.
// ---------------------------------------------------------------------------
void save_png(CVPixelBufferRef pixbuf, const std::string& path) {
    CVPixelBufferLockBaseAddress(pixbuf, kCVPixelBufferLock_ReadOnly);

    void*  base          = CVPixelBufferGetBaseAddress(pixbuf);
    size_t width         = CVPixelBufferGetWidth(pixbuf);
    size_t height        = CVPixelBufferGetHeight(pixbuf);
    size_t bytes_per_row = CVPixelBufferGetBytesPerRow(pixbuf);

    CGColorSpaceRef cs  = CGColorSpaceCreateDeviceRGB();
    // kCVPixelFormatType_32BGRA, byte order little -> matches
    // kCGBitmapByteOrder32Little + skip-first-alpha (we don't care about
    // AirPlay's alpha channel for this proof).
    CGContextRef ctx = CGBitmapContextCreate(base, width, height, 8, bytes_per_row, cs,
                                              kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef   image = ctx ? CGBitmapContextCreateImage(ctx) : nullptr;

    if (image) {
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(
            kCFAllocatorDefault, (const UInt8*)path.c_str(), (CFIndex)path.size(), false);
        CGImageDestinationRef dest = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, nullptr);
        if (dest) {
            CGImageDestinationAddImage(dest, image, nullptr);
            CGImageDestinationFinalize(dest);
            CFRelease(dest);
        }
        CFRelease(url);
        CGImageRelease(image);
    }
    if (ctx)
        CGContextRelease(ctx);
    CGColorSpaceRelease(cs);
    CVPixelBufferUnlockBaseAddress(pixbuf, kCVPixelBufferLock_ReadOnly);

    std::fprintf(stderr, "[video] wrote %s (%zux%zu)\n", path.c_str(), width, height);
}

// ---------------------------------------------------------------------------
// Annex-B NAL splitting. raop_rtp_mirror.c (see third_party/uxplay-raop)
// hands us a proper Annex-B byte stream: each NAL prefixed with a 4-byte
// 00 00 00 01 start code, with SPS+PPS (each with their own start code)
// prepended ahead of the next keyframe whenever they change.
// ---------------------------------------------------------------------------
struct NalUnit {
    const unsigned char* data;
    size_t                len;
    int                   type;
};

std::vector<NalUnit> split_annexb(const unsigned char* data, size_t len) {
    std::vector<NalUnit> nals;
    size_t                i = 0;
    auto is_start_code = [&](size_t p) {
        return p + 4 <= len && data[p] == 0 && data[p + 1] == 0 && data[p + 2] == 0 && data[p + 3] == 1;
    };

    while (i < len && !is_start_code(i))
        ++i; // tolerate leading junk, if any

    while (i < len) {
        i += 4; // skip start code
        size_t start = i;
        while (i < len && !is_start_code(i))
            ++i;
        size_t nal_len = i - start;
        if (nal_len > 0)
            nals.push_back({ data + start, nal_len, data[start] & 0x1F });
    }
    return nals;
}

// ---------------------------------------------------------------------------
// VideoToolbox decode state. All raop callbacks land on raop's own internal
// thread(s) - this is a spike, so we decode synchronously right there rather
// than hopping to another thread; the real Max external will need the
// mutex+queue<> handoff jit.rtmp.receive~ uses (see the Phase 1 plan).
// ---------------------------------------------------------------------------
struct VideoDecoder {
    VTDecompressionSessionRef   session     = nullptr;
    CMVideoFormatDescriptionRef format_desc = nullptr;
    std::vector<unsigned char>  sps, pps;
    long                        frame_count = 0;
    std::chrono::steady_clock::time_point last_snapshot {};

    void ensure_session(const unsigned char* sps_ptr, size_t sps_len, const unsigned char* pps_ptr, size_t pps_len) {
        bool changed = sps.size() != sps_len || pps.size() != pps_len
            || !std::equal(sps.begin(), sps.end(), sps_ptr) || !std::equal(pps.begin(), pps.end(), pps_ptr);
        if (!changed && session)
            return;

        sps.assign(sps_ptr, sps_ptr + sps_len);
        pps.assign(pps_ptr, pps_ptr + pps_len);

        const uint8_t* param_ptrs[2]  = { sps.data(), pps.data() };
        const size_t   param_sizes[2] = { sps.size(), pps.size() };

        if (format_desc) {
            CFRelease(format_desc);
            format_desc = nullptr;
        }
        OSStatus st = CMVideoFormatDescriptionCreateFromH264ParameterSets(
            kCFAllocatorDefault, 2, param_ptrs, param_sizes, 4, &format_desc);
        if (st != noErr) {
            std::fprintf(stderr, "[video] CMVideoFormatDescriptionCreateFromH264ParameterSets failed: %d\n", (int)st);
            return;
        }

        if (session) {
            VTDecompressionSessionInvalidate(session);
            CFRelease(session);
            session = nullptr;
        }

        CFMutableDictionaryRef dest_attrs = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        int32_t   pf     = kCVPixelFormatType_32BGRA;
        CFNumberRef pf_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pf);
        CFDictionarySetValue(dest_attrs, kCVPixelBufferPixelFormatTypeKey, pf_num);
        CFRelease(pf_num);

        VTDecompressionOutputCallbackRecord cb;
        cb.decompressionOutputCallback = &VideoDecoder::output_trampoline;
        cb.decompressionOutputRefCon   = this;

        st = VTDecompressionSessionCreate(kCFAllocatorDefault, format_desc, nullptr, dest_attrs, &cb, &session);
        CFRelease(dest_attrs);
        if (st != noErr) {
            std::fprintf(stderr, "[video] VTDecompressionSessionCreate failed: %d\n", (int)st);
            session = nullptr;
            return;
        }
        std::fprintf(stderr, "[video] decoder (re)created (sps=%zu pps=%zu bytes)\n", sps.size(), pps.size());
    }

    void decode(const std::vector<unsigned char>& avcc) {
        if (!session || avcc.empty())
            return;

        CMBlockBufferRef block = nullptr;
        OSStatus st = CMBlockBufferCreateWithMemoryBlock(
            kCFAllocatorDefault, nullptr, avcc.size(), kCFAllocatorDefault, nullptr, 0, avcc.size(), 0, &block);
        if (st != kCMBlockBufferNoErr || !block)
            return;
        CMBlockBufferReplaceDataBytes(avcc.data(), block, 0, avcc.size());

        CMSampleBufferRef sample = nullptr;
        size_t             sizes[1] = { avcc.size() };
        st = CMSampleBufferCreate(kCFAllocatorDefault, block, true, nullptr, nullptr, format_desc, 1, 0, nullptr, 1,
                                   sizes, &sample);
        CFRelease(block);
        if (st != noErr || !sample)
            return;

        VTDecodeInfoFlags flagOut = 0;
        VTDecompressionSessionDecodeFrame(session, sample, 0, nullptr, &flagOut);
        CFRelease(sample);
    }

    void handle_nals(const unsigned char* data, size_t len) {
        auto                  nals = split_annexb(data, len);
        const unsigned char*  sps_ptr = nullptr;
        size_t                sps_len = 0;
        const unsigned char*  pps_ptr = nullptr;
        size_t                pps_len = 0;
        std::vector<unsigned char> avcc;
        avcc.reserve(len + 16);

        for (auto& nal : nals) {
            if (nal.type == 7) {
                sps_ptr = nal.data;
                sps_len = nal.len;
                continue;
            }
            if (nal.type == 8) {
                pps_ptr = nal.data;
                pps_len = nal.len;
                continue;
            }
            uint32_t be_len = htonl((uint32_t)nal.len);
            const unsigned char* be_bytes = reinterpret_cast<const unsigned char*>(&be_len);
            avcc.insert(avcc.end(), be_bytes, be_bytes + 4);
            avcc.insert(avcc.end(), nal.data, nal.data + nal.len);
        }

        if (sps_ptr && pps_ptr)
            ensure_session(sps_ptr, sps_len, pps_ptr, pps_len);

        if (!avcc.empty())
            decode(avcc);
    }

    void on_frame(CVImageBufferRef image) {
        frame_count++;
        auto now = std::chrono::steady_clock::now();
        if (frame_count == 1 || now - last_snapshot >= std::chrono::seconds(2)) {
            last_snapshot = now;
            char path[512];
            std::snprintf(path, sizeof(path), "%s/frame-%06ld.png", g_out_dir.c_str(), frame_count);
            save_png((CVPixelBufferRef)image, path);
        }
        if (frame_count % 30 == 1)
            std::fprintf(stderr, "[video] frame #%ld (%zux%zu)\n", frame_count,
                          CVPixelBufferGetWidth((CVPixelBufferRef)image), CVPixelBufferGetHeight((CVPixelBufferRef)image));
    }

    static void output_trampoline(void* refcon, void* /*sourceFrameRefcon*/, OSStatus status, VTDecodeInfoFlags /*flags*/,
                                   CVImageBufferRef imageBuffer, CMTime /*pts*/, CMTime /*duration*/) {
        auto* self = static_cast<VideoDecoder*>(refcon);
        if (status != noErr || !imageBuffer) {
            std::fprintf(stderr, "[video] decode callback error: %d\n", (int)status);
            return;
        }
        self->on_frame(imageBuffer);
    }
};

VideoDecoder g_video;

std::atomic<long> g_audio_packets { 0 };

// ---------------------------------------------------------------------------
// Audio decode: AirPlay Screen Mirroring's audio track is AAC-ELD, 44100Hz
// stereo, 480 samples/frame (spf) - ct=8 in RAOP's terms. Confirmed against
// UxPlay's own GStreamer renderer (renderers/audio_renderer_gstreamer.c,
// not vendored here, but read directly from the scratch clone), which uses
// the exact same fixed AudioSpecificConfig magic-cookie bytes below
// ("codec_data=(buffer)f8e85000") for this format - so we don't need to
// derive or negotiate it ourselves.
// ---------------------------------------------------------------------------
namespace {

constexpr int kAudioSampleRate = 44100;
constexpr int kAudioChannels   = 2;
constexpr int kAudioSpf        = 480; // samples per AAC-ELD frame
const unsigned char kAacEldMagicCookie[4] = { 0xf8, 0xe8, 0x50, 0x00 };

struct AudioDecoder {
    AudioConverterRef converter = nullptr;
    std::mutex        mutex;
    std::vector<int16_t> pcm; // interleaved, accumulated for the whole run

    struct InputState {
        const unsigned char*         data;
        UInt32                        size;
        bool                          consumed;
        AudioStreamPacketDescription pd;
    };

    static OSStatus input_proc(AudioConverterRef /*conv*/, UInt32* ioNumberDataPackets, AudioBufferList* ioData,
                                AudioStreamPacketDescription** outPacketDescription, void* inUserData) {
        auto* st = static_cast<InputState*>(inUserData);
        if (st->consumed) {
            *ioNumberDataPackets           = 0;
            ioData->mBuffers[0].mData      = nullptr;
            ioData->mBuffers[0].mDataByteSize = 0;
            return noErr;
        }
        ioData->mNumberBuffers               = 1;
        ioData->mBuffers[0].mNumberChannels  = kAudioChannels;
        ioData->mBuffers[0].mData            = const_cast<unsigned char*>(st->data);
        ioData->mBuffers[0].mDataByteSize    = st->size;
        *ioNumberDataPackets                 = 1;
        if (outPacketDescription) {
            st->pd.mStartOffset            = 0;
            st->pd.mVariableFramesInPacket = 0;
            st->pd.mDataByteSize           = st->size;
            *outPacketDescription           = &st->pd;
        }
        st->consumed = true;
        return noErr;
    }

    bool ensure_converter() {
        if (converter)
            return true;

        AudioStreamBasicDescription in_asbd {};
        in_asbd.mFormatID         = kAudioFormatMPEG4AAC_ELD;
        in_asbd.mSampleRate       = kAudioSampleRate;
        in_asbd.mChannelsPerFrame = kAudioChannels;
        in_asbd.mFramesPerPacket  = kAudioSpf;

        AudioStreamBasicDescription out_asbd {};
        out_asbd.mFormatID         = kAudioFormatLinearPCM;
        out_asbd.mFormatFlags      = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
        out_asbd.mSampleRate       = kAudioSampleRate;
        out_asbd.mChannelsPerFrame = kAudioChannels;
        out_asbd.mBitsPerChannel   = 16;
        out_asbd.mBytesPerFrame    = kAudioChannels * sizeof(int16_t);
        out_asbd.mFramesPerPacket  = 1;
        out_asbd.mBytesPerPacket   = out_asbd.mBytesPerFrame;

        OSStatus st = AudioConverterNew(&in_asbd, &out_asbd, &converter);
        if (st != noErr) {
            std::fprintf(stderr, "[audio] AudioConverterNew failed: %d\n", (int)st);
            converter = nullptr;
            return false;
        }
        AudioConverterSetProperty(converter, kAudioConverterDecompressionMagicCookie, sizeof(kAacEldMagicCookie),
                                   kAacEldMagicCookie);
        std::fprintf(stderr, "[audio] decoder created (AAC-ELD %dHz %dch spf=%d)\n", kAudioSampleRate,
                      kAudioChannels, kAudioSpf);
        return true;
    }

    void decode(const unsigned char* data, size_t len) {
        if (len == 0 || !ensure_converter())
            return;

        // Each call here is one independent, self-contained AAC-ELD frame -
        // but AudioConverterFillComplexBuffer latches "no more input" (which
        // our input_proc signals once it's handed over its single packet)
        // as a quasi-EOF: without resetting, every call after the first
        // silently decodes 0 packets, no error. Reset before each call so
        // the converter treats every frame as a fresh, independent decode.
        AudioConverterReset(converter);

        InputState state { data, (UInt32)len, false, {} };

        int16_t     out_buf[kAudioSpf * kAudioChannels * 2]; // headroom
        AudioBufferList out_list;
        out_list.mNumberBuffers              = 1;
        out_list.mBuffers[0].mNumberChannels = kAudioChannels;
        out_list.mBuffers[0].mData           = out_buf;
        out_list.mBuffers[0].mDataByteSize   = (UInt32)sizeof(out_buf);

        UInt32   out_packets = kAudioSpf * 2;
        OSStatus st = AudioConverterFillComplexBuffer(converter, &AudioDecoder::input_proc, &state, &out_packets,
                                                        &out_list, nullptr);
        if (st != noErr) {
            std::fprintf(stderr, "[audio] decode error: %d\n", (int)st);
            return;
        }
        if (out_packets == 0)
            return;

        std::lock_guard<std::mutex> lock(mutex);
        int16_t* samples = static_cast<int16_t*>(out_list.mBuffers[0].mData);
        pcm.insert(pcm.end(), samples, samples + (size_t)out_packets * kAudioChannels);
    }

    void write_wav(const std::string& path) {
        std::lock_guard<std::mutex> lock(mutex);
        if (pcm.empty()) {
            std::fprintf(stderr, "[audio] no decoded samples - skipping WAV write\n");
            return;
        }
        FILE* f = std::fopen(path.c_str(), "wb");
        if (!f) {
            std::fprintf(stderr, "[audio] could not open %s for writing\n", path.c_str());
            return;
        }
        uint32_t data_bytes  = (uint32_t)(pcm.size() * sizeof(int16_t));
        uint32_t byte_rate   = kAudioSampleRate * kAudioChannels * sizeof(int16_t);
        uint16_t block_align = kAudioChannels * sizeof(int16_t);
        uint32_t riff_size   = 36 + data_bytes;
        uint32_t fmt_size    = 16;
        uint16_t audio_fmt   = 1; // PCM
        uint16_t bits        = 16;
        uint16_t channels    = kAudioChannels;
        uint32_t rate        = kAudioSampleRate;

        std::fwrite("RIFF", 1, 4, f);
        std::fwrite(&riff_size, 4, 1, f);
        std::fwrite("WAVE", 1, 4, f);
        std::fwrite("fmt ", 1, 4, f);
        std::fwrite(&fmt_size, 4, 1, f);
        std::fwrite(&audio_fmt, 2, 1, f);
        std::fwrite(&channels, 2, 1, f);
        std::fwrite(&rate, 4, 1, f);
        std::fwrite(&byte_rate, 4, 1, f);
        std::fwrite(&block_align, 2, 1, f);
        std::fwrite(&bits, 2, 1, f);
        std::fwrite("data", 1, 4, f);
        std::fwrite(&data_bytes, 4, 1, f);
        std::fwrite(pcm.data(), sizeof(int16_t), pcm.size(), f);
        std::fclose(f);

        double seconds = (double)pcm.size() / kAudioChannels / kAudioSampleRate;
        std::fprintf(stderr, "[audio] wrote %s (%.1fs, %zu samples/ch)\n", path.c_str(), seconds,
                      pcm.size() / kAudioChannels);
    }
};

AudioDecoder g_audio;

} // namespace

// ---------------------------------------------------------------------------
// raop callbacks
// ---------------------------------------------------------------------------
void cb_log(void* /*cls*/, int level, const char* msg) {
    std::fprintf(stderr, "[raop:%d] %s\n", level, msg);
}

void cb_conn_init(void* /*cls*/) {
    std::fprintf(stderr, "[conn] init\n");
}
void cb_conn_destroy(void* /*cls*/) {
    std::fprintf(stderr, "[conn] destroy\n");
}
void cb_conn_reset(void* /*cls*/, int timeouts, bool reset_video) {
    std::fprintf(stderr, "[conn] reset (timeouts=%d reset_video=%d)\n", timeouts, (int)reset_video);
}
void cb_conn_teardown(void* /*cls*/, bool* teardown_96, bool* teardown_110) {
    std::fprintf(stderr, "[conn] teardown\n");
    if (teardown_96)
        *teardown_96 = true;
    if (teardown_110)
        *teardown_110 = true;
}
void cb_audio_flush(void* /*cls*/) {
    std::fprintf(stderr, "[audio] flush\n");
}
void cb_video_flush(void* /*cls*/) {
    std::fprintf(stderr, "[video] flush\n");
}
void cb_audio_set_volume(void* /*cls*/, float volume) {
    std::fprintf(stderr, "[audio] set_volume %f\n", volume);
}
void cb_audio_set_metadata(void* /*cls*/, const void* /*buffer*/, int buflen) {
    std::fprintf(stderr, "[audio] set_metadata (%d bytes)\n", buflen);
}
void cb_audio_get_format(void* /*cls*/, unsigned char* ct, unsigned short* spf, bool* usingScreen, bool* isMedia,
                          uint64_t* audioFormat) {
    std::fprintf(stderr, "[audio] get_format\n");
    // Accept whatever raop proposes; we're only logging audio in this spike
    // (real decode is a follow-up milestone), not negotiating a specific codec.
    (void)ct;
    (void)spf;
    (void)usingScreen;
    (void)isMedia;
    (void)audioFormat;
}
void cb_video_report_size(void* /*cls*/, float* width_source, float* height_source, float* width, float* height) {
    std::fprintf(stderr, "[video] report_size src=%.0fx%.0f out=%.0fx%.0f\n", width_source ? *width_source : 0,
                  height_source ? *height_source : 0, width ? *width : 0, height ? *height : 0);
}

void cb_audio_process(void* /*cls*/, raop_ntp_t* /*ntp*/, audio_decode_struct* data) {
    long n = ++g_audio_packets;
    if (n % 100 == 1)
        std::fprintf(stderr, "[audio] packet #%ld (%d bytes)\n", n, data ? data->data_len : -1);
    if (data && data->data && data->data_len > 0)
        g_audio.decode(data->data, (size_t)data->data_len);
}

void cb_video_process(void* /*cls*/, raop_ntp_t* /*ntp*/, h264_decode_struct* data) {
    if (!data || !data->data || data->data_len <= 0)
        return;
    g_video.handle_nals(data->data, (size_t)data->data_len);
}

} // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--name" && i + 1 < argc)
            g_server_name = argv[++i];
        else if (arg == "--duration" && i + 1 < argc)
            g_duration_s = std::atoi(argv[++i]);
        else if (arg == "--out" && i + 1 < argc)
            g_out_dir = argv[++i];
    }

    system(("mkdir -p " + g_out_dir).c_str());

    srand((unsigned)time(nullptr));
    std::string mac_str = random_mac();
    auto        hw_addr = parse_hw_addr(mac_str);
    std::fprintf(stderr, "[main] name=\"%s\" mac=%s duration=%ds out=%s\n", g_server_name.c_str(), mac_str.c_str(),
                 g_duration_s, g_out_dir.c_str());

    raop_callbacks_t cbs;
    std::memset(&cbs, 0, sizeof(cbs));
    cbs.cls                 = nullptr;
    cbs.audio_process       = cb_audio_process;
    cbs.video_process       = cb_video_process;
    cbs.conn_init           = cb_conn_init;
    cbs.conn_destroy        = cb_conn_destroy;
    cbs.conn_reset          = cb_conn_reset;
    cbs.conn_teardown       = cb_conn_teardown;
    cbs.audio_flush         = cb_audio_flush;
    cbs.video_flush         = cb_video_flush;
    cbs.audio_set_volume    = cb_audio_set_volume;
    cbs.audio_set_metadata  = cb_audio_set_metadata;
    cbs.audio_get_format    = cb_audio_get_format;
    cbs.video_report_size   = cb_video_report_size;

    raop_t* raop = raop_init(1, &cbs);
    if (!raop) {
        std::fprintf(stderr, "[main] raop_init failed\n");
        return 1;
    }

    raop_set_log_callback(raop, cb_log, nullptr);
    raop_set_log_level(raop, RAOP_LOG_INFO);

    unsigned short tcp[3] = { 0, 0, 0 };
    unsigned short udp[3] = { 0, 0, 0 };
    raop_set_tcp_ports(raop, tcp);
    raop_set_udp_ports(raop, udp);

    unsigned short port = raop_get_port(raop);
    if (raop_start(raop, &port) < 0) {
        std::fprintf(stderr, "[main] raop_start failed\n");
        raop_destroy(raop);
        return 1;
    }
    raop_set_port(raop, port);

    int      dnssd_error = 0;
    dnssd_t* dnssd = dnssd_init(g_server_name.c_str(), (int)g_server_name.size(), hw_addr.data(), (int)hw_addr.size(),
                                 &dnssd_error);
    if (dnssd_error || !dnssd) {
        std::fprintf(stderr, "[main] dnssd_init failed (%d)\n", dnssd_error);
        raop_destroy(raop);
        return 1;
    }
    raop_set_dnssd(raop, dnssd);
    dnssd_register_raop(dnssd, port);

    unsigned short airplay_port = tcp[2] ? tcp[2] : (port != 65535 ? port + 1 : port - 1);
    dnssd_register_airplay(dnssd, airplay_port);

    std::fprintf(stderr, "[main] advertising \"%s\" (raop port %u, airplay port %u) - waiting %ds for a connection\n",
                 g_server_name.c_str(), port, airplay_port, g_duration_s);

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(g_duration_s);
    while (std::chrono::steady_clock::now() < deadline)
        usleep(200000);

    std::fprintf(stderr, "[main] done: %ld video frames decoded, %ld audio packets seen\n", g_video.frame_count,
                 g_audio_packets.load());
    g_audio.write_wav(g_out_dir + "/audio.wav");

    dnssd_unregister_raop(dnssd);
    dnssd_unregister_airplay(dnssd);
    dnssd_destroy(dnssd);
    raop_destroy(raop);
    return 0;
}
