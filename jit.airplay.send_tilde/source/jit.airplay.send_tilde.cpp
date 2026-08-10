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

#include "c74_min.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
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

    attribute<int, threadsafe::no, limit::clamp> fps { this, "fps", 30,
        range { 1, 60 },
        description { "Frame rate declared to the receiver and used to pace GL texture capture." }
    };

    attribute<int, threadsafe::no, limit::clamp> bitrate { this, "bitrate", 8000,
        range { 500, 50000 },
        description { "Target H.264 bitrate in kbps." }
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

            std::string h = host.get().c_str();
            m_session = AirPlayOpen((char*)h.c_str(), port);
            if (m_session <= 0) {
                cerr << "could not connect to '" << h << "'." << endl;
                m_session = 0;
                return {};
            }
            register_session();

            if (AirPlaySupportsVideo(m_session) != 1) {
                cerr << "'" << h << "' cannot receive video (it is an audio-only AirPlay device)." << endl;
                close_session();
                return {};
            }

            // Try saved credentials before asking anyone to read a code off a TV.
            std::string pairing_id, seed;
            if (load_credentials(h, pairing_id, seed)
                && AirPlayRestoreCredentials(m_session, (char*)pairing_id.c_str(), (char*)seed.c_str()) == AIRPLAY_OK) {
                m_paired = true;
                out_status.send("paired", 1);
                return {};
            }

            if (AirPlayNeedsPIN(m_session) == 1) {
                out_status.send("pin_required", 1);
                cout << "this receiver needs pairing - send 'pair' to show its code, then 'pin <code>'." << endl;
                return {};
            }

            if (AirPlayPair(m_session, (char*)"") == AIRPLAY_OK) {
                m_paired = true;
                save_credentials(h);
                out_status.send("paired", 1);
            }
            return {};
        }
    };

    message<> pair { this, "pair",
        "Ask the receiver to display its onscreen pairing code. Follow with 'pin <code>'.",
        MIN_FUNCTION {
            if (!require_session())
                return {};
            if (AirPlayStartPINDisplay(m_session) == AIRPLAY_OK)
                out_status.send("pin_required", 1);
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

            int rc = AirPlayPair(m_session, (char*)code.c_str());
            if (rc != AIRPLAY_OK) {
                cerr << "pairing failed with code '" << code << "' - codes expire, so send 'pair' for a fresh one." << endl;
                out_status.send("paired", 0);
                return {};
            }
            m_paired = true;
            save_credentials(host.get().c_str());
            out_status.send("paired", 1);
            cout << "paired - credentials saved, future sessions will skip this step." << endl;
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

            int rc = AirPlayStart(m_session, fps, bitrate, audio ? 1 : 0);
            if (rc != AIRPLAY_OK) {
                cerr << "could not start streaming (status " << rc << ")." << endl;
                return {};
            }
            m_streaming = true;
            m_resampler.configure(samplerate() > 0 ? samplerate() : kAudioSampleRate,
                                  kAudioSampleRate, kAudioChannels);
            out_status.send("streaming", 1);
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

    void drain_status() {
        int code;
        std::string message;
        while (m_mailbox.take(code, message)) {
            if (code == AIRPLAY_OK)
                cout << message << endl;
            else
                cerr << message << endl;
            out_status.send("status", code, symbol(message));
        }
    }

    void warn_once(bool& flag, logger& stream, const char* msg) {
        if (!flag) {
            stream << msg << endl;
            flag = true;
        }
    }

    // -----------------------------------------------------------------
    // Credentials (JSON in the package's support folder)
    //
    // Deliberately a plain file rather than the Keychain: Keychain access from
    // inside Max raises a system prompt, which is exactly the wrong thing to
    // happen mid-performance. These are AirPlay pairing keys for devices on the
    // local network, not account credentials.
    // -----------------------------------------------------------------

    std::string credentials_dir() {
        const char* home = getenv("HOME");
        std::string base = home ? home : ".";
        return base + "/Documents/Max 9/Packages/jit.airplay/support";
    }

    // The package ships only an `externals` symlink, so `support/` may not
    // exist yet on a fresh install; create it lazily rather than making the
    // user do it (silently ignoring EEXIST and any race with another instance).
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

        if (!annexb.empty() && m_session > 0 && m_streaming)
            AirPlayPushVideo(m_session, (char*)annexb.data(), (int)annexb.size());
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

        CVPixelBufferRef pb = nullptr;
        if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, m_pixel_pool, &pb) != kCVReturnSuccess || !pb)
            return;

        CVPixelBufferLockBaseAddress(pb, 0);
        auto*  dst_base   = (uint8_t*)CVPixelBufferGetBaseAddress(pb);
        size_t dst_stride = CVPixelBufferGetBytesPerRow(pb);
        long   src_stride = info.dimstride[1];

        for (long y = 0; y < height; ++y) {
            const uint8_t* src = data + y * src_stride;
            uint8_t*       dst = dst_base + (size_t)y * dst_stride;
            for (long x = 0; x < width; ++x) {
                const uint8_t* s = src + x * 4;
                uint8_t*       d = dst + x * 4;
                // Jitter 4-plane char is ARGB (plane 0 = alpha);
                // kCVPixelFormatType_32BGRA wants B,G,R,A byte order.
                d[0] = s[3]; // B
                d[1] = s[2]; // G
                d[2] = s[1]; // R
                d[3] = s[0]; // A
            }
        }
        CVPixelBufferUnlockBaseAddress(pb, 0);

        CMTime pts = CMTimeMake(m_frame_index++, fps);
        VTCompressionSessionEncodeFrame(m_encoder, pb, pts, kCMTimeInvalid, nullptr, nullptr, nullptr);
        CVPixelBufferRelease(pb);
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

    void flush_audio() {
        if (!m_streaming || !audio || m_session <= 0)
            return;

        m_resampler.configure(samplerate() > 0 ? samplerate() : kAudioSampleRate,
                              kAudioSampleRate, kAudioChannels);

        constexpr int kChunkFrames = 2048;
        thread_local std::vector<float> chunk;
        chunk.resize((size_t)kChunkFrames * kAudioChannels);

        int got;
        while ((got = m_ring.read(chunk.data(), kChunkFrames, kAudioChannels)) > 0) {
            m_resampled.clear();
            m_resampler.process(chunk.data(), got, m_resampled);

            for (float s : m_resampled) {
                float c = std::max(-1.0f, std::min(1.0f, s));
                int16_t v = (int16_t)(c * 32767.0f);
                m_pcm_bytes.push_back((uint8_t)(v & 0xFF));
                m_pcm_bytes.push_back((uint8_t)((v >> 8) & 0xFF));
            }
            if (got < kChunkFrames)
                break;
        }

        // The bridge's reader blocks until a whole 1408-byte packet is
        // available, so only hand over complete packets and keep the remainder.
        size_t whole = (m_pcm_bytes.size() / kAudioPacketBytes) * kAudioPacketBytes;
        if (whole > 0) {
            AirPlayPushAudio(m_session, (char*)m_pcm_bytes.data(), (int)whole);
            m_pcm_bytes.erase(m_pcm_bytes.begin(), m_pcm_bytes.begin() + whole);
        }

        if (long dropped = m_ring.take_overflows())
            cwarn << "audio ring overflowed (" << dropped << " frames dropped)." << endl;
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

    bool m_warned_type   { false };
    bool m_warned_dims   { false };
    bool m_warned_planes { false };
    bool m_warned_odd    { false };

    timer<> m_audio_timer { this, MIN_FUNCTION {
        flush_audio();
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
