/// @file
/// jit.airplay.send~ - sends a Jitter video matrix (or GL texture) and
/// multichannel MSP audio to an AirPlay receiver, appearing to it as a
/// screen-mirroring sender.
///
/// This is the output half of the pair whose input half is
/// jit.airplay.receive~. The two are NOT symmetric internally, and the reason
/// matters: the vendored UxPlay `raop` library that powers the receive side is
/// receiver-only in a cryptographic sense. A receiver's FairPlay replies are a
/// hardcoded table and it only ever *decrypts* the sender's wrapped AES key; a
/// sender must construct a valid m1/m3 exchange and *wrap* that key, which
/// nothing in playfair/ can do. The sender-side protocol therefore comes from a
/// separate vendored project (doubletake), reached through a Go c-archive with
/// a C ABI - see ../../third_party/doubletake/bridge/bridge.go and
/// ../../prototype/airplay-send-spike/FINDINGS.md for the validation history,
/// and ../../THIRD_PARTY_NOTICES.md for the LGPL-3.0 consequences.
///
/// Object structure and formatting follow jit.decklink.send~, which solves the
/// same shape of problem (Jitter matrix + GL texture + MC audio out to a
/// device): notably the hidden jit.gl.asyncread helper for texture readback,
/// and the "never call the device from the audio thread" rule.
///
/// Threading model:
///  - Video arrives on Max's main/Jitter thread (jit_matrix message, or the
///    GL poll timer). It is encoded with VideoToolbox there; VideoToolbox's
///    completion callback may fire on its own thread and pushes Annex-B bytes
///    straight into the bridge, which is safe from any thread.
///  - Audio arrives on Max's real-time audio thread, which only ever writes
///    into a lock-free ring. A scheduler-thread timer drains that ring,
///    resamples to 44100Hz S16LE stereo, and hands it to the bridge. Calling
///    into Go from the audio thread is specifically avoided: a cgo call can
///    block on the Go scheduler or a GC safepoint, which is exactly what a
///    real-time thread must never do.
///  - The bridge reports status from Go goroutines via a C callback. Those
///    land in a mailbox and are drained onto the main thread by a queue<>,
///    the same idiom jit.airplay.receive~ uses.

#include "libairplaysend.h"

#include <VideoToolbox/VideoToolbox.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <Accelerate/Accelerate.h>   // vImage, for the ARGB->BGRA channel swap

#include "c74_min.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <sys/stat.h>   // mkdir, for the credentials support folder

using namespace c74::min;

namespace {

// AirPlay's mirroring audio track is ALAC at 44100Hz stereo, 352 samples per
// packet. Unlike the receive side (AAC-ELD via fdk-aac), no encoder library is
// needed here: doubletake ALAC-encodes verbatim inside the bridge, so this
// object only has to deliver correctly-formatted PCM.
constexpr int kAudioSampleRate = 44100;
constexpr int kAudioChannels   = 2;
constexpr int kAudioSpf        = 352;
constexpr int kAudioPacketBytes = kAudioSpf * kAudioChannels * 2; // S16LE

constexpr int kMaxAudioChannels = 16;
constexpr int kRingCapacityPow2 = 1 << 14;
constexpr int kRingMask         = kRingCapacityPow2 - 1;

// ---------------------------------------------------------------------------
// Lock-free SPSC ring for interleaved audio, same shape as
// jit.airplay.receive~'s audio_ring but running the other direction:
// producer = Max's audio thread, consumer = the scheduler-thread drain timer.
// ---------------------------------------------------------------------------
class audio_ring {
public:
    audio_ring() { m_data.resize((size_t)kRingCapacityPow2 * kMaxAudioChannels, 0.0f); }

    void write(const float* interleaved, int frames, int channels) {
        int w = m_write.load(std::memory_order_relaxed);
        int r = m_read.load(std::memory_order_acquire);
        for (int i = 0; i < frames; ++i) {
            int next = (w + 1) & kRingMask;
            if (next == r) {
                // Full: drop the oldest frame rather than the newest, so a
                // stalled consumer degrades into latency loss, not a hard stop.
                r = (r + 1) & kRingMask;
                m_read.store(r, std::memory_order_release);
                ++m_overflows;
            }
            float* dst = &m_data[(size_t)w * kMaxAudioChannels];
            for (int c = 0; c < kMaxAudioChannels; ++c)
                dst[c] = (c < channels) ? interleaved[(size_t)i * channels + c] : 0.0f;
            w = next;
        }
        m_write.store(w, std::memory_order_release);
    }

    // Reads up to `frames` frames of the first `channels` channels.
    int read(float* out, int frames, int channels) {
        int r = m_read.load(std::memory_order_relaxed);
        int w = m_write.load(std::memory_order_acquire);
        int n = 0;
        while (n < frames && r != w) {
            const float* src = &m_data[(size_t)r * kMaxAudioChannels];
            for (int c = 0; c < channels; ++c)
                out[(size_t)n * channels + c] = src[c];
            r = (r + 1) & kRingMask;
            ++n;
        }
        m_read.store(r, std::memory_order_release);
        return n;
    }

    long take_overflows() { long v = m_overflows; m_overflows = 0; return v; }

private:
    std::vector<float>  m_data;
    std::atomic<int>    m_write { 0 };
    std::atomic<int>    m_read  { 0 };
    long                m_overflows { 0 };
};

// ---------------------------------------------------------------------------
// Linear-interpolation resampler with persistent continuity state.
//
// Deliberately not AudioConverter. The receive side learned the hard way that
// AudioConverter applies priming/edge effects on every FillComplexBuffer call
// regardless of reset, producing audible artifacts at every packet boundary
// when fed small buffers as they arrive (see the audio notes in
// ../../prototype/airplay-spike/FINDINGS.md). The same hazard applies here, so
// the same fix is used: a tiny resampler that owns its own carry-over sample.
// ---------------------------------------------------------------------------
class linear_resampler {
public:
    void configure(double in_rate, double out_rate, int channels) {
        if (in_rate == m_in_rate && out_rate == m_out_rate && channels == m_channels)
            return;
        m_in_rate  = in_rate;
        m_out_rate = out_rate;
        m_channels = channels;
        m_ratio    = (out_rate > 0.0) ? in_rate / out_rate : 1.0;
        m_pos      = 0.0;
        m_last.assign((size_t)channels, 0.0f);
        m_primed   = false;
    }

    bool passthrough() const { return m_in_rate == m_out_rate; }

    // Consumes `in_frames` and appends resampled output to `out`.
    void process(const float* in, int in_frames, std::vector<float>& out) {
        if (m_channels <= 0 || in_frames <= 0)
            return;
        if (passthrough()) {
            out.insert(out.end(), in, in + (size_t)in_frames * m_channels);
            if (in_frames > 0)
                std::copy(in + (size_t)(in_frames - 1) * m_channels,
                          in + (size_t)in_frames * m_channels, m_last.begin());
            m_primed = true;
            return;
        }
        for (int i = 0; i < in_frames; ++i) {
            const float* cur = in + (size_t)i * m_channels;
            if (!m_primed) {
                std::copy(cur, cur + m_channels, m_last.begin());
                m_primed = true;
            }
            // Emit every output sample whose position falls inside this input
            // frame interval, interpolating between the previous frame and it.
            while (m_pos < 1.0) {
                for (int c = 0; c < m_channels; ++c) {
                    float a = m_last[(size_t)c];
                    float b = cur[c];
                    out.push_back(a + (b - a) * (float)m_pos);
                }
                m_pos += m_ratio;
            }
            m_pos -= 1.0;
            std::copy(cur, cur + m_channels, m_last.begin());
        }
    }

private:
    double             m_in_rate { 0.0 };
    double             m_out_rate { 0.0 };
    double             m_ratio { 1.0 };
    double             m_pos { 0.0 };
    int                m_channels { 0 };
    bool               m_primed { false };
    std::vector<float> m_last;
};

// ---------------------------------------------------------------------------
// Counts events and, roughly every report_interval_sec, hands back a one-line
// rate summary. Same idea as jit.decklink.send~'s rate_counter: make a
// throughput problem directly measurable from the Max console instead of
// guessed at. Each pipeline stage gets its own counter so a drop can be
// attributed to the stage that actually lost it.
// ---------------------------------------------------------------------------
class rate_counter {
public:
    void tick(long n = 1) { m_count += n; }

    // Returns a "<label>: N/sec" string (and resets) once the interval has
    // elapsed, otherwise an empty string.
    std::string maybe_report(const std::string& label, double interval = 3.0) {
        auto now = std::chrono::steady_clock::now();
        double elapsed = std::chrono::duration<double>(now - m_last).count();
        if (elapsed < interval)
            return {};
        char buf[128];
        snprintf(buf, sizeof(buf), "%s: %.1f/sec", label.c_str(), m_count / elapsed);
        m_count = 0;
        m_last  = now;
        return buf;
    }

private:
    std::chrono::steady_clock::time_point m_last { std::chrono::steady_clock::now() };
    long m_count { 0 };
};

// ---------------------------------------------------------------------------
// Status mailbox: the bridge reports from Go goroutines, but Max outlets may
// only be touched on the main thread. Same pattern as
// jit.airplay.receive~'s status_mailbox.
// ---------------------------------------------------------------------------
class status_mailbox {
public:
    void post(int code, const std::string& message) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_items.size() > 128)   // bound it; a runaway producer shouldn't grow forever
            m_items.pop_front();
        m_items.push_back({ code, message });
    }

    bool take(int& code, std::string& message) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_items.empty())
            return false;
        code = m_items.front().code;
        message = m_items.front().message;
        m_items.pop_front();
        return true;
    }

private:
    struct item { int code; std::string message; };
    std::mutex        m_mutex;
    std::deque<item>  m_items;
};

} // namespace

// Forward-declared at global scope: MIN_EXTERNAL and the Min-API wrapper
// resolve the class by its unqualified global name, so declaring it inside the
// anonymous namespace above would name a different (never-defined) type.
class jit_airplay_send;

namespace {

// The bridge's status callback is a plain C function pointer with no user
// data, so route by the session handle it passes back. Registry is global
// because the callback itself is.
std::mutex                               g_registry_mutex;
std::map<long long, ::jit_airplay_send*> g_registry;

void bridge_status_callback(long long session, int code, const char* message);

// Convert VideoToolbox's AVCC output (4-byte big-endian NAL lengths) into
// Annex-B start-code framing, prepending SPS/PPS ahead of keyframes.
//
// Either framing would in principle do - doubletake's parser sniffs for start
// codes and handles both - but Annex-B is what the validated spike pushed, so
// this deliberately reproduces the proven path rather than exercising the
// other branch.
void append_annexb(std::vector<uint8_t>& out, const uint8_t* avcc, size_t len) {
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

} // namespace

class jit_airplay_send : public object<jit_airplay_send>, public vector_operator<>, public mc_operator_base {
public:
    MIN_DESCRIPTION { "Send a Jitter matrix and MC audio to an AirPlay receiver (Apple TV)." };
    MIN_TAGS        { "video, audio, streaming, airplay, output" };
    MIN_AUTHOR      { "Cameron Johnston" };
    MIN_RELATED     { "jit.airplay.receive~, jit.decklink.send~, jit.gl.videoplane" };

    inlet<>  in_video { this, "(matrix) Jitter video input; also accepts control messages", "" };
    inlet<>  in_audio { this, "(multichannel signal) audio to send", "signal" };

    // Outlet type "" (any) rather than a class name - see the note in
    // jit.decklink.send~: naming a class here makes Max refuse the connection,
    // because the type field is matched against inlet types, not object names.
    outlet<> out_devices { this, "(list) discovered receivers, for a umenu", "" };
    outlet<> out_status  { this, "(anything) status / error messages", "" };

    jit_airplay_send(const atoms& args = {}) {
        (void)args;
        m_status_queue_ptr = std::make_unique<queue<>>(this, MIN_FUNCTION {
            drain_status();
            return {};
        });
        AirPlaySetStatusCallback(&bridge_status_callback);
        m_audio_timer.delay(10.0);
    }

    ~jit_airplay_send() {
        m_audio_timer.stop();
        m_gl_poll_timer.stop();
        teardown_gl_asyncread_helper();
        teardown_encoder();
        close_session();
    }

    // Called from the bridge's C callback (any thread).
    void on_bridge_status(int code, const char* message) {
        m_mailbox.post(code, message ? message : "");
        if (m_status_queue_ptr)
            m_status_queue_ptr->set();
    }

    // -----------------------------------------------------------------
    // Attributes
    // -----------------------------------------------------------------

    attribute<symbol> host { this, "host", "",
        description { "Hostname or IP of the AirPlay receiver, e.g. Bedroom-3.local. "
                      "Send 'discover' to list receivers that can accept video." }
    };

    attribute<int> port { this, "port", 7000,
        description { "AirPlay control port on the receiver (7000 unless it says otherwise)." }
    };

    attribute<int, threadsafe::no, limit::clamp> fps { this, "fps", 60,
        range { 1, 60 },
        description { "Frame rate declared to the receiver, and the rate incoming matrices are paced "
                      "to. Set this to match the rate your patch actually delivers frames at: pacing "
                      "a faster source down to a lower rate beats against it and looks choppy on the "
                      "receiver even though no frames are being lost. The object warns on the console "
                      "if the measured source rate is far from this value. Defaults to 60 because a "
                      "typical Jitter render chain runs at or above it." }
    };

    attribute<int, threadsafe::no, limit::clamp> bitrate { this, "bitrate", 8000,
        range { 500, 50000 },
        description { "Target H.264 bitrate in kbps." }
    };

    attribute<bool> perfstats { this, "perfstats", false,
        description { "Print throughput measurements to the console every ~3s: matrices arriving, "
                      "frames encoded, frames sent, and any bytes dropped. Use this to tell whether "
                      "dropped video is the source not keeping up, the encoder, or the sender "
                      "falling behind. Off by default." }
    };

    attribute<bool> audio { this, "audio", true,
        description { "Send the audio inlet to the receiver alongside video. Audio only starts "
                      "flowing after the first video frame - the receiver discards audio that "
                      "arrives before a video stream is running." }
    };

    // -----------------------------------------------------------------
    // Messages: discovery / connection / pairing
    // -----------------------------------------------------------------

    message<> discover { this, "discover",
        "Browse for AirPlay receivers; sends the video-capable ones out the left outlet for a umenu.",
        MIN_FUNCTION {
            char* table = AirPlayDiscover(2000);
            out_devices.send("clear");
            m_discovered.clear();
            int shown = 0, skipped = 0;
            if (table) {
                std::string all(table);
                AirPlayFreeString(table);
                size_t pos = 0;
                while (pos < all.size()) {
                    size_t eol = all.find('\n', pos);
                    if (eol == std::string::npos)
                        eol = all.size();
                    std::string row = all.substr(pos, eol - pos);
                    pos = eol + 1;
                    if (row.empty())
                        continue;

                    // name \t model \t host \t port \t supports_video
                    std::vector<std::string> f;
                    size_t start = 0;
                    for (;;) {
                        size_t tab = row.find('\t', start);
                        f.push_back(row.substr(start, tab == std::string::npos ? tab : tab - start));
                        if (tab == std::string::npos)
                            break;
                        start = tab + 1;
                    }
                    if (f.size() < 5)
                        continue;

                    // Audio-only receivers (HomePods, Sonos) advertise the same
                    // _airplay._tcp service and even the same FairPlay bit, so
                    // filtering here is what keeps a user from picking one and
                    // failing deep inside the handshake. See
                    // SupportsScreenMirroring() in the bridge for why bit 7 is
                    // the only signal that actually separates them.
                    if (f[4] != "1") {
                        ++skipped;
                        continue;
                    }
                    m_discovered.push_back({ f[0], f[2], std::atoi(f[3].c_str()) });
                    out_devices.send("append", symbol(f[0] + " (" + f[1] + ")"));
                    ++shown;
                }
            }
            if (shown == 0)
                cwarn << "no video-capable AirPlay receivers found"
                      << (skipped ? " (" + std::to_string(skipped) + " audio-only receiver(s) ignored)" : "")
                      << "." << endl;
            else
                cout << "found " << shown << " video-capable receiver(s)"
                     << (skipped ? ", ignored " + std::to_string(skipped) + " audio-only" : "")
                     << "." << endl;
            return {};
        }
    };

    // Lets a umenu wired back into the left inlet select a discovered device.
    message<> m_int { this, "int", "Select a discovered receiver by index (e.g. from a umenu).",
        MIN_FUNCTION {
            if (args.empty())
                return {};
            int index = (int)args[0];
            if (index < 0 || index >= (int)m_discovered.size()) {
                cerr << "no discovered receiver at index " << index << " (send 'discover' first)." << endl;
                return {};
            }
            host = symbol(m_discovered[index].host);
            port = m_discovered[index].port;
            cout << "selected '" << m_discovered[index].name << "' (" << m_discovered[index].host << ")." << endl;
            return {};
        }
    };

    message<> connect { this, "connect",
        "Connect to the receiver at @host and report whether it needs pairing.",
        MIN_FUNCTION {
            if (std::string(host.get().c_str()).empty()) {
                cerr << "set @host first, or send 'discover' and pick a receiver." << endl;
                return {};
            }
            close_session();

            // Every bridge call below is asynchronous: it queues work and
            // returns at once, with the outcome arriving on the status
            // callback and being handled in drain_status(). Doing any of this
            // synchronously froze Max solid - an RTSP round-trip on the main
            // thread blocks the UI even when it succeeds, and a receiver that
            // stops responding wedges the application permanently.
            std::string h = host.get().c_str();
            m_session = AirPlayOpen((char*)h.c_str(), port);
            if (m_session <= 0) {
                cerr << "could not allocate a session for '" << h << "'." << endl;
                m_session = 0;
                return {};
            }
            // Register before beginning, so no event can fire against a handle
            // we aren't listening for yet - see AirPlayOpen's own note.
            register_session();
            AirPlayBeginOpen(m_session);
            cout << "connecting to '" << h << "'..." << endl;
            return {};
        }
    };

    message<> pair { this, "pair",
        "Ask the receiver to display its onscreen pairing code. Follow with 'pin <code>'.",
        MIN_FUNCTION {
            if (!require_session())
                return {};
            AirPlayStartPINDisplay(m_session);   // reports AIRPLAY_EVT_PIN_SHOWN
            return {};
        }
    };

    message<> pin { this, "pin",
        "Supply the pairing code shown on the receiver, e.g. 'pin 1461'.",
        MIN_FUNCTION {
            if (!require_session())
                return {};
            if (args.empty()) {
                cerr << "pin needs the code shown on the receiver, e.g. 'pin 1461'." << endl;
                return {};
            }
            // Accept an int or a symbol - a umenu or textedit will send either,
            // and leading zeros only survive as a symbol.
            std::string code = (args[0].a_type == c74::max::A_LONG)
                             ? std::to_string((int)args[0])
                             : std::string(symbol(args[0]).c_str());

            // Asynchronous; the result arrives as AIRPLAY_EVT_PAIRED or
            // AIRPLAY_EVT_PAIR_FAILED and is handled in drain_status().
            AirPlayPair(m_session, (char*)code.c_str());
            return {};
        }
    };

    message<> forget { this, "forget",
        "Discard saved pairing credentials for the current @host.",
        MIN_FUNCTION {
            std::string path = credentials_path();
            std::string h = host.get().c_str();
            if (!h.empty())
                erase_credentials(h);
            cout << "forgot saved credentials for '" << h << "'." << endl;
            return {};
        }
    };

    // -----------------------------------------------------------------
    // Messages: streaming
    // -----------------------------------------------------------------

    message<> start { this, "start", "Run the FairPlay handshake and begin streaming.",
        MIN_FUNCTION {
            if (!require_session())
                return {};
            if (!m_paired) {
                cerr << "not paired yet - send 'pair', then 'pin <code>'." << endl;
                return {};
            }
            if (m_streaming)
                return {};

            m_resampler.configure(samplerate() > 0 ? samplerate() : kAudioSampleRate,
                                  kAudioSampleRate, kAudioChannels);
            // Asynchronous: FairPlay + SETUP is a multi-second exchange and
            // must not run on Max's main thread. m_streaming is set when
            // AIRPLAY_EVT_STARTED arrives; until then pushed frames are
            // dropped by the bridge, which is harmless.
            AirPlayStart(m_session, fps, bitrate, audio ? 1 : 0);
            cout << "starting stream..." << endl;
            return {};
        }
    };

    message<> stop { this, "stop", "Stop streaming and disconnect.",
        MIN_FUNCTION {
            teardown_gl_asyncread_helper();
            teardown_encoder();
            close_session();
            out_status.send("streaming", 0);
            return {};
        }
    };

    // -----------------------------------------------------------------
    // Video input
    // -----------------------------------------------------------------

    message<> jit_matrix { this, "jit_matrix", "Video matrix input; encoded and sent to the receiver.",
        MIN_FUNCTION {
            if (args.empty())
                return {};
            // A real matrix source taking over from a GL texture: drop the
            // helper rather than let both fight over the encoder.
            if (m_gl_asyncread_box)
                teardown_gl_asyncread_helper();

            symbol matrix_name = args[0];
            void* matrix = c74::max::jit_object_findregistered(matrix_name);
            if (!matrix)
                return {};

            long savelock = (long)c74::max::jit_object_method(matrix, c74::max::_jit_sym_lock, 1);
            c74::max::t_jit_matrix_info info {};
            char* bp = nullptr;
            c74::max::jit_object_method(matrix, c74::max::_jit_sym_getinfo, &info);
            c74::max::jit_object_method(matrix, c74::max::_jit_sym_getdata, &bp);

            if (info.type != c74::max::_jit_sym_char)
                warn_once(m_warned_type, cerr, "only char matrices are supported; use [jit.matrix @type char] upstream.");
            else if (info.dimcount != 2)
                warn_once(m_warned_dims, cerr, "only 2D matrices are supported.");
            else if (info.planecount != 4)
                warn_once(m_warned_planes, cerr, "only 4-plane (ARGB) matrices are supported; use [jit.matrix 4 char] upstream.");
            else if (bp)
                encode_and_send(info, (unsigned char*)bp);

            c74::max::jit_object_method(matrix, c74::max::_jit_sym_lock, (void*)savelock);
            return {};
        }
    };

    message<> jit_gl_texture { this, "jit_gl_texture", "GL texture input; read back and sent to the receiver.",
        MIN_FUNCTION {
            handle_gl_texture(args);
            return {};
        }
    };

    message<> gl_disconnect { this, "gl_disconnect", "Tear down the internal jit.gl.asyncread helper.",
        MIN_FUNCTION {
            teardown_gl_asyncread_helper();
            return {};
        }
    };

    // -----------------------------------------------------------------
    // Audio input (MC signal)
    // -----------------------------------------------------------------

    // No signal outlet, so `output` is always empty; we only consume `input`.
    // vector_operator<> supplies the perform routine and mc_operator_base is
    // the tag Min-API checks to enable Z_MC_INLETS, making the signal inlet
    // accept a dynamic channel count from mc.* objects.
    void operator()(audio_bundle input, audio_bundle output) {
        (void)output;
        if (!m_streaming || !audio)
            return;
        long channels = input.channel_count();
        long frames   = input.frame_count();
        if (channels <= 0 || frames <= 0)
            return;

        // Interleave to at most stereo - AirPlay mirroring audio is 2ch. A mono
        // input is duplicated so it isn't silently one-sided.
        thread_local std::vector<float> interleaved;
        interleaved.resize((size_t)frames * kAudioChannels);
        for (long i = 0; i < frames; ++i) {
            double l = input.samples(0)[i];
            double r = (channels > 1) ? input.samples(1)[i] : l;
            interleaved[(size_t)i * 2 + 0] = (float)l;
            interleaved[(size_t)i * 2 + 1] = (float)r;
        }
        m_ring.write(interleaved.data(), (int)frames, kAudioChannels);
    }

private:
    struct device_entry { std::string name; std::string host; int port; };

    // -----------------------------------------------------------------
    // Session helpers
    // -----------------------------------------------------------------

    bool require_session() {
        if (m_session <= 0) {
            cerr << "not connected - send 'connect' first." << endl;
            return false;
        }
        return true;
    }

    void register_session() {
        std::lock_guard<std::mutex> lock(g_registry_mutex);
        g_registry[m_session] = this;
    }

    void close_session() {
        if (m_session > 0) {
            {
                std::lock_guard<std::mutex> lock(g_registry_mutex);
                g_registry.erase(m_session);
            }
            AirPlayClose(m_session);
        }
        m_session   = 0;
        m_paired    = false;
        m_streaming = false;
    }

    // Runs on Max's main thread (via the queue<>), so it is safe to call both
    // Max APIs and bridge functions from here. This is where the object's
    // connection state machine actually lives: every asynchronous bridge
    // operation reports back through these events.
    void drain_status() {
        int code;
        std::string message;
        while (m_mailbox.take(code, message)) {
            switch (code) {
                case AIRPLAY_EVT_OPENED: {
                    cout << message << endl;
                    if (AirPlaySupportsVideo(m_session) != 1) {
                        cerr << "'" << host.get().c_str()
                             << "' cannot receive video (it is an audio-only AirPlay device)." << endl;
                        close_session();
                        break;
                    }
                    // Prefer saved credentials over making someone read a code
                    // off a TV; a failure there reports PIN_NEEDED, so the
                    // normal pairing path picks up automatically.
                    std::string pairing_id, seed;
                    if (load_credentials(host.get().c_str(), pairing_id, seed)) {
                        AirPlayRestoreCredentials(m_session, (char*)pairing_id.c_str(), (char*)seed.c_str());
                    }
                    else {
                        AirPlayPair(m_session, (char*)"");
                    }
                    break;
                }
                case AIRPLAY_EVT_OPEN_FAILED:
                    cerr << message << endl;
                    close_session();
                    out_status.send("connected", 0);
                    break;

                case AIRPLAY_EVT_PIN_NEEDED:
                    cout << "this receiver needs pairing - send 'pair' to show its code, then 'pin <code>'." << endl;
                    out_status.send("pin_required", 1);
                    break;

                case AIRPLAY_EVT_PIN_SHOWN:
                    cout << message << endl;
                    out_status.send("pin_required", 1);
                    break;

                case AIRPLAY_EVT_PAIRED:
                    m_paired = true;
                    save_credentials(host.get().c_str());
                    cout << "paired - credentials saved, future sessions will skip this step." << endl;
                    out_status.send("paired", 1);
                    break;

                case AIRPLAY_EVT_PAIR_FAILED:
                    cerr << message << " (codes expire quickly - send 'pair' for a fresh one)" << endl;
                    out_status.send("paired", 0);
                    break;

                case AIRPLAY_EVT_STARTED:
                    m_streaming = true;
                    cout << message << endl;
                    out_status.send("streaming", 1);
                    break;

                case AIRPLAY_EVT_START_FAILED:
                    m_streaming = false;
                    cerr << message << endl;
                    out_status.send("streaming", 0);
                    break;

                case AIRPLAY_EVT_ENDED:
                    m_streaming = false;
                    cwarn << message << endl;
                    out_status.send("streaming", 0);
                    break;

                default:
                    if (code == AIRPLAY_OK)
                        cout << message << endl;
                    else
                        cerr << message << endl;
                    out_status.send("status", code, symbol(message));
                    break;
            }
        }
    }

    void warn_once(bool& flag, logger& stream, const char* msg) {
        if (!flag) {
            stream << msg << endl;
            flag = true;
        }
    }

    // -----------------------------------------------------------------
    // Credentials (stored under ~/Library/Application Support)
    //
    // Deliberately a plain file rather than the Keychain: Keychain access from
    // inside Max raises a system prompt, which is exactly the wrong thing to
    // happen mid-performance. These are AirPlay pairing keys for devices on the
    // local network, not account credentials.
    //
    // NOT stored in the Max package's own support/ folder, even though that is
    // the conventional spot. The package is assembled into the CMake build
    // directory, so `rm -rf build` -- an ordinary thing to do -- would silently
    // discard the pairing and force the user back to reading a PIN off a
    // television. Application Support is the macOS-correct location for state
    // that must outlive the application bundle, and it survives a clean build.
    // -----------------------------------------------------------------

    std::string credentials_dir() {
        const char* home = getenv("HOME");
        std::string base = home ? home : ".";
        return base + "/Library/Application Support/jit.airplay";
    }

    // Created lazily rather than making the user do it (silently ignoring
    // EEXIST and any race with another instance). The parent directory always
    // exists on macOS, so a single mkdir is enough.
    std::string credentials_path() {
        std::string dir = credentials_dir();
        ::mkdir(dir.c_str(), 0755);
        return dir + "/airplay-credentials.txt";
    }

    // One record per line: host \t pairingID \t seedHex. A line-based format is
    // used over real JSON purely to avoid pulling in a parser for three fields.
    bool load_credentials(const std::string& h, std::string& pairing_id, std::string& seed) {
        FILE* f = fopen(credentials_path().c_str(), "r");
        if (!f)
            return false;
        char line[1024];
        bool found = false;
        while (fgets(line, sizeof(line), f)) {
            std::string s(line);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
                s.pop_back();
            size_t t1 = s.find('\t');
            if (t1 == std::string::npos)
                continue;
            size_t t2 = s.find('\t', t1 + 1);
            if (t2 == std::string::npos)
                continue;
            if (s.substr(0, t1) == h) {
                pairing_id = s.substr(t1 + 1, t2 - t1 - 1);
                seed       = s.substr(t2 + 1);
                found      = true;
                break;
            }
        }
        fclose(f);
        return found;
    }

    void rewrite_credentials(const std::string& skip_host, const std::string& add_line) {
        std::string path = credentials_path();
        std::vector<std::string> keep;
        if (FILE* f = fopen(path.c_str(), "r")) {
            char line[1024];
            while (fgets(line, sizeof(line), f)) {
                std::string s(line);
                while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
                    s.pop_back();
                size_t t1 = s.find('\t');
                if (t1 != std::string::npos && s.substr(0, t1) == skip_host)
                    continue;
                if (!s.empty())
                    keep.push_back(s);
            }
            fclose(f);
        }
        if (!add_line.empty())
            keep.push_back(add_line);

        FILE* out = fopen(path.c_str(), "w");
        if (!out) {
            cwarn << "could not write pairing credentials to " << path
                  << " - pairing will be needed again next time." << endl;
            return;
        }
        for (auto& l : keep)
            fprintf(out, "%s\n", l.c_str());
        fclose(out);
    }

    void save_credentials(const std::string& h) {
        if (m_session <= 0 || h.empty())
            return;
        char* creds = AirPlayGetCredentials(m_session);
        if (!creds)
            return;
        std::string value(creds);
        AirPlayFreeString(creds);
        if (value.empty())
            return;
        rewrite_credentials(h, h + "\t" + value);
    }

    void erase_credentials(const std::string& h) { rewrite_credentials(h, ""); }

    // -----------------------------------------------------------------
    // VideoToolbox H.264 encode
    // -----------------------------------------------------------------

    static void encode_output_callback(void* outputCallbackRefCon, void* /*sourceFrameRefCon*/,
                                       OSStatus status, VTEncodeInfoFlags /*flags*/,
                                       CMSampleBufferRef sampleBuffer) {
        auto* self = (jit_airplay_send*)outputCallbackRefCon;
        if (status != noErr || !sampleBuffer || !self)
            return;
        self->handle_encoded_frame(sampleBuffer);
    }

    void handle_encoded_frame(CMSampleBufferRef sampleBuffer) {
        if (!CMSampleBufferDataIsReady(sampleBuffer))
            return;

        bool keyframe = true;
        if (CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, false)) {
            if (CFArrayGetCount(attachments) > 0) {
                auto dict = (CFDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
                CFBooleanRef not_sync = nullptr;
                if (CFDictionaryGetValueIfPresent(dict, kCMSampleAttachmentKey_NotSync,
                                                  (const void**)&not_sync) && not_sync)
                    keyframe = !CFBooleanGetValue(not_sync);
            }
        }

        std::vector<uint8_t> annexb;

        // Parameter sets live in the format description, not the sample data,
        // so they must be re-emitted ahead of every keyframe for a receiver
        // that may have joined mid-stream.
        if (keyframe) {
            CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sampleBuffer);
            size_t count = 0;
            if (fmt && CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                           fmt, 0, nullptr, nullptr, &count, nullptr) == noErr) {
                static const uint8_t kStartCode[4] = { 0x00, 0x00, 0x00, 0x01 };
                for (size_t i = 0; i < count; ++i) {
                    const uint8_t* ps = nullptr;
                    size_t ps_len = 0;
                    if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                            fmt, i, &ps, &ps_len, nullptr, nullptr) == noErr && ps) {
                        annexb.insert(annexb.end(), kStartCode, kStartCode + 4);
                        annexb.insert(annexb.end(), ps, ps + ps_len);
                    }
                }
            }
        }

        CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sampleBuffer);
        if (block) {
            size_t total = 0;
            char*  data  = nullptr;
            if (CMBlockBufferGetDataPointer(block, 0, nullptr, &total, &data) == kCMBlockBufferNoErr && data)
                append_annexb(annexb, (const uint8_t*)data, total);
        }

        if (!annexb.empty() && m_session > 0 && m_streaming) {
            AirPlayPushVideo(m_session, (char*)annexb.data(), (int)annexb.size());
            m_rate_sent.tick();
        }
    }

    bool ensure_encoder(long width, long height) {
        if (m_encoder && width == m_enc_width && height == m_enc_height)
            return true;
        teardown_encoder();

        CFMutableDictionaryRef source_attrs = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        int32_t fmt = kCVPixelFormatType_32BGRA;
        CFNumberRef fmt_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fmt);
        CFDictionarySetValue(source_attrs, kCVPixelBufferPixelFormatTypeKey, fmt_num);
        CFRelease(fmt_num);

        OSStatus st = VTCompressionSessionCreate(
            kCFAllocatorDefault, (int32_t)width, (int32_t)height, kCMVideoCodecType_H264,
            nullptr, source_attrs, nullptr, &encode_output_callback, this, &m_encoder);
        CFRelease(source_attrs);

        if (st != noErr || !m_encoder) {
            cerr << "could not create the H.264 encoder (VideoToolbox status " << (int)st << ")." << endl;
            m_encoder = nullptr;
            return false;
        }

        // Baseline + realtime + no frame reordering: the mirroring receiver
        // wants a low-latency stream it can decode as it arrives, and B-frames
        // would break the one-access-unit-per-packet framing the protocol uses.
        VTSessionSetProperty(m_encoder, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
        VTSessionSetProperty(m_encoder, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
        VTSessionSetProperty(m_encoder, kVTCompressionPropertyKey_ProfileLevel,
                             kVTProfileLevel_H264_Baseline_AutoLevel);

        int32_t bps = bitrate * 1000;
        CFNumberRef bps_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &bps);
        VTSessionSetProperty(m_encoder, kVTCompressionPropertyKey_AverageBitRate, bps_num);
        CFRelease(bps_num);

        int32_t interval = fps; // a keyframe every second
        CFNumberRef kf_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &interval);
        VTSessionSetProperty(m_encoder, kVTCompressionPropertyKey_MaxKeyFrameInterval, kf_num);
        CFRelease(kf_num);

        VTCompressionSessionPrepareToEncodeFrames(m_encoder);

        m_enc_width  = width;
        m_enc_height = height;
        m_frame_index = 0;
        return true;
    }

    void teardown_encoder() {
        if (m_encoder) {
            VTCompressionSessionCompleteFrames(m_encoder, kCMTimeInvalid);
            VTCompressionSessionInvalidate(m_encoder);
            CFRelease(m_encoder);
            m_encoder = nullptr;
        }
        if (m_pixel_pool) {
            CVPixelBufferPoolRelease(m_pixel_pool);
            m_pixel_pool = nullptr;
        }
        m_enc_width = m_enc_height = 0;
    }

    bool ensure_pixel_pool(long width, long height) {
        if (m_pixel_pool && width == m_pool_width && height == m_pool_height)
            return true;
        if (m_pixel_pool) {
            CVPixelBufferPoolRelease(m_pixel_pool);
            m_pixel_pool = nullptr;
        }
        CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        int32_t fmt = kCVPixelFormatType_32BGRA;
        CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fmt);
        CFDictionarySetValue(attrs, kCVPixelBufferPixelFormatTypeKey, n);
        CFRelease(n);
        n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &(int32_t&)width);
        CFDictionarySetValue(attrs, kCVPixelBufferWidthKey, n);
        CFRelease(n);
        n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &(int32_t&)height);
        CFDictionarySetValue(attrs, kCVPixelBufferHeightKey, n);
        CFRelease(n);

        CVReturn r = CVPixelBufferPoolCreate(kCFAllocatorDefault, nullptr, attrs, &m_pixel_pool);
        CFRelease(attrs);
        if (r != kCVReturnSuccess) {
            m_pixel_pool = nullptr;
            return false;
        }
        m_pool_width  = width;
        m_pool_height = height;
        return true;
    }

    void encode_and_send(const c74::max::t_jit_matrix_info& info, unsigned char* data) {
        m_rate_in.tick();
        if (!m_streaming || m_session <= 0)
            return;

        long width  = info.dim[0];
        long height = info.dim[1];

        // H.264 requires even dimensions; an odd-sized matrix would otherwise
        // produce a stream the receiver silently refuses.
        if ((width % 2) || (height % 2)) {
            warn_once(m_warned_odd, cerr,
                      "matrix dimensions must be even for H.264; resize upstream.");
            return;
        }
        if (!ensure_encoder(width, height) || !ensure_pixel_pool(width, height))
            return;

        // Pace to the declared frame rate.
        //
        // A Jitter source hands us matrices at whatever rate the patch runs at,
        // which is not the rate negotiated with the receiver: measured 57/sec
        // against @fps 30. Encoding all of them is actively harmful, not merely
        // wasteful -- the receiver negotiated 30fps and re-times a stream
        // arriving at nearly double that, which is what "drops frames often"
        // actually was. (Nothing was being dropped anywhere in this object; the
        // perfstats counters showed every stage matched.)
        //
        // Deadlines accumulate rather than being set relative to now, so the
        // average rate holds instead of drifting by one frame's processing time
        // per frame; a stall resynchronises rather than trying to catch up.
        auto now = std::chrono::steady_clock::now();
        auto interval = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(1.0 / std::max(1, (int)fps)));

        if (!m_video_clock_running) {
            m_video_clock_running = true;
            m_video_t0            = now;
            m_next_frame_due      = now;
            m_last_matrix_time    = now;
            m_src_interval        = interval;
        }
        else {
            // Track the source's own cadence with a light IIR average, so the
            // pacer can reason about where the *next* matrix will land.
            auto gap = now - m_last_matrix_time;
            m_last_matrix_time = now;
            if (gap > std::chrono::steady_clock::duration::zero())
                m_src_interval = (m_src_interval * 7 + gap) / 8;
        }

        // Accept the matrix NEAREST each deadline, not merely the first one
        // past it.
        //
        // Taking the first frame past the deadline quantises every send to a
        // source-frame boundary and beats against the target rate: a 57.7/sec
        // source paced to 30 accepted every other matrix, giving ~34.6ms
        // spacing and an actual 27.7/sec, with the occasional double-accept
        // making the spacing irregular. Judging against the deadline minus half
        // a source interval picks whichever matrix is closest in time, which
        // both hits the target rate and keeps spacing even.
        if (now + m_src_interval / 2 < m_next_frame_due) {
            m_rate_paced_out.tick();
            return;
        }
        m_next_frame_due += interval;
        if (m_next_frame_due < now)
            m_next_frame_due = now + interval;

        auto work_t0 = std::chrono::steady_clock::now();

        CVPixelBufferRef pb = nullptr;
        if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, m_pixel_pool, &pb) != kCVReturnSuccess || !pb)
            return;

        CVPixelBufferLockBaseAddress(pb, 0);
        auto*  dst_base   = (uint8_t*)CVPixelBufferGetBaseAddress(pb);
        size_t dst_stride = CVPixelBufferGetBytesPerRow(pb);
        long   src_stride = info.dimstride[1];

        // Jitter 4-plane char is ARGB (plane 0 = alpha); kCVPixelFormatType_32BGRA
        // wants B,G,R,A - so byte i of the destination takes byte 3-i of the
        // source. Handed to vImage rather than a scalar loop: this runs on Max's
        // main thread for every frame (921,600 pixels at 720p), where it competes
        // directly with the rest of the patch, and vImage does it with SIMD.
        const uint8_t permute[4] = { 3, 2, 1, 0 };
        vImage_Buffer src_buf { (void*)data,     (vImagePixelCount)height,
                                (vImagePixelCount)width, (size_t)src_stride };
        vImage_Buffer dst_buf { (void*)dst_base, (vImagePixelCount)height,
                                (vImagePixelCount)width, dst_stride };
        vImagePermuteChannels_ARGB8888(&src_buf, &dst_buf, permute, kvImageNoFlags);

        CVPixelBufferUnlockBaseAddress(pb, 0);

        // Timestamp from the real elapsed time, not a frame counter scaled by
        // the nominal fps. A counter assumes frames are produced at exactly
        // @fps; when the source jitters (and a Jitter patch always does) that
        // assumption feeds VideoToolbox a timeline that diverges from reality.
        // 90kHz is the usual timescale for H.264 timing.
        CMTime pts = CMTimeMakeWithSeconds(
            std::chrono::duration<double>(now - m_video_t0).count(), 90000);
        ++m_frame_index;
        VTCompressionSessionEncodeFrame(m_encoder, pb, pts, kCMTimeInvalid, nullptr, nullptr, nullptr);
        CVPixelBufferRelease(pb);
        m_rate_encoded.tick();

        // How long this frame occupied Max's main thread. If this approaches
        // the frame interval the patch itself will stutter, regardless of what
        // reaches the receiver.
        m_work_ms_total += std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - work_t0).count();
        ++m_work_samples;
    }

    // A source running well above the declared rate is the most likely cause of
    // choppy playback when every counter otherwise looks perfect -- no frames
    // dropped, no encoder backlog, just a rate that beats against the target.
    // It cost a long debugging session to find, and it is invisible unless you
    // happen to compare two numbers, so the object says it out loud. Not gated
    // behind @perfstats: someone hitting this problem has no reason to have
    // turned diagnostics on.
    void check_rate_mismatch() {
        if (m_warned_rate_mismatch || !m_streaming)
            return;
        if (m_src_interval <= std::chrono::steady_clock::duration::zero())
            return;
        double src_fps = 1.0 / std::chrono::duration<double>(m_src_interval).count();
        if (src_fps > fps * 1.25) {
            cwarn << "source is delivering ~" << (int)(src_fps + 0.5) << " matrices/sec but @fps is "
                  << (int)fps << "; pacing a faster source down to that beats against it and looks "
                  << "choppy on the receiver even though no frames are being dropped. Set @fps to "
                  << "match the source (before 'start'), or slow the source down." << endl;
            m_warned_rate_mismatch = true;
        }
    }

    // Driven by the audio timer rather than the video path. Reporting from
    // inside encode_and_send() would have printed nothing at all in the very
    // case worth diagnosing -- a source that has stopped delivering matrices --
    // because the reporting code only ran when a frame arrived. The timer runs
    // regardless, so "matrices in: 0.0/sec" is now something the console can
    // actually say.
    void report_perfstats() {
        if (!perfstats)
            return;
        std::string a = m_rate_in.maybe_report("matrices in");
        if (a.empty())
            return;   // all counters share one interval; report them together
        std::string b = m_rate_encoded.maybe_report("frames encoded");
        std::string c = m_rate_sent.maybe_report("frames sent");
        // Expected to be non-zero whenever the patch runs faster than @fps:
        // this is the pacing working, not frames being lost.
        std::string d = m_rate_paced_out.maybe_report("paced out (source faster than @fps)");

        long long dropped_v = (m_session > 0) ? AirPlayTakeDroppedVideo(m_session) : 0;
        long long dropped_a = (m_session > 0) ? AirPlayTakeDroppedAudio(m_session) : 0;

        double avg_ms = (m_work_samples > 0) ? (m_work_ms_total / m_work_samples) : 0.0;
        m_work_ms_total = 0.0;
        m_work_samples  = 0;

        char ms[64];
        snprintf(ms, sizeof(ms), "%.2f ms/frame on main thread", avg_ms);

        cout << a << ", " << b << ", " << c << ", " << d
             << " | " << ms
             << " | dropped: " << dropped_v << " video bytes, "
             << dropped_a << " audio bytes" << endl;
    }

    // -----------------------------------------------------------------
    // GL texture input, via a hidden jit.gl.asyncread - same approach and
    // same rationale as jit.decklink.send~: Jitter's texture struct layout
    // isn't public, so readback is delegated to Cycling '74's own object
    // rather than hand-rolled against undocumented internals.
    // -----------------------------------------------------------------

    void handle_gl_texture(const atoms& args) {
        if (args.empty() || !ensure_gl_asyncread_helper())
            return;
        symbol texname = args[0];
        if (texname != m_gl_texture) {
            c74::max::object_attr_setsym(m_gl_asyncread_box, c74::max::gensym("texture"), texname);
            m_gl_texture = texname;
        }
    }

    bool ensure_gl_asyncread_helper() {
        if (m_gl_asyncread_box)
            return true;
        c74::max::t_object* patcher_obj = patcher();
        if (!patcher_obj) {
            cerr << "could not locate the owning patcher for the internal jit.gl.asyncread helper." << endl;
            return false;
        }
        // @automatic 1 so capture rides the real Jitter render pass. Driving it
        // from our own timer instead measured ~30x slower on the decklink
        // object - see its notes; we only ever *read* the result here.
        m_gl_asyncread_box = c74::max::newobject_sprintf(
            patcher_obj, "@maxclass jit.gl.asyncread @matrixoutput 1 @automatic 1");
        if (!m_gl_asyncread_box) {
            cerr << "could not instantiate the internal jit.gl.asyncread helper - is Jitter installed?" << endl;
            return false;
        }
        c74::max::jbox_set_hidden(m_gl_asyncread_box, 1);

        c74::max::t_symbol* out_name = c74::max::object_attr_getsym(m_gl_asyncread_box, c74::max::gensym("out_name"));
        m_gl_out_name = out_name ? symbol(out_name) : symbol("");
        if (m_gl_out_name == symbol("")) {
            cerr << "internal jit.gl.asyncread has no out_name - matrixoutput may not have taken effect." << endl;
            teardown_gl_asyncread_helper();
            return false;
        }
        m_gl_poll_timer.delay(1000.0 / std::max(1, (int)fps));
        return true;
    }

    void poll_gl_frame() {
        if (!m_gl_asyncread_box || m_gl_out_name == symbol(""))
            return;
        void* matrix = c74::max::jit_object_findregistered(m_gl_out_name);
        if (matrix && c74::max::jit_object_method(matrix, c74::max::_jit_sym_class_jit_matrix)) {
            long savelock = (long)c74::max::jit_object_method(matrix, c74::max::_jit_sym_lock, 1);
            c74::max::t_jit_matrix_info info {};
            char* bp = nullptr;
            c74::max::jit_object_method(matrix, c74::max::_jit_sym_getinfo, &info);
            c74::max::jit_object_method(matrix, c74::max::_jit_sym_getdata, &bp);
            if (bp && info.type == c74::max::_jit_sym_char && info.dimcount == 2 && info.planecount == 4)
                encode_and_send(info, (unsigned char*)bp);
            c74::max::jit_object_method(matrix, c74::max::_jit_sym_lock, (void*)savelock);
        }
    }

    void teardown_gl_asyncread_helper() {
        if (m_gl_asyncread_box) {
            c74::max::object_free(m_gl_asyncread_box);
            m_gl_asyncread_box = nullptr;
        }
        m_gl_texture  = symbol("");
        m_gl_out_name = symbol("");
    }

    // -----------------------------------------------------------------
    // Audio drain (scheduler thread)
    // -----------------------------------------------------------------

    // Produces a CONTINUOUS 44100Hz stream, padding with silence whenever the
    // MSP side hasn't supplied enough samples.
    //
    // Pushing only what happens to be available does not work. The receiver's
    // buffered-audio stream is started by StreamAudio's initial clock announce
    // and then expects samples to keep arriving:
    //
    //  - If DSP is off when 'start' runs, nothing is ever pushed, the stream
    //    starves immediately, and turning DSP on later never revives it -- the
    //    session has to be stopped and restarted. That was a real, reproducible
    //    bug.
    //  - Every transient underrun (an irregular timer tick, a resampler
    //    boundary) leaves a hole in the timeline, heard as a periodic click.
    //
    // Silence is always a better answer than a gap, so the output is paced off
    // a wall clock and topped up as needed.
    void flush_audio() {
        if (!m_streaming || !audio || m_session <= 0) {
            m_audio_clock_running = false;
            return;
        }

        m_resampler.configure(samplerate() > 0 ? samplerate() : kAudioSampleRate,
                              kAudioSampleRate, kAudioChannels);

        auto now = std::chrono::steady_clock::now();
        if (!m_audio_clock_running) {
            m_audio_clock_running = true;
            m_audio_t0            = now;
            m_audio_frames_sent   = 0;
            m_pcm_bytes.clear();
        }

        // Drain whatever MSP has produced since the last tick.
        constexpr int kChunkFrames = 2048;
        thread_local std::vector<float> chunk;
        chunk.resize((size_t)kChunkFrames * kAudioChannels);

        int got;
        while ((got = m_ring.read(chunk.data(), kChunkFrames, kAudioChannels)) > 0) {
            m_resampled.clear();
            m_resampler.process(chunk.data(), got, m_resampled);
            for (float s : m_resampled) {
                float   c = std::max(-1.0f, std::min(1.0f, s));
                int16_t v = (int16_t)(c * 32767.0f);
                m_pcm_bytes.push_back((uint8_t)(v & 0xFF));
                m_pcm_bytes.push_back((uint8_t)((v >> 8) & 0xFF));
            }
            if (got < kChunkFrames)
                break;
        }

        // Top up ONLY on genuine starvation, never to chase an exact wall-clock
        // position.
        //
        // The samples come from the audio device's clock; steady_clock is a
        // different oscillator. Padding to hit an exact wall-clock target makes
        // the two drift apart, and every few seconds the difference grows big
        // enough to insert silence into a perfectly continuous stream -- an
        // audible click at a regular interval, which is exactly what the first
        // version of this did. When samples are flowing, the device clock is
        // the authority and this function must not second-guess it.
        //
        // So: allow a generous slack band, and only synthesise silence when the
        // stream falls outside it, which in practice means MSP has genuinely
        // stopped (DSP off, or the patch disconnected).
        constexpr size_t    kBytesPerFrame = kAudioChannels * 2; // stereo S16
        constexpr long long kStarveFrames  = kAudioSampleRate / 4; // 250ms behind
        constexpr long long kLatencyCap    = kAudioSampleRate / 2; // 500ms ahead

        double    elapsed = std::chrono::duration<double>(now - m_audio_t0).count();
        long long target  = (long long)(elapsed * kAudioSampleRate);
        long long have    = m_audio_frames_sent + (long long)(m_pcm_bytes.size() / kBytesPerFrame);

        if (target - have > kStarveFrames) {
            long long pad = target - have;
            // Cap the top-up so a long stall can't synthesise an unbounded
            // block of silence in one tick.
            if (pad > kAudioSampleRate)
                pad = kAudioSampleRate;
            m_pcm_bytes.insert(m_pcm_bytes.end(), (size_t)pad * kBytesPerFrame, 0);
            m_audio_padded_frames += pad;
        }
        else if (have - target > kLatencyCap) {
            // The opposite drift: MSP is outrunning the wall clock, so the
            // pending queue grows and so does latency. Drop the oldest backlog
            // rather than let A/V sync slide indefinitely.
            size_t excess = (size_t)(have - target - kLatencyCap) * kBytesPerFrame;
            excess = std::min(excess, m_pcm_bytes.size());
            m_pcm_bytes.erase(m_pcm_bytes.begin(), m_pcm_bytes.begin() + excess);
            m_audio_frames_sent += (long long)(excess / kBytesPerFrame);
        }

        // The consumer reads whole 352-frame packets, so hand over complete
        // packets only and keep the remainder for next time.
        size_t whole = (m_pcm_bytes.size() / kAudioPacketBytes) * kAudioPacketBytes;
        if (whole > 0) {
            AirPlayPushAudio(m_session, (char*)m_pcm_bytes.data(), (int)whole);
            m_pcm_bytes.erase(m_pcm_bytes.begin(), m_pcm_bytes.begin() + whole);
            m_audio_frames_sent += (long long)(whole / kBytesPerFrame);
        }

        if (long dropped = m_ring.take_overflows())
            cwarn << "audio ring overflowed (" << dropped << " frames dropped)." << endl;

        if (perfstats && m_audio_padded_frames > 0) {
            std::string r = m_rate_audio_pad.maybe_report("audio silence-padded frames", 3.0);
            m_rate_audio_pad.tick(m_audio_padded_frames);
            m_audio_padded_frames = 0;
            if (!r.empty())
                cout << r << " (non-zero while DSP is off is expected; "
                     << "sustained non-zero while playing means MSP is underfeeding)" << endl;
        }
    }

    // -----------------------------------------------------------------
    // State
    // -----------------------------------------------------------------

    long long m_session   { 0 };
    bool      m_paired    { false };
    bool      m_streaming { false };

    std::vector<device_entry> m_discovered;

    VTCompressionSessionRef m_encoder     { nullptr };
    CVPixelBufferPoolRef    m_pixel_pool  { nullptr };
    long                    m_enc_width   { 0 };
    long                    m_enc_height  { 0 };
    long                    m_pool_width  { 0 };
    long                    m_pool_height { 0 };
    int64_t                 m_frame_index { 0 };

    c74::max::t_object* m_gl_asyncread_box { nullptr };
    symbol              m_gl_texture  { "" };
    symbol              m_gl_out_name { "" };

    audio_ring           m_ring;
    linear_resampler     m_resampler;
    std::vector<float>   m_resampled;
    std::vector<uint8_t> m_pcm_bytes;

    status_mailbox           m_mailbox;
    std::unique_ptr<queue<>> m_status_queue_ptr;

    // One counter per pipeline stage, so a shortfall can be attributed:
    // matrices in > frames encoded means the encoder is the bottleneck;
    // frames encoded > frames sent means VideoToolbox is dropping; a low
    // matrices-in rate means the source never produced them.
    rate_counter m_rate_in;
    rate_counter m_rate_encoded;
    rate_counter m_rate_sent;
    rate_counter m_rate_audio_pad;
    rate_counter m_rate_paced_out;

    // Video pacing to the declared @fps - see encode_and_send().
    bool                                  m_video_clock_running { false };
    std::chrono::steady_clock::time_point m_video_t0;
    std::chrono::steady_clock::time_point m_next_frame_due;
    std::chrono::steady_clock::time_point m_last_matrix_time;
    std::chrono::steady_clock::duration   m_src_interval {};

    double m_work_ms_total { 0.0 };
    long   m_work_samples  { 0 };

    // Wall-clock pacing for the audio timeline - see flush_audio().
    bool                                  m_audio_clock_running { false };
    std::chrono::steady_clock::time_point m_audio_t0;
    long long                             m_audio_frames_sent   { 0 };
    long long                             m_audio_padded_frames { 0 };

    bool m_warned_type   { false };
    bool m_warned_dims   { false };
    bool m_warned_planes { false };
    bool m_warned_odd    { false };
    bool m_warned_rate_mismatch { false };

    timer<> m_audio_timer { this, MIN_FUNCTION {
        flush_audio();
        check_rate_mismatch();
        report_perfstats();   // runs even when no video is arriving - see the note there
        m_audio_timer.delay(10.0);
        return {};
    }};

    timer<> m_gl_poll_timer { this, MIN_FUNCTION {
        poll_gl_frame();
        if (m_gl_asyncread_box)
            m_gl_poll_timer.delay(1000.0 / std::max(1, (int)fps));
        return {};
    }};
};

namespace {
void bridge_status_callback(long long session, int code, const char* message) {
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    auto it = g_registry.find(session);
    if (it != g_registry.end() && it->second)
        it->second->on_bridge_status(code, message);
}
} // namespace

MIN_EXTERNAL(jit_airplay_send);
