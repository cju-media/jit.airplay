/// @file
/// jit.airplay.receive~ - runs its own AirPlay mirroring receiver (a
/// vendored copy of UxPlay's `raop` protocol library - NOT macOS's built-in
/// AirPlay Receiver, which is confirmed capture-protected at the OS level,
/// see ../../prototype/scap-poc/FINDINGS.md) and outputs the received video
/// as a Jitter matrix and audio as a multichannel MSP signal.
///
/// Each instance advertises itself as its own independent AirPlay target
/// (a randomly-generated device identity + dynamically-assigned ports), so
/// multiple instances in one patch each receive a separate simultaneous
/// AirPlay connection - proven working in
/// ../../prototype/airplay-spike/FINDINGS.md, which this object's video/
/// audio decode pipeline is ported directly from.
///
/// Threading model (mirrors jit.rtmp.receive~'s design):
///  - raop's own internal threads call our video_process/audio_process
///    callbacks; VideoToolbox's decoder callback may fire on yet another
///    thread of its own.
///  - Video: the decoder-side callback converts BGRA -> Jitter's ARGB
///    ordering directly into a mutex-guarded "latest frame" buffer, then
///    nudges a c74::min::queue<> (qelem) to do the actual jit_matrix
///    alloc/resize/commit/output on Max's main thread (Jitter object calls
///    must happen there).
///  - Audio: a lock-free SPSC ring buffer decouples the decode callback
///    from Max's real-time audio thread, which drains it every DSP vector.

extern "C" {
#include "raop.h"
#include "dnssd.h"
#include "stream.h"
#include "logger.h"
}

#include <VideoToolbox/VideoToolbox.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <fdk-aac/aacdecoder_lib.h>

#include "c74_min.h"

#include <algorithm>
#include <cmath>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <array>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if_dl.h>
#include <sys/socket.h>

using namespace c74::min;

namespace {

// Generous cap on the outlet's channel count, same rationale as
// jit.rtmp.receive~: the ring buffer is sized against this fixed constant
// rather than the currently-configured channel count so changing the
// @channels attribute never needs to resize/reallocate its storage.
constexpr int kMaxAudioChannels = 16;
// Sized to bound worst-case latency (~340ms @48kHz), not for jitter
// tolerance alone. write() only drops the oldest audio once the ring is
// completely full, so a larger capacity just means a slow producer/
// consumer rate mismatch can silently balloon latency for that much longer
// before catching up - which is exactly what "audio (and video) are very
// delayed" turned out to be. This bounds it, but doesn't fix a persistent
// mismatch at the source (that would need real drift correction - nudging
// the resample ratio based on ring fullness - which this scaffold doesn't
// do yet).
constexpr int kRingCapacityPow2 = 1 << 14;
constexpr int kRingMask         = kRingCapacityPow2 - 1;

// AirPlay Screen Mirroring's audio track is always AAC-ELD, 44100Hz,
// stereo, 480 samples/frame (ct=8 in RAOP's terms) - confirmed empirically
// in ../../prototype/airplay-spike/FINDINGS.md. The magic-cookie bytes
// below are the fixed AAC-ELD AudioSpecificConfig UxPlay's own GStreamer
// renderer uses for this exact format (renderers/audio_renderer_gstreamer.c
// in the upstream UxPlay tree, not vendored here since it's GStreamer-only).
constexpr int         kAudioSampleRate     = 44100;
constexpr int         kAudioSourceChannels = 2;
constexpr int         kAudioSpf            = 480;
const unsigned char   kAacEldMagicCookie[4] = { 0xf8, 0xe8, 0x50, 0x00 };

// ---------------------------------------------------------------------------
// Lock-free single-producer/single-consumer ring buffer for interleaved
// multichannel audio (doubles), fixed at a kMaxAudioChannels stride.
// Producer = raop's audio callback thread. Consumer = Max's audio thread.
// Identical in shape to jit.rtmp.receive~'s audio_ring.
// ---------------------------------------------------------------------------
class audio_ring {
public:
    audio_ring() { m_data.resize((size_t)kRingCapacityPow2 * kMaxAudioChannels, 0.0); }

    void write(const double* interleaved, size_t frame_count, int channel_count) {
        size_t w = m_write.load(std::memory_order_relaxed);
        size_t r = m_read.load(std::memory_order_acquire);
        size_t free_frames = kRingCapacityPow2 - (w - r);

        if (frame_count > free_frames) {
            size_t drop = frame_count - free_frames;
            m_read.store(r + drop, std::memory_order_release);
        }

        for (size_t i = 0; i < frame_count; ++i) {
            size_t  idx = (w + i) & kRingMask;
            double* dst = &m_data[(size_t)idx * kMaxAudioChannels];
            for (int c = 0; c < channel_count; ++c)
                dst[c] = interleaved[(size_t)i * channel_count + c];
        }
        m_write.store(w + frame_count, std::memory_order_release);
    }

    size_t available_frames() const {
        size_t w = m_write.load(std::memory_order_acquire);
        size_t r = m_read.load(std::memory_order_relaxed);
        return w - r;
    }

    size_t read(double* const* out, int out_count, size_t frame_count) {
        size_t avail = available_frames();
        size_t n     = std::min(avail, frame_count);
        size_t r     = m_read.load(std::memory_order_relaxed);

        for (size_t i = 0; i < n; ++i) {
            size_t        idx = (r + i) & kRingMask;
            const double* src = &m_data[(size_t)idx * kMaxAudioChannels];
            for (int c = 0; c < out_count; ++c)
                out[c][i] = src[c];
        }
        m_read.store(r + n, std::memory_order_release);
        return n;
    }

private:
    std::vector<double> m_data;
    std::atomic<size_t> m_read { 0 };
    std::atomic<size_t> m_write { 0 };
};

// ---------------------------------------------------------------------------
// Streaming linear-interpolation resampler, fed one small block at a time
// (fixed 480-frame AAC-ELD frames) across many separate calls. Deliberately
// not AudioConverter's built-in sample rate conversion: that applies
// priming/edge effects at the start and end of every single
// FillComplexBuffer call (even without an explicit reset), so feeding it
// ~11ms chunks one call at a time - which is what continuous AAC-ELD
// decode requires - produced an audible crunch/artifact at every chunk
// boundary. This carries its own continuity (a fractional phase
// accumulator + the last frame of the previous block) explicitly across
// calls instead, so there's no hidden per-call boundary effect. Plain
// linear interpolation is lower quality than a proper polyphase/sinc
// resampler (some high-frequency aliasing), but for monitoring audio in a
// Max patch that's a reasonable trade against actual audible artifacts.
// ---------------------------------------------------------------------------
class linear_resampler {
public:
    void reset() {
        m_has_prev = false;
        m_phase    = -1.0;
    }

    // `in` is interleaved `channels`-channel float audio at src_rate;
    // resampled output (interleaved doubles at dst_rate) is appended to `out`.
    void process(const float* in, size_t in_frames, int channels, double src_rate, double dst_rate,
                 std::vector<double>& out) {
        if (in_frames == 0 || channels <= 0)
            return;

        if (!m_has_prev) {
            m_prev_frame.assign(in, in + channels);
            m_has_prev = true;
            m_phase    = -1.0;
        }

        double step = src_rate / dst_rate; // source samples advanced per output sample
        double pos  = m_phase;

        while (pos < (double)in_frames - 1.0) {
            double floor_pos = std::floor(pos);
            long   i0        = (long)floor_pos;
            long   i1        = i0 + 1;
            double frac      = pos - floor_pos;

            for (int c = 0; c < channels; ++c) {
                float s0 = (i0 < 0) ? m_prev_frame[c] : in[(size_t)i0 * channels + c];
                float s1 = (i1 < 0) ? m_prev_frame[c] : in[(size_t)i1 * channels + c];
                out.push_back(s0 + (s1 - s0) * frac);
            }
            pos += step;
        }

        m_phase = pos - ((double)in_frames - 1.0);
        m_prev_frame.assign(in + (in_frames - 1) * channels, in + in_frames * channels);
    }

private:
    bool               m_has_prev = false;
    double             m_phase    = -1.0;
    std::vector<float> m_prev_frame;
};

// ---------------------------------------------------------------------------
// Deferred status/error messages, from raop's threads to Max's main thread
// (drained via a queue<>, same idiom as jit.rtmp.receive~).
// ---------------------------------------------------------------------------
class status_mailbox {
public:
    void post(std::string msg) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pending.push_back(std::move(msg));
    }

    std::vector<std::string> drain() {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::vector<std::string> out;
        out.swap(m_pending);
        return out;
    }

private:
    std::mutex               m_mutex;
    std::vector<std::string> m_pending;
};

// ---------------------------------------------------------------------------
// AirPlay device identity helpers. Multiple simultaneous instances need
// distinct identities - iOS caches AirPlay targets by device MAC and will
// collide/misbehave if two receivers on the same Mac share one (same
// finding obs-airplay's own code and comments rely on).
// ---------------------------------------------------------------------------
std::string find_system_mac() {
    std::string  mac;
    struct ifaddrs* ifap = nullptr;
    if (getifaddrs(&ifap) == 0) {
        for (auto* p = ifap; p; p = p->ifa_next) {
            if (!p->ifa_addr || p->ifa_addr->sa_family != AF_LINK)
                continue;
            auto*         ptr = (unsigned char*)LLADDR((struct sockaddr_dl*)p->ifa_addr);
            unsigned char octet[6];
            int           non_zero = 0;
            for (int i = 0; i < 6; ++i) {
                octet[i] = ptr[i];
                if (octet[i])
                    ++non_zero;
            }
            if (non_zero) {
                char buf[3];
                mac.clear();
                for (int i = 0; i < 6; ++i) {
                    std::snprintf(buf, sizeof(buf), "%02x", octet[i]);
                    mac += buf;
                    if (i < 5)
                        mac += ':';
                }
                break;
            }
        }
    }
    if (ifap)
        freeifaddrs(ifap);
    return mac;
}

std::string make_random_mac() {
    char str[3];
    int  octet = rand() % 64;
    octet       = (octet << 1) + 1; // locally administered
    octet       = (octet << 1) + 0; // unicast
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
    std::vector<char> hw;
    for (size_t i = 0; i < str.length(); i += 3)
        hw.push_back((char)std::strtol(str.substr(i, 2).c_str(), nullptr, 16));
    return hw;
}

// ---------------------------------------------------------------------------
// Annex-B NAL splitting - raop_rtp_mirror.c hands us a proper Annex-B byte
// stream (4-byte 00 00 00 01 start codes), SPS+PPS prepended ahead of the
// next keyframe whenever they change.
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
        ++i;
    while (i < len) {
        i += 4;
        size_t start = i;
        while (i < len && !is_start_code(i))
            ++i;
        size_t nal_len = i - start;
        if (nal_len > 0)
            nals.push_back({ data + start, nal_len, data[start] & 0x1F });
    }
    return nals;
}

} // namespace

class jit_airplay_receive;

namespace {
// Raw Max C-level trampoline for "multichanneloutputs" - see
// jit_airplay_receive::maxclass_setup below for why min-api's higher-level
// message<>/attribute<> DSL can't express this (same escape hatch
// jit.rtmp.receive~ uses, and the same mechanism the C SDK's own
// mc.pack~/mc.rotate~ use).
long jit_airplay_receive_multichanneloutputs(c74::max::t_object* x, long index);
} // namespace

class jit_airplay_receive : public object<jit_airplay_receive>, public vector_operator<> {
public:
    MIN_DESCRIPTION { "Receive an AirPlay mirroring stream as a Jitter matrix + MSP audio." };
    MIN_TAGS { "audio, video, streaming, airplay" };
    MIN_AUTHOR { "Cameron Johnston" };
    MIN_RELATED { "jit.rtmp.receive~, jit.grab" };

    inlet<>  in_messages { this, "(anything) start / stop" };
    outlet<> out_matrix  { this, "(jit_matrix) decoded video frame", "jit_matrix" };
    outlet<> out_audio   { this, "(multichannelsignal) decoded audio", "multichannelsignal" };
    outlet<> out_status  { this, "(anything) status / error messages" };

    jit_airplay_receive(const atoms& args = {}) {
        if (!args.empty())
            server_name = args[0];

        // Mix in the instance address and a process-wide counter so
        // instances constructed back-to-back (the common case: a patch
        // with several of these objects loading together) don't seed
        // rand() with the same value and generate the same "random" MAC -
        // that would defeat the whole point of per-instance identities.
        static std::atomic<uint32_t> mac_seed_counter { 0 };
        unsigned seed = (unsigned)std::chrono::steady_clock::now().time_since_epoch().count();
        seed ^= (unsigned)(uintptr_t)this;
        seed ^= mac_seed_counter.fetch_add(1) * 2654435761u;
        srand(seed);

        m_status_queue_ptr = std::make_unique<queue<>>(this, MIN_FUNCTION {
            drain_status();
            return atoms {};
        });
        // Nudged once per decoded video frame; coalesces automatically if
        // frames arrive faster than the main thread services it.
        m_video_queue_ptr = std::make_unique<queue<>>(this, MIN_FUNCTION {
            emit_video_frame();
            return atoms {};
        });
    }

    ~jit_airplay_receive() {
        stop_server();
    }

    // -----------------------------------------------------------------
    // Attributes
    // -----------------------------------------------------------------
    attribute<symbol> server_name { this, "name", "jit.airplay",
        description {
            "AirPlay name this instance advertises. Give each simultaneously-running instance a "
            "distinct name so they're distinguishable in the AirPlay picker."
        }
    };

    attribute<bool> random_mac { this, "random_mac", true,
        description {
            "Advertise under a randomly-generated device identity instead of this Mac's real MAC. "
            "Required for running multiple instances at once - iOS caches AirPlay targets by identity "
            "and multiple receivers sharing one will collide (confirmed empirically; see "
            "prototype/airplay-spike/FINDINGS.md)."
        }
    };

    attribute<int, threadsafe::no, limit::clamp> channels { this, "channels", 2,
        range { 1, kMaxAudioChannels },
        description {
            "Number of channels on the multichannel audio outlet. AirPlay mirroring audio is always "
            "stereo at the source; requesting more just silence-pads the extra channels."
        }
    };

    // -----------------------------------------------------------------
    // Raw Max class method - see jit_airplay_receive_multichanneloutputs
    // below.
    // -----------------------------------------------------------------
    message<> maxclass_setup { this, "maxclass_setup",
        MIN_FUNCTION {
            c74::max::t_class* c = args[0];
            c74::max::class_addmethod(c, (c74::max::method)jit_airplay_receive_multichanneloutputs,
                                       "multichanneloutputs", c74::max::A_CANT, 0);
            return {};
        }
    };

    int output_channels() const { return channels; }

    // -----------------------------------------------------------------
    // Messages
    // -----------------------------------------------------------------
    message<> start { this, "start", "Start advertising and accept an AirPlay connection.",
        MIN_FUNCTION {
            start_server();
            return {};
        }
    };

    message<> stop { this, "stop", "Stop the AirPlay server.",
        MIN_FUNCTION {
            stop_server();
            return {};
        }
    };

    // -----------------------------------------------------------------
    // MSP perform routine - identical shape to jit.rtmp.receive~'s.
    // -----------------------------------------------------------------
    void operator()(audio_bundle input, audio_bundle output) {
        (void)input;
        // Keep the target rate fresh for handle_audio_packet() (raop's audio
        // thread) to read - see m_target_samplerate's declaration for why
        // decoding straight to a fixed 44100Hz and never resampling was a
        // bug (audio played back pitch-shifted whenever Max's driver wasn't
        // also 44100Hz).
        m_target_samplerate.store(this->samplerate(), std::memory_order_relaxed);

        long frame_count = output.frame_count();
        int  chan_count  = (int)std::min<long>(output.channel_count(), kMaxAudioChannels);
        if (chan_count < 1 || frame_count <= 0)
            return;

        double* chans[kMaxAudioChannels];
        for (int c = 0; c < chan_count; ++c)
            chans[c] = output.samples(c);

        size_t got = m_audio_ring.read(chans, chan_count, (size_t)frame_count);
        for (int c = 0; c < chan_count; ++c)
            for (size_t i = got; i < (size_t)frame_count; ++i)
                chans[c][i] = 0.0;
    }

private:
    // ===================================================================
    // Server lifecycle
    // ===================================================================
    void start_server() {
        if (m_raop) {
            post_status("already started");
            return;
        }

        // Seed with whatever Max's DSP chain is running at right now (may
        // be 0/stale if DSP isn't on yet - operator() keeps this current
        // once it is; see handle_audio_packet()/ensure_audio_converter()).
        double sr = this->samplerate();
        if (sr > 0)
            m_target_samplerate.store(sr, std::memory_order_relaxed);

        raop_callbacks_t cbs;
        std::memset(&cbs, 0, sizeof(cbs));
        cbs.cls                = this;
        cbs.audio_process      = &jit_airplay_receive::cb_audio_process;
        cbs.video_process      = &jit_airplay_receive::cb_video_process;
        cbs.conn_init          = &jit_airplay_receive::cb_conn_init;
        cbs.conn_destroy       = &jit_airplay_receive::cb_conn_destroy;
        cbs.conn_reset         = &jit_airplay_receive::cb_conn_reset;
        cbs.conn_teardown      = &jit_airplay_receive::cb_conn_teardown;
        cbs.audio_flush        = &jit_airplay_receive::cb_audio_flush;
        cbs.video_flush        = &jit_airplay_receive::cb_video_flush;
        cbs.audio_set_volume   = &jit_airplay_receive::cb_audio_set_volume;
        cbs.audio_set_metadata = &jit_airplay_receive::cb_audio_set_metadata;
        cbs.audio_get_format   = &jit_airplay_receive::cb_audio_get_format;
        cbs.video_report_size  = &jit_airplay_receive::cb_video_report_size;

        m_raop = raop_init(1, &cbs);
        if (!m_raop) {
            post_status("error could not initialize raop server");
            return;
        }

        raop_set_log_callback(m_raop, &jit_airplay_receive::cb_log, this);
        raop_set_log_level(m_raop, RAOP_LOG_INFO);

        unsigned short tcp[3] = { 0, 0, 0 };
        unsigned short udp[3] = { 0, 0, 0 };
        raop_set_tcp_ports(m_raop, tcp);
        raop_set_udp_ports(m_raop, udp);

        // NOTE: httpd_start() (what raop_start ultimately calls) returns 1
        // on success, not 0 - see prototype/airplay-spike/FINDINGS.md for
        // the bug this caught the first time around.
        unsigned short port = raop_get_port(m_raop);
        if (raop_start(m_raop, &port) < 0) {
            post_status("error raop_start failed");
            raop_destroy(m_raop);
            m_raop = nullptr;
            return;
        }
        raop_set_port(m_raop, port);

        symbol      name_sym = server_name;
        std::string name     = name_sym.c_str()[0] ? name_sym.c_str() : "jit.airplay";
        bool        use_random = random_mac;
        std::string mac_str  = use_random ? make_random_mac() : find_system_mac();
        if (mac_str.empty())
            mac_str = make_random_mac();
        auto hw_addr = parse_hw_addr(mac_str);

        int dnssd_error = 0;
        m_dnssd = dnssd_init(name.c_str(), (int)name.size(), hw_addr.data(), (int)hw_addr.size(), &dnssd_error);
        if (dnssd_error || !m_dnssd) {
            post_status("error dnssd_init failed");
            raop_destroy(m_raop);
            m_raop = nullptr;
            return;
        }
        raop_set_dnssd(m_raop, m_dnssd);
        dnssd_register_raop(m_dnssd, port);
        unsigned short airplay_port = tcp[2] ? tcp[2] : (port != 65535 ? (unsigned short)(port + 1) : (unsigned short)(port - 1));
        dnssd_register_airplay(m_dnssd, airplay_port);

        post_status("started \"" + name + "\" mac " + mac_str);
    }

    void stop_server() {
        if (m_dnssd) {
            dnssd_unregister_raop(m_dnssd);
            dnssd_unregister_airplay(m_dnssd);
            dnssd_destroy(m_dnssd);
            m_dnssd = nullptr;
        }
        if (m_raop) {
            // raop_destroy() stops/joins raop's internal threads - after
            // this returns, no more of our callbacks should fire for this
            // instance. See handle_video_nals()'s comment for the one
            // narrow race this doesn't fully close out.
            raop_destroy(m_raop);
            m_raop = nullptr;
        }
        {
            std::lock_guard<std::mutex> lock(m_video_mutex);
            if (m_vt_session) {
                VTDecompressionSessionInvalidate(m_vt_session);
                CFRelease(m_vt_session);
                m_vt_session = nullptr;
            }
            if (m_vt_format_desc) {
                CFRelease(m_vt_format_desc);
                m_vt_format_desc = nullptr;
            }
            m_sps.clear();
            m_pps.clear();
            m_latest_video_data.clear();
        }
        if (m_aac_decoder) {
            aacDecoder_Close(m_aac_decoder);
            m_aac_decoder = nullptr;
        }
        m_resampler.reset();
        if (m_matrix) {
            c74::max::jit_object_unregister(m_matrix);
            c74::max::jit_object_free(m_matrix);
            m_matrix   = nullptr;
            m_matrix_w = 0;
            m_matrix_h = 0;
        }
        post_status("stopped");
    }

    // ===================================================================
    // Video: H.264 NALs (raop's thread) -> VideoToolbox -> BGRA->ARGB into
    // a mutex-guarded handoff buffer -> queue<> -> jit_matrix (main thread)
    // ===================================================================
    void ensure_video_session(const unsigned char* sps_ptr, size_t sps_len, const unsigned char* pps_ptr,
                               size_t pps_len) {
        std::lock_guard<std::mutex> lock(m_video_mutex);

        bool changed = m_sps.size() != sps_len || m_pps.size() != pps_len
            || !std::equal(m_sps.begin(), m_sps.end(), sps_ptr) || !std::equal(m_pps.begin(), m_pps.end(), pps_ptr);
        if (!changed && m_vt_session)
            return;

        m_sps.assign(sps_ptr, sps_ptr + sps_len);
        m_pps.assign(pps_ptr, pps_ptr + pps_len);

        const uint8_t* param_ptrs[2]  = { m_sps.data(), m_pps.data() };
        const size_t   param_sizes[2] = { m_sps.size(), m_pps.size() };

        if (m_vt_format_desc) {
            CFRelease(m_vt_format_desc);
            m_vt_format_desc = nullptr;
        }
        OSStatus st = CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault, 2, param_ptrs,
                                                                           param_sizes, 4, &m_vt_format_desc);
        if (st != noErr) {
            post_status("error could not parse H264 parameter sets");
            return;
        }

        if (m_vt_session) {
            VTDecompressionSessionInvalidate(m_vt_session);
            CFRelease(m_vt_session);
            m_vt_session = nullptr;
        }

        CFMutableDictionaryRef dest_attrs = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        int32_t     pf     = kCVPixelFormatType_32BGRA;
        CFNumberRef pf_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pf);
        CFDictionarySetValue(dest_attrs, kCVPixelBufferPixelFormatTypeKey, pf_num);
        CFRelease(pf_num);

        VTDecompressionOutputCallbackRecord cb;
        cb.decompressionOutputCallback = &jit_airplay_receive::video_output_trampoline;
        cb.decompressionOutputRefCon   = this;

        st = VTDecompressionSessionCreate(kCFAllocatorDefault, m_vt_format_desc, nullptr, dest_attrs, &cb,
                                           &m_vt_session);
        CFRelease(dest_attrs);
        if (st != noErr) {
            post_status("error could not create video decoder");
            m_vt_session = nullptr;
            return;
        }

        // Prioritize low latency over max throughput/quality - without
        // this, VideoToolbox can build an internal decode backlog under
        // sustained load, showing up as steadily growing display delay
        // rather than dropped/skipped frames.
        VTSessionSetProperty(m_vt_session, kVTDecompressionPropertyKey_RealTime, kCFBooleanTrue);
    }

    // NOTE (known simplification for this first scaffold pass): this snapshots
    // the session under the lock but calls VTDecompressionSessionDecodeFrame()
    // outside it, so a stop() landing in that exact window could invalidate
    // the session out from under an in-flight decode call. raop_destroy() in
    // stop_server() should already have stopped raop's callback threads by
    // the time we get there in practice, which is why this hasn't been
    // tightened further yet - worth revisiting before this is exercised much
    // harder (e.g. rapid start/stop cycling).
    void decode_video(const std::vector<unsigned char>& avcc) {
        VTDecompressionSessionRef   session;
        CMVideoFormatDescriptionRef format_desc;
        {
            std::lock_guard<std::mutex> lock(m_video_mutex);
            session     = m_vt_session;
            format_desc = m_vt_format_desc;
        }
        if (!session || avcc.empty())
            return;

        CMBlockBufferRef block = nullptr;
        OSStatus         st    = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, avcc.size(),
                                                                      kCFAllocatorDefault, nullptr, 0, avcc.size(), 0, &block);
        if (st != kCMBlockBufferNoErr || !block)
            return;
        CMBlockBufferReplaceDataBytes(avcc.data(), block, 0, avcc.size());

        CMSampleBufferRef sample   = nullptr;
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

    void handle_video_nals(const unsigned char* data, size_t len) {
        auto                  nals    = split_annexb(data, len);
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
            uint32_t              be_len   = htonl((uint32_t)nal.len);
            const unsigned char* be_bytes = reinterpret_cast<const unsigned char*>(&be_len);
            avcc.insert(avcc.end(), be_bytes, be_bytes + 4);
            avcc.insert(avcc.end(), nal.data, nal.data + nal.len);
        }

        if (sps_ptr && pps_ptr)
            ensure_video_session(sps_ptr, sps_len, pps_ptr, pps_len);

        if (!avcc.empty())
            decode_video(avcc);
    }

    static void video_output_trampoline(void* refcon, void* /*sourceFrameRefcon*/, OSStatus status,
                                         VTDecodeInfoFlags /*flags*/, CVImageBufferRef imageBuffer, CMTime /*pts*/,
                                         CMTime /*duration*/) {
        if (status != noErr || !imageBuffer)
            return;
        static_cast<jit_airplay_receive*>(refcon)->on_video_frame(imageBuffer);
    }

    void on_video_frame(CVImageBufferRef image) {
        CVPixelBufferRef pixbuf = (CVPixelBufferRef)image;
        CVPixelBufferLockBaseAddress(pixbuf, kCVPixelBufferLock_ReadOnly);
        size_t         w          = CVPixelBufferGetWidth(pixbuf);
        size_t         h          = CVPixelBufferGetHeight(pixbuf);
        size_t         src_stride = CVPixelBufferGetBytesPerRow(pixbuf);
        const uint8_t* base       = (const uint8_t*)CVPixelBufferGetBaseAddress(pixbuf);

        {
            std::lock_guard<std::mutex> lock(m_video_mutex);
            m_latest_video_data.resize(w * h * 4);
            for (size_t y = 0; y < h; ++y) {
                const uint8_t* src_row = base + y * src_stride;
                uint8_t*        dst_row = m_latest_video_data.data() + y * w * 4;
                for (size_t x = 0; x < w; ++x) {
                    const uint8_t* s = src_row + x * 4; // BGRA
                    uint8_t*        d = dst_row + x * 4;
                    // Jitter's 4-plane char matrices are ARGB (plane 0 = alpha).
                    d[0] = s[3];
                    d[1] = s[2];
                    d[2] = s[1];
                    d[3] = s[0];
                }
            }
            m_latest_video_w = (long)w;
            m_latest_video_h = (long)h;
        }
        CVPixelBufferUnlockBaseAddress(pixbuf, kCVPixelBufferLock_ReadOnly);

        if (m_video_queue_ptr)
            m_video_queue_ptr->set();
    }

    bool ensure_video_matrix(long w, long h) {
        if (w <= 0 || h <= 0)
            return false;

        if (!m_matrix) {
            c74::max::t_jit_matrix_info info;
            c74::max::jit_matrix_info_default(&info);
            info.type       = c74::max::_jit_sym_char;
            info.planecount = 4;
            info.dimcount   = 2;
            info.dim[0]     = w;
            info.dim[1]     = h;

            m_matrix = (c74::max::t_object*)c74::max::jit_object_new(c74::max::_jit_sym_jit_matrix, &info);
            if (!m_matrix) {
                post_status("error could not create internal jit_matrix");
                return false;
            }
            c74::max::t_symbol* name = c74::max::jit_symbol_unique();
            c74::max::jit_object_method(m_matrix, c74::max::_jit_sym_register, name);
            m_matrix_name = symbol(name);
            m_matrix_w    = w;
            m_matrix_h    = h;
            return true;
        }

        if (w != m_matrix_w || h != m_matrix_h) {
            c74::max::t_jit_matrix_info info;
            c74::max::jit_object_method(m_matrix, c74::max::_jit_sym_getinfo, &info);
            info.dim[0] = w;
            info.dim[1] = h;
            c74::max::jit_object_method(m_matrix, c74::max::_jit_sym_setinfo, &info);
            m_matrix_w = w;
            m_matrix_h = h;
        }
        return true;
    }

    void emit_video_frame() {
        std::vector<uint8_t> local;
        long                  w = 0, h = 0;
        {
            std::lock_guard<std::mutex> lock(m_video_mutex);
            if (m_latest_video_data.empty())
                return;
            local.swap(m_latest_video_data);
            w = m_latest_video_w;
            h = m_latest_video_h;
        }

        if (!ensure_video_matrix(w, h))
            return;

        long savelock = (long)c74::max::jit_object_method(m_matrix, c74::max::_jit_sym_lock, 1);

        c74::max::t_jit_matrix_info info;
        char*                        bp = nullptr;
        c74::max::jit_object_method(m_matrix, c74::max::_jit_sym_getinfo, &info);
        c74::max::jit_object_method(m_matrix, c74::max::_jit_sym_getdata, &bp);

        if (bp) {
            size_t row_bytes = (size_t)w * 4;
            for (long y = 0; y < h; ++y)
                std::memcpy(bp + y * info.dimstride[1], local.data() + (size_t)y * row_bytes, row_bytes);
        }

        c74::max::jit_object_method(m_matrix, c74::max::_jit_sym_lock, (void*)savelock);

        out_matrix.send(symbol("jit_matrix"), m_matrix_name);
    }

    // ===================================================================
    // Audio: AAC-ELD packets (raop's thread) -> fdk-aac -> our own
    // resampler -> ring buffer.
    //
    // AudioToolbox's AudioConverter was tried first (both for the AAC
    // decode and, combined, for sample-rate conversion) and produced
    // audible artifacts no matter how it was called: reset before every
    // packet (required to avoid it silently stopping after the first
    // packet - see prototype/airplay-spike/FINDINGS.md) wipes internal
    // filter/decoder continuity, producing a click/discontinuity at every
    // ~11ms AAC-ELD frame boundary regardless of whether the artifact-
    // prone part was the SRC stage or the AAC decode itself. fdk-aac's
    // aacDecoder_Fill/aacDecoder_DecodeFrame pair is explicitly designed to
    // be fed one packet at a time via a single persistent decoder instance
    // with *no* reset between calls - the same approach obs-airplay uses
    // for this exact format (renderers/audio-decoder.cpp in its tree).
    // ===================================================================
    bool ensure_aac_decoder() {
        if (m_aac_decoder)
            return true;

        m_aac_decoder = aacDecoder_Open(TT_MP4_RAW, 1);
        if (!m_aac_decoder) {
            post_status("error could not open AAC decoder");
            return false;
        }
        UCHAR  conf[4]        = { kAacEldMagicCookie[0], kAacEldMagicCookie[1], kAacEldMagicCookie[2],
                                   kAacEldMagicCookie[3] };
        UCHAR* conf_array[1]  = { conf };
        UINT   conf_len       = sizeof(conf);
        AAC_DECODER_ERROR err = aacDecoder_ConfigRaw(m_aac_decoder, conf_array, &conf_len);
        if (err != AAC_DEC_OK) {
            post_status("error aacDecoder_ConfigRaw failed");
            aacDecoder_Close(m_aac_decoder);
            m_aac_decoder = nullptr;
            return false;
        }
        return true;
    }

    void handle_audio_packet(const unsigned char* data, size_t len) {
        if (len == 0 || !ensure_aac_decoder())
            return;

        // --- AAC-ELD -> Int16 @ 44100 (fdk-aac), no reset between calls ---
        UCHAR* buffers[2]    = { const_cast<unsigned char*>(data), nullptr };
        UINT   buffer_sizes[2] = { (UINT)len, 0 };
        UINT   bytes_valid   = (UINT)len;
        AAC_DECODER_ERROR err = aacDecoder_Fill(m_aac_decoder, buffers, buffer_sizes, &bytes_valid);
        if (err != AAC_DEC_OK)
            return;

        thread_local std::array<INT_PCM, 8192> pcm16;
        err = aacDecoder_DecodeFrame(m_aac_decoder, pcm16.data(), (INT)pcm16.size(), 0);
        if (err != AAC_DEC_OK)
            return;

        CStreamInfo* info = aacDecoder_GetStreamInfo(m_aac_decoder);
        if (!info || info->numChannels <= 0 || info->frameSize <= 0)
            return;

        size_t total_samples = (size_t)info->numChannels * (size_t)info->frameSize;
        if (total_samples > pcm16.size())
            return; // shouldn't happen for AAC-ELD stereo/480, but don't overrun if it somehow does

        thread_local std::vector<float> pcm44k_buf;
        pcm44k_buf.resize(total_samples);
        for (size_t i = 0; i < total_samples; ++i)
            pcm44k_buf[i] = (float)pcm16[i] / 32768.0f;

        // --- Float32 @ 44100 -> Float32 @ target rate (our own resampler) ---
        double target_rate = m_target_samplerate.load(std::memory_order_relaxed);
        if (target_rate <= 0)
            target_rate = kAudioSampleRate; // DSP not on yet; harmless fallback

        thread_local std::vector<double> interleaved;
        interleaved.clear();
        m_resampler.process(pcm44k_buf.data(), (size_t)info->frameSize, info->numChannels, kAudioSampleRate,
                             target_rate, interleaved);
        if (interleaved.empty())
            return;

        m_audio_ring.write(interleaved.data(), interleaved.size() / (size_t)info->numChannels,
                            info->numChannels);
    }

    // ===================================================================
    // raop callbacks - static trampolines, cls recovers `this`.
    // ===================================================================
    static void cb_log(void* cls, int level, const char* msg) {
        // Keep this terse - route only INFO+ into the status outlet so
        // users see connection lifecycle without needing DEBUG-level noise.
        if (level <= RAOP_LOG_INFO)
            static_cast<jit_airplay_receive*>(cls)->post_status(std::string("log: ") + msg);
    }
    static void cb_conn_init(void* cls) { static_cast<jit_airplay_receive*>(cls)->post_status("connected"); }
    static void cb_conn_destroy(void* cls) { static_cast<jit_airplay_receive*>(cls)->post_status("disconnected"); }
    static void cb_conn_reset(void* cls, int /*timeouts*/, bool /*reset_video*/) {
        static_cast<jit_airplay_receive*>(cls)->post_status("reset");
    }
    static void cb_conn_teardown(void* /*cls*/, bool* teardown_96, bool* teardown_110) {
        if (teardown_96)
            *teardown_96 = true;
        if (teardown_110)
            *teardown_110 = true;
    }
    static void cb_audio_flush(void* /*cls*/) { }
    static void cb_video_flush(void* /*cls*/) { }
    static void cb_audio_set_volume(void* /*cls*/, float /*volume*/) { }
    static void cb_audio_set_metadata(void* /*cls*/, const void* /*buffer*/, int /*buflen*/) { }
    static void cb_audio_get_format(void* /*cls*/, unsigned char* /*ct*/, unsigned short* /*spf*/,
                                     bool* /*usingScreen*/, bool* /*isMedia*/, uint64_t* /*audioFormat*/) {
        // Accept whatever the client proposes - real AirPlay mirroring
        // clients always request ct=8 (AAC-ELD) 44100/2/480 in practice.
    }
    static void cb_video_report_size(void* /*cls*/, float* /*width_source*/, float* /*height_source*/,
                                      float* /*width*/, float* /*height*/) { }

    static void cb_audio_process(void* cls, raop_ntp_t* /*ntp*/, audio_decode_struct* data) {
        if (!data || !data->data || data->data_len <= 0)
            return;
        static_cast<jit_airplay_receive*>(cls)->handle_audio_packet(data->data, (size_t)data->data_len);
    }
    static void cb_video_process(void* cls, raop_ntp_t* /*ntp*/, h264_decode_struct* data) {
        if (!data || !data->data || data->data_len <= 0)
            return;
        static_cast<jit_airplay_receive*>(cls)->handle_video_nals(data->data, (size_t)data->data_len);
    }

    void post_status(const std::string& msg) {
        m_mailbox.post(msg);
        if (m_status_queue_ptr)
            m_status_queue_ptr->set();
    }
    void drain_status() {
        for (auto& msg : m_mailbox.drain())
            out_status.send(symbol(msg));
    }

    // ===================================================================
    // State
    // ===================================================================
    raop_t*  m_raop  = nullptr;
    dnssd_t* m_dnssd = nullptr;

    // Video decode state + the cross-thread handoff buffer, all guarded by
    // m_video_mutex (touched from raop's video thread, VideoToolbox's own
    // callback thread, the main thread via emit_video_frame(), and
    // stop_server()).
    std::mutex                  m_video_mutex;
    VTDecompressionSessionRef   m_vt_session     = nullptr;
    CMVideoFormatDescriptionRef m_vt_format_desc = nullptr;
    std::vector<unsigned char>  m_sps, m_pps;
    std::vector<uint8_t>        m_latest_video_data;
    long                         m_latest_video_w = 0;
    long                         m_latest_video_h = 0;

    // jit_matrix - main thread only.
    c74::max::t_object* m_matrix   = nullptr;
    symbol               m_matrix_name;
    long                  m_matrix_w = 0;
    long                  m_matrix_h = 0;

    // Audio decode state - only ever touched from raop's (single) audio
    // callback thread, except for teardown in stop_server() (main thread);
    // see decode_video()'s comment for the same class of narrow race.
    HANDLE_AACDECODER m_aac_decoder = nullptr; // AAC-ELD -> Int16 @ 44100, one persistent instance, never reset
    linear_resampler   m_resampler;               // Float32 @ 44100 -> Float32 @ target, own continuity state
    audio_ring         m_audio_ring;

    // Max's live DSP samplerate, written from start_server()/operator()
    // (main/audio threads), read from handle_audio_packet() (raop's audio
    // thread) - hence atomic rather than a plain double.
    std::atomic<double> m_target_samplerate { 44100.0 };

    status_mailbox           m_mailbox;
    std::unique_ptr<queue<>> m_status_queue_ptr;
    std::unique_ptr<queue<>> m_video_queue_ptr;
};

namespace {
long jit_airplay_receive_multichanneloutputs(c74::max::t_object* x, long /*index*/) {
    auto* self = c74::min::wrapper_find_self<jit_airplay_receive>(x);
    return self->m_min_object.output_channels();
}
} // namespace

MIN_EXTERNAL(jit_airplay_receive);
