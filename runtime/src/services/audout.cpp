// audout:u - PCM output. Buffers are played through waveOut; without an audio device (or on other
// systems, for now) they are released after the time they would have taken.
// With a device, a buffer goes back to the game a cushion (60 ms) before it has finished playing (the data
// is copied), so the device always has that much queued: the game hands over only a few short
// buffers, and one late frame would otherwise leave the device empty and the sound would crackle.
// B3_AUDIO_DUMP=<file.wav> also writes everything appended (mixed down to stereo) to a WAV file.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include "../ipc.hpp"
#include "../memory.hpp"
#include "../runtime.hpp"

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <mmeapi.h>
#endif

namespace rt {
namespace {

using Clock = std::chrono::steady_clock;
// B3_AUDIO_CUSHION=<ms> overrides it (0 gives buffers back only once played).
uint64_t cushion_ms() {
    static const uint64_t ms = [] {
        const char* e = std::getenv("B3_AUDIO_CUSHION");
        return e ? std::strtoull(e, nullptr, 10) : 60ull;
    }();
    return ms;
}

// Streaming WAV writer for B3_AUDIO_DUMP; the header is rewritten every second, so a killed
// process still leaves a valid file.
class WavDump {
public:
    static WavDump* get(uint32_t rate) {
        static WavDump* d = [rate]() -> WavDump* {
            const char* p = std::getenv("B3_AUDIO_DUMP");
            return p ? new WavDump(p, rate) : nullptr;
        }();
        return d;
    }
    void write(const std::vector<int16_t>& pcm) {
        std::lock_guard g(m_);
        if (!f_) return;
        std::fseek(f_, 0, SEEK_END);
        std::fwrite(pcm.data(), 2, pcm.size(), f_);
        bytes_ += (uint32_t)(pcm.size() * 2);
        if (bytes_ - header_at_ >= rate_ * 4) header();
    }

private:
    WavDump(const char* path, uint32_t rate) : f_(std::fopen(path, "wb")), rate_(rate) {
        if (f_) header();
    }
    void header() {
        uint8_t h[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0};
        auto put = [&](int at, uint32_t v) { std::memcpy(h + at, &v, 4); };
        put(4, 36 + bytes_), put(24, rate_), put(28, rate_ * 4);
        h[32] = 4, h[34] = 16;
        std::memcpy(h + 36, "data", 4);
        put(40, bytes_);
        std::fseek(f_, 0, SEEK_SET);
        std::fwrite(h, 1, sizeof h, f_);
        std::fflush(f_);
        header_at_ = bytes_;
    }
    std::mutex m_;
    std::FILE* f_;
    uint32_t rate_, bytes_ = 0, header_at_ = 0;
};

// Shared with the worker thread, which outlives the session by a moment.
struct Stream {
    struct Buffer {
        uint64_t tag = 0, frames = 0;
        uint64_t end_frame = 0;  // device position at which it has played (with a device)
        bool released = false;   // given back to the game (the device may still be playing it)
        std::vector<int16_t> pcm;
        Clock::time_point end{};  // used without a device
#ifdef _WIN32
        WAVEHDR hdr{};
#endif
    };
    std::mutex m;
    std::deque<std::unique_ptr<Buffer>> playing;
    std::deque<uint64_t> released;
    std::shared_ptr<KEvent> event = std::make_shared<KEvent>();
    uint32_t rate = 48000, channels = 2;
    uint64_t played = 0;
    uint64_t written = 0;     // frames written to the device since it was last reset
    uint64_t underruns = 0;   // times the device ran out of queued sound
    bool device_busy = false;
    float volume = 1.0f;
    bool started = false, closed = false;
    Clock::time_point clock_end = Clock::now();
#ifdef _WIN32
    HWAVEOUT dev = nullptr;
#endif

    void open() {
#ifdef _WIN32
        if (std::getenv("B3_MUTE")) return;
        WAVEFORMATEX f{};
        f.wFormatTag = WAVE_FORMAT_PCM;
        f.nChannels = 2;  // surround is mixed down
        f.nSamplesPerSec = rate;
        f.wBitsPerSample = 16;
        f.nBlockAlign = 4;
        f.nAvgBytesPerSec = rate * 4;
        if (waveOutOpen(&dev, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) dev = nullptr;
        if (dev && !started) waveOutPause(dev);
        if (!dev) log("[audout] no audio device, running silently");
#endif
    }
    void set_started(bool on) {
        std::lock_guard g(m);
        started = on;
        clock_end = Clock::now();
        for (auto& b : playing) b->end = clock_end += duration(b->frames);
#ifdef _WIN32
        if (dev) on ? waveOutRestart(dev) : waveOutPause(dev);
#endif
    }
    Clock::duration duration(uint64_t frames) const {
        return std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(frames * 1000000000ull / rate));
    }
    void append(uint64_t tag, std::vector<uint8_t> raw) {
        std::lock_guard g(m);
        auto b = std::make_unique<Buffer>();
        b->tag = tag;
        b->frames = raw.size() / (2 * channels);
        b->pcm.resize(b->frames * 2);
        const auto* s = reinterpret_cast<const int16_t*>(raw.data());
        for (uint64_t i = 0; i < b->frames; i++, s += channels) {
            float l = s[0], r = channels > 1 ? s[1] : s[0];
            if (channels >= 6) {  // front left/right, centre, LFE, back left/right
                l = (l + 0.707f * s[2] + 0.707f * s[4]) * 0.6f;
                r = (r + 0.707f * s[2] + 0.707f * s[5]) * 0.6f;
            }
            b->pcm[i * 2] = (int16_t)std::clamp(l * volume, -32768.0f, 32767.0f);
            b->pcm[i * 2 + 1] = (int16_t)std::clamp(r * volume, -32768.0f, 32767.0f);
        }
        if (WavDump* d = WavDump::get(rate)) d->write(b->pcm);
        clock_end = std::max(clock_end, Clock::now()) + duration(b->frames);
        b->end = clock_end;
#ifdef _WIN32
        if (dev) {
            written += b->frames;
            b->end_frame = written;
            b->hdr.lpData = reinterpret_cast<LPSTR>(b->pcm.data());
            b->hdr.dwBufferLength = (DWORD)(b->pcm.size() * 2);
            if (waveOutPrepareHeader(dev, &b->hdr, sizeof b->hdr) != MMSYSERR_NOERROR ||
                waveOutWrite(dev, &b->hdr, sizeof b->hdr) != MMSYSERR_NOERROR)
                b->hdr.dwFlags = WHDR_DONE;
        }
#endif
        playing.push_back(std::move(b));
    }
    // Whether the device (or, without one, the clock) is done with the buffer's memory.
    bool done(const Buffer& b) const {
#ifdef _WIN32
        if (dev) return b.hdr.dwFlags & WHDR_DONE;
#endif
        return started && Clock::now() >= b.end;
    }
    // Device position in frames since the last reset.
    uint64_t position() const {
#ifdef _WIN32
        MMTIME t{TIME_SAMPLES};
        if (dev && waveOutGetPosition(dev, &t, sizeof t) == MMSYSERR_NOERROR && t.wType == TIME_SAMPLES)
            return t.u.sample;
#endif
        return 0;
    }
    // Gives buffers back to the game (with a device, cushion_ms() early) and frees those the device
    // has finished. Returns whether any were given back.
    bool collect(bool all) {
        bool any = false;
        const uint64_t cushion = (uint64_t)rate * cushion_ms() / 1000;
        const uint64_t pos = position();
        for (auto& p : playing) {
            Buffer& b = *p;
            if (b.released) continue;
#ifdef _WIN32
            const bool due = dev ? b.end_frame <= pos + cushion || done(b) : done(b);
#else
            const bool due = done(b);
#endif
            if (!all && !due) break;
            played += b.frames;
            released.push_back(b.tag);
            b.released = true;
            any = true;
        }
        while (!playing.empty() && playing.front()->released && (all || done(*playing.front()))) {
#ifdef _WIN32
            if (dev) waveOutUnprepareHeader(dev, &playing.front()->hdr, sizeof(WAVEHDR));
#endif
            playing.pop_front();
        }
#ifdef _WIN32
        // An underrun: the device has played everything it was given while started.
        const bool busy = dev && started && !playing.empty();
        if (dev && started && device_busy && !busy) underruns++;
        device_busy = busy;
#endif
        return any;
    }
    // Buffers the game still counts as queued.
    size_t queued() const {
        return (size_t)std::count_if(playing.begin(), playing.end(), [](auto& b) { return !b->released; });
    }
    bool flush() {
        std::lock_guard g(m);
#ifdef _WIN32
        if (dev) {
            waveOutReset(dev);  // marks every buffer as done, and the position back to 0
            written = 0;
            if (!started) waveOutPause(dev);
        }
#endif
        clock_end = Clock::now();
        return collect(true);
    }
};

class AudioOut : public ServiceObject {
public:
    AudioOut(uint32_t rate, uint32_t channels) : ServiceObject("audout:IAudioOut") {
        s_->rate = rate;
        s_->channels = channels;
        s_->open();
        on(0, "GetAudioOutState", [this](IpcCtx& c) { c.push<uint32_t>(s_->started ? 0 : 1); });
        on(1, "Start", [this](IpcCtx&) { s_->set_started(true); });
        on(2, "Stop", [this](IpcCtx&) { s_->set_started(false); });
        for (uint32_t id : {3u, 7u})
            on(id, "AppendAudioOutBuffer", [this](IpcCtx& c) {
                struct { uint64_t next, samples, capacity, size, offset; } b{};
                auto in = c.read_in(0);
                std::memcpy(&b, in.data(), std::min(in.size(), sizeof b));
                uint64_t tag = c.pop<uint64_t>();
                std::vector<uint8_t> pcm(std::min<uint64_t>(b.size, 4 << 20));
                if (!pcm.empty()) std::memcpy(pcm.data(), memory().ptr(b.samples + b.offset), pcm.size());
                s_->append(tag, std::move(pcm));
            });
        on(4, "RegisterBufferEvent", [this](IpcCtx& c) { c.copy_out.push_back(kernel().new_handle(s_->event)); });
        for (uint32_t id : {5u, 8u})
            on(id, "GetReleasedAudioOutBuffers", [this](IpcCtx& c) {
                std::lock_guard g(s_->m);
                std::vector<uint64_t> tags(c.out_buf(0).size / 8, 0);
                uint32_t n = 0;
                for (; n < tags.size() && !s_->released.empty(); n++) {
                    tags[n] = s_->released.front();
                    s_->released.pop_front();
                }
                if (!tags.empty()) c.write_out(0, tags.data(), tags.size() * 8);
                c.push<uint32_t>(n);
            });
        on(6, "ContainsAudioOutBuffer", [this](IpcCtx& c) {
            uint64_t tag = c.pop<uint64_t>();
            std::lock_guard g(s_->m);
            c.push<uint8_t>(std::any_of(s_->playing.begin(), s_->playing.end(),
                                        [&](auto& b) { return !b->released && b->tag == tag; }));
        });
        on(9, "GetAudioOutBufferCount", [this](IpcCtx& c) {
            std::lock_guard g(s_->m);
            c.push<uint32_t>((uint32_t)s_->queued());
        });
        on(10, "GetAudioOutPlayedSampleCount", [this](IpcCtx& c) {
            std::lock_guard g(s_->m);
            c.push<uint64_t>(s_->played);
        });
        on(11, "FlushAudioOutBuffers", [this](IpcCtx& c) {
            bool any = s_->flush();
            if (any) kernel().signal_locked(*s_->event);
            c.push<uint8_t>(any);
        });
        on(12, "SetAudioOutVolume", [this](IpcCtx& c) { s_->volume = c.pop<float>(); });
        on(13, "GetAudioOutVolume", [this](IpcCtx& c) { c.push<float>(s_->volume); });
        std::thread([s = s_] {
            uint64_t reported = 0;
            auto report_at = Clock::now();
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                bool any;
                {
                    std::lock_guard g(s->m);
                    if (s->closed) break;
                    any = s->collect(false);
                    if (Clock::now() >= report_at) {  // every 5 s, when there were new ones
                        if (s->underruns != reported)
                            log("[audout] %llu underruns so far", (unsigned long long)s->underruns);
                        reported = s->underruns;
                        report_at = Clock::now() + std::chrono::seconds(5);
                    }
                }
                if (any) kernel().signal(*s->event);
            }
            s->flush();
#ifdef _WIN32
            if (s->dev) waveOutClose(s->dev);
#endif
        }).detach();
    }
    ~AudioOut() override {
        std::lock_guard g(s_->m);
        s_->closed = true;
    }

private:
    std::shared_ptr<Stream> s_ = std::make_shared<Stream>();
};

class AudioOutManager : public ServiceObject {
public:
    AudioOutManager() : ServiceObject("audout:u") {
        for (uint32_t id : {0u, 2u})
            on(id, "ListAudioOuts", [](IpcCtx& c) {
                write_name(c);
                c.push<uint32_t>(1);
            });
        for (uint32_t id : {1u, 3u})
            on(id, "OpenAudioOut", [](IpcCtx& c) {
                uint32_t rate = c.pop<uint32_t>(), channels = c.pop<uint16_t>();
                if (!rate) rate = 48000;
                if (channels != 1 && channels != 6) channels = 2;
                log("[audout] open: %u Hz, %u channels", rate, channels);
                write_name(c);
                c.push<uint32_t>(rate);
                c.push<uint32_t>(channels);
                c.push<uint32_t>(2);  // PCM16
                c.push<uint32_t>(1);  // stopped
                c.push_object(std::make_shared<AudioOut>(rate, channels));
            });
    }

private:
    static void write_name(IpcCtx& c) {
        char name[0x100] = "DeviceOut";
        c.write_out(0, name, sizeof name);
    }
};

const bool registered = [] {
    register_service("audout:u", [] { return std::make_shared<AudioOutManager>(); });
    return true;
}();

}  // namespace
}  // namespace rt
