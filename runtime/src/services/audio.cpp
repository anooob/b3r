// audren:u (audio renderer) and hwopus (Opus decoder), SILENT for now: nothing is decoded, mixed or played.
// The renderer keeps the timing part honest, because games wait for it: voices consume
// their wave buffers at their sample rate, and the system event fires every 5 ms frame.
// Struct offsets follow Eden's audio_core/renderer (yuzu / Eden Emulator Project).
// Bayonetta 3 itself only uses the audio device part; it mixes its own sound and plays it via audout.
#include <algorithm>
#include <chrono>
#include <thread>

#include "../ipc.hpp"
#include "../runtime.hpp"

namespace rt {
namespace {

constexpr uint32_t R_AUDIO_INVALID_UPDATE = 0x5499;  // audio: (42 << 9) | 153
constexpr uint32_t R_OPUS_BUFFER_TOO_SMALL = 0x66F;  // opus: (3 << 9) | 111
constexpr auto kFrame = std::chrono::milliseconds(5);

struct RendererParams {  // AudioRendererParameterInternal
    uint32_t sample_rate, sample_count, mixes, sub_mixes, voices, sinks, effects, perf_frames;
    uint8_t voice_drop, unk21, rendering_device, execution_mode;
    uint32_t splitter_infos;
    int32_t splitter_destinations;
    uint32_t external_context_size, revision;
};
static_assert(sizeof(RendererParams) == 0x34);

uint32_t revision_number(uint32_t magic) { return (magic >> 24) - '0'; }  // "REV0" + n

template <class T>
T rd(const uint8_t* p, size_t off) {
    T v;
    std::memcpy(&v, p + off, sizeof v);
    return v;
}
template <class T>
void wr(std::vector<uint8_t>& b, size_t off, T v) {
    if (off + sizeof v <= b.size()) std::memcpy(b.data() + off, &v, sizeof v);
}

// One voice: a ring of four wave buffers played back to back.
struct Voice {
    struct Wave {
        bool valid = false, loop = false, stream_ended = false;
        int32_t loop_count = 0;
        uint32_t length = 0, loop_length = 0;
    } wave[4];
    uint64_t played = 0;
    uint32_t consumed = 0, index = 0, offset = 0;
    int32_t loops = 0;
    double fraction = 0, rate = 0;  // source samples per second
    bool playing = false;

    void end_wave() {
        Wave& w = wave[index];
        w.valid = false;
        if (w.stream_ended) played = 0;
        loops = 0;
        offset = 0;
        index = (index + 1) % 4;
        consumed++;
    }
    void flush() {
        for (int i = 0; i < 4 && wave[index].valid; i++) end_wave();
        played = 0;
        fraction = 0;
    }
    void advance(uint64_t frames) {
        if (!playing) return;
        fraction += rate * 0.005 * (double)frames;
        auto n = (uint64_t)fraction;
        fraction -= (double)n;
        while (n && wave[index].valid) {
            Wave& w = wave[index];
            uint32_t len = loops ? w.loop_length : w.length;
            auto step = (uint32_t)std::min<uint64_t>(n, len > offset ? len - offset : 0);
            offset += step;
            played += step;
            n -= step;
            if (offset < len) break;
            if (w.loop && w.loop_length && (w.loop_count < 0 || loops < w.loop_count)) {
                offset = 0;
                loops++;
                if (w.loop_count < 0) loops = 1;
            } else {
                end_wave();
            }
        }
    }
};

class AudioRenderer : public ServiceObject {
public:
    explicit AudioRenderer(const RendererParams& p)
        : ServiceObject("audren:IAudioRenderer"), p_(p), rev_(revision_number(p.revision)), voices_(p.voices) {
        on(0, "GetSampleRate", [this](IpcCtx& c) { c.push<uint32_t>(p_.sample_rate); });
        on(1, "GetSampleCount", [this](IpcCtx& c) { c.push<uint32_t>(p_.sample_count); });
        on(2, "GetMixBufferCount", [this](IpcCtx& c) { c.push<uint32_t>(p_.mixes); });
        on(3, "GetState", [this](IpcCtx& c) { c.push<uint32_t>(active_ ? 0 : 1); });
        on(4, "RequestUpdate", [this](IpcCtx& c) { update(c); });
        on(10, "RequestUpdateAuto", [this](IpcCtx& c) { update(c); });
        on(5, "Start", [this](IpcCtx&) {
            active_ = true;
            last_ = std::chrono::steady_clock::now();
        });
        on(6, "Stop", [this](IpcCtx&) { active_ = false; });
        on(7, "QuerySystemEvent", [this](IpcCtx& c) { c.copy_out.push_back(kernel().new_handle(event_)); });
        on(8, "SetRenderingTimeLimit", [this](IpcCtx& c) { time_limit_ = c.pop<uint32_t>(); });
        on(9, "GetRenderingTimeLimit", [this](IpcCtx& c) { c.push<uint32_t>(time_limit_); });
        stub(11, "ExecuteAudioRendererRendering");
        on(12, "SetVoiceDropParameter", [this](IpcCtx& c) { drop_ = c.pop<float>(); });
        on(13, "GetVoiceDropParameter", [this](IpcCtx& c) { c.push<float>(drop_); });
        std::thread([ev = std::weak_ptr<KEvent>(event_)] {
            for (auto next = std::chrono::steady_clock::now();;) {
                next = std::max(next + kFrame, std::chrono::steady_clock::now());
                std::this_thread::sleep_until(next);
                auto e = ev.lock();
                if (!e) return;
                kernel().signal(*e);
            }
        }).detach();
    }

private:
    void update_voice(Voice& v, const uint8_t* in, bool v2) {
        if (!in[9]) {  // not in use
            v.playing = false;
            return;
        }
        if (in[8]) v = Voice{};  // is_new
        const size_t waves = v2 ? 0x78 : 0x60, flush_at = v2 ? 0x171 : 0x159;
        v.rate = rd<uint32_t>(in, 0x0C) * (double)rd<float>(in, 0x1C);
        for (int i = 0; i < 4; i++) {
            const uint8_t* w = in + waves + i * 0x38;
            if (w[0x1A]) continue;  // already sent
            auto start = rd<int32_t>(w, 0x10), end = rd<int32_t>(w, 0x14);
            Voice::Wave& o = v.wave[i];
            o.valid = true;
            o.length = end > start ? (uint32_t)(end - start) : 0;
            o.loop = w[0x18] != 0;
            o.stream_ended = w[0x19] != 0;
            o.loop_count = rev_ >= 8 ? rd<int32_t>(w, 0x1C) : -1;
            auto ls = rd<uint32_t>(w, 0x30), le = rd<uint32_t>(w, 0x34);
            o.loop_length = rev_ >= 8 && le > ls ? le - ls : o.length;
        }
        for (int n = in[flush_at]; n > 0 && v.wave[v.index].valid; n--) v.end_wave();
        uint8_t state = in[0x0A];  // 0 started, 1 stopped, 2 paused
        if (state == 1) v.flush();
        v.playing = state == 0;
    }

    void update(IpcCtx& c) {
        auto in = c.read_in(0);
        std::vector<uint8_t> out(c.out_buf(0).size, 0);
        if (in.size() < 0x40 || out.size() < 0x40) {
            c.result = R_AUDIO_INVALID_UPDATE;
            return;
        }
        auto hdr = [&](int i) { return (size_t)rd<uint32_t>(in.data(), 4 * i); };
        const size_t behaviour = hdr(1), pools = hdr(2), voices = hdr(3), resources = hdr(4), effects = hdr(5);
        const size_t pools_at = 0x40 + behaviour, voices_at = pools_at + pools + resources, effects_at = voices_at + voices;
        const bool v2 = !voices_.empty() && voices == voices_.size() * 0x188;
        const size_t stride = v2 ? 0x188 : 0x170;
        if (effects_at + effects > in.size() || voices != voices_.size() * stride) {
            log("[audren] unexpected update layout (voices 0x%zx for %zu)", voices, voices_.size());
            c.result = R_AUDIO_INVALID_UPDATE;
            return;
        }

        if (active_) {
            auto frames = (std::chrono::steady_clock::now() - last_) / kFrame;
            last_ += frames * kFrame;
            frames_ += (uint64_t)frames;
            for (Voice& v : voices_) v.advance((uint64_t)frames);
        }

        size_t pos = 0x40;
        auto section = [&](int header_index, size_t size) {
            wr<uint32_t>(out, 4 * header_index, (uint32_t)size);
            size_t at = pos;
            pos += size;
            return at;
        };
        size_t at = section(2, pools / 0x20 * 0x10);
        for (size_t i = 0; i < pools / 0x20; i++) {
            auto state = rd<uint32_t>(in.data(), pools_at + i * 0x20 + 0x10);
            // RequestDetach -> Detached, RequestAttach -> Attached
            wr<uint32_t>(out, at + i * 0x10, state == 2 ? 3 : state == 4 ? 5 : 0);
        }
        at = section(3, voices_.size() * 0x10);
        for (size_t i = 0; i < voices_.size(); i++) {
            Voice& v = voices_[i];
            update_voice(v, in.data() + voices_at + i * stride, v2);
            wr<uint64_t>(out, at + i * 0x10, v.played);
            wr<uint32_t>(out, at + i * 0x10 + 8, v.consumed);
        }
        const size_t effect_stride = rev_ >= 9 ? 0x90 : 0x10;
        at = section(5, effects / 0xC0 * effect_stride);
        for (size_t i = 0; i < effects / 0xC0; i++)
            wr<uint8_t>(out, at + i * effect_stride, in[effects_at + i * 0xC0] ? 3 : 4);  // Used : Removed
        section(7, p_.sinks * 0x20);
        section(8, 0x10);   // performance: no history
        section(1, 0xB0);   // behaviour: no errors
        if (rev_ >= 5) wr<uint64_t>(out, section(10, 0x10), frames_);
        wr<uint32_t>(out, 0, rd<uint32_t>(in.data(), 0));
        wr<uint32_t>(out, 0x3C, (uint32_t)pos);
        if (pos > out.size()) log("[audren] update reply needs 0x%zx bytes, the game gave 0x%zx", pos, out.size());
        c.write_out(0, out.data(), out.size());
        kernel().clear_locked(*event_);
    }

    RendererParams p_;
    uint32_t rev_, time_limit_ = 100;
    float drop_ = 1.0f;
    bool active_ = false;
    uint64_t frames_ = 0;
    std::chrono::steady_clock::time_point last_ = std::chrono::steady_clock::now();
    std::vector<Voice> voices_;
    std::shared_ptr<KEvent> event_ = std::make_shared<KEvent>();
};

class AudioDevice : public ServiceObject {
public:
    explicit AudioDevice(uint32_t revision) : ServiceObject("audren:IAudioDevice") {
        event_->sig = true;
        auto list = [usb = revision_number(revision) >= 4](IpcCtx& c) {
            std::vector<const char*> names{"AudioStereoJackOutput", "AudioBuiltInSpeakerOutput", "AudioTvOutput"};
            if (usb) names.push_back("AudioUsbDeviceOutput");
            c.push<int32_t>(write_names(c, names));
        };
        on(0, "ListAudioDeviceName", list);
        on(6, "ListAudioDeviceNameAuto", list);
        on(14, "ListAudioOutputDeviceName", [](IpcCtx& c) {
            c.push<int32_t>(write_names(c, {"AudioBuiltInSpeakerOutput", "AudioTvOutput", "AudioExternalOutput"}));
        });
        for (uint32_t id : {1u, 7u}) on(id, "SetAudioDeviceOutputVolume", [this](IpcCtx& c) { volume_ = c.pop<float>(); });
        for (uint32_t id : {2u, 8u}) on(id, "GetAudioDeviceOutputVolume", [this](IpcCtx& c) { c.push<float>(volume_); });
        for (uint32_t id : {3u, 10u, 13u})
            on(id, "GetActiveAudioDeviceName", [](IpcCtx& c) { write_names(c, {"AudioTvOutput"}); });
        for (uint32_t id : {4u, 11u, 12u})
            on(id, "QueryAudioDeviceEvent", [this](IpcCtx& c) { c.copy_out.push_back(kernel().new_handle(event_)); });
        on(5, "GetActiveChannelCount", [](IpcCtx& c) { c.push<uint32_t>(2); });
    }

private:
    static int32_t write_names(IpcCtx& c, const std::vector<const char*>& names) {  // 0x100 bytes each
        size_t n = std::min(names.size(), (size_t)(c.out_buf(0).size / 0x100));
        std::vector<uint8_t> b(n * 0x100, 0);
        for (size_t i = 0; i < n; i++) std::memcpy(&b[i * 0x100], names[i], std::strlen(names[i]));
        c.write_out(0, b.data(), b.size());
        return (int32_t)n;
    }
    float volume_ = 1.0f;
    std::shared_ptr<KEvent> event_ = std::make_shared<KEvent>();
};

class AudioRendererManager : public ServiceObject {
public:
    AudioRendererManager() : ServiceObject("audren:u") {
        on(0, "OpenAudioRenderer", [](IpcCtx& c) {
            auto p = c.pop<RendererParams>();
            log("[audren] silent renderer: revision %u, %u Hz, %u voices, %u effects, %u sinks",
                revision_number(p.revision), p.sample_rate, p.voices, p.effects, p.sinks);
            c.push_object(std::make_shared<AudioRenderer>(p));
        });
        on(1, "GetWorkBufferSize", [](IpcCtx& c) {
            // Only the game's allocation depends on this, the silent renderer needs no memory.
            auto p = c.pop<RendererParams>();
            uint64_t size = 0x40000 + (uint64_t)p.voices * 0x800 + (uint64_t)p.effects * 0x400 +
                            ((uint64_t)p.sinks + p.sub_mixes + 1) * (p.mixes + 6) * 240 * 4;
            c.push<uint64_t>((size + 0xFFF) & ~0xFFFull);
        });
        on(2, "GetAudioDeviceService", [](IpcCtx& c) { c.push_object(std::make_shared<AudioDevice>(0x31564552)); });
        on(4, "GetAudioDeviceServiceWithRevisionInfo",
           [](IpcCtx& c) { c.push_object(std::make_shared<AudioDevice>(c.pop<uint32_t>())); });
    }
};

// hwopus: packets are parsed for their length and duration, the PCM output is silence.
class OpusDecoder : public ServiceObject {
public:
    OpusDecoder(uint32_t rate, uint32_t channels) : ServiceObject("hwopus:IHardwareOpusDecoder"), rate_(rate), channels_(channels) {
        for (uint32_t id : {1u, 3u}) stub(id, "SetContext");
        for (uint32_t id : {0u, 2u, 4u, 5u, 6u, 7u, 8u, 9u})
            on(id, "DecodeInterleaved", [this, perf = id >= 4](IpcCtx& c) { decode(c, perf); });
    }

private:
    // Duration in samples per channel (RFC 6716 section 3.1 and 3.2).
    uint32_t packet_samples(const uint8_t* p, size_t size) const {
        if (!size) return 0;
        const uint32_t config = p[0] >> 3, code = p[0] & 3;
        static const uint16_t silk[] = {100, 200, 400, 600}, hybrid[] = {100, 200}, celt[] = {25, 50, 100, 200};  // 1/10 ms
        uint32_t tenths = config < 12 ? silk[config & 3] : config < 16 ? hybrid[config & 1] : celt[config & 3];
        uint32_t frames = code == 0 ? 1 : code < 3 ? 2 : size > 1 ? p[1] & 63 : 0;
        return frames * (uint32_t)((uint64_t)rate_ * tenths / 10000);
    }
    void decode(IpcCtx& c, bool perf) {
        auto in = c.read_in(0);
        uint32_t size = in.size() >= 8 ? (uint32_t)in[0] << 24 | in[1] << 16 | in[2] << 8 | in[3] : 0;  // big endian
        if (in.size() < 8 || size > in.size() - 8) {
            c.result = R_OPUS_BUFFER_TOO_SMALL;
            return;
        }
        uint32_t samples = packet_samples(in.data() + 8, size);
        std::vector<uint8_t> pcm((size_t)samples * channels_ * 2, 0);
        if (pcm.size() > c.out_buf(0).size) {
            c.result = R_OPUS_BUFFER_TOO_SMALL;
            return;
        }
        if (!pcm.empty()) c.write_out(0, pcm.data(), pcm.size());
        c.push<uint32_t>(size + 8);
        c.push<uint32_t>(samples);
        if (perf) c.push<uint64_t>(0);  // time taken
    }
    uint32_t rate_, channels_;
};

class OpusDecoderManager : public ServiceObject {
public:
    OpusDecoderManager() : ServiceObject("hwopus") {
        // Stereo and mono decoders pass their parameters inline, multi-stream ones in a buffer.
        for (uint32_t id : {0u, 4u})
            on(id, "OpenHardwareOpusDecoder", [](IpcCtx& c) {
                auto rate = c.pop<uint32_t>(), channels = c.pop<uint32_t>();
                c.push_object(std::make_shared<OpusDecoder>(rate, channels));
            });
        for (uint32_t id : {2u, 6u})
            on(id, "OpenHardwareOpusDecoderForMultiStream", [](IpcCtx& c) {
                auto b = c.read_in(0);
                b.resize(std::max<size_t>(b.size(), 8));
                c.push_object(std::make_shared<OpusDecoder>(rd<uint32_t>(b.data(), 0), rd<uint32_t>(b.data(), 4)));
            });
        for (uint32_t id : {1u, 3u, 5u, 7u, 8u, 9u})
            on(id, "GetWorkBufferSize", [](IpcCtx& c) { c.push<uint32_t>(0x20000); });  // not used by this decoder
    }
};

const bool registered = [] {
    register_service("audren:u", [] { return std::make_shared<AudioRendererManager>(); });
    register_service("hwopus", [] { return std::make_shared<OpusDecoderManager>(); });
    return true;
}();

}  // namespace
}  // namespace rt
