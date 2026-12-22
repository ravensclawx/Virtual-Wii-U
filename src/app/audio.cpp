#include "debug/switches.h"
#include "app/audio.h"
#include <SDL3/SDL.h>
#include <vector>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace app {

Audio::Audio() = default;
Audio::~Audio() { Shutdown(); }

// How many channels the host's default output device has (2 when it cannot be asked).
static int HostOutputChannels() {
    SDL_AudioSpec spec{};
    int frames = 0;
    if (!SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, &frames)) return 2;
    return spec.channels > 0 ? spec.channels : 2;
}

bool Audio::Init(int sampleRate, bool surround) {
    if (out_) return true;
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "512");
    if (!SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        std::fprintf(stderr, "[AUDIO] SDL_InitSubSystem(AUDIO) failed: %s\n", SDL_GetError());
        return false;
    }
    // Six channels only for a surround television and a host output that has six of its own (SDL's order for
    // six: front left, front right, front centre, low frequencies, back left, back right). ASSUMPTION: that a
    // device with six channels or more has its first six wired as 5.1 loudspeakers.
    const int hostChannels = surround ? HostOutputChannels() : 2;
    outChannels_ = hostChannels >= 6 ? 6 : 2;
    const SDL_AudioSpec spec{SDL_AUDIO_S16, outChannels_, sampleRate};
    out_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, [](void* self, SDL_AudioStream* stream, int additional, int) {
        auto* a = static_cast<Audio*>(self);
        const int frames = additional / (2 * a->outChannels_);
        if (frames <= 0) return;
        a->mixBuf_.resize(size_t(frames) * size_t(a->outChannels_));
        a->Mix(a->mixBuf_.data(), frames);
        SDL_PutAudioStreamData(stream, a->mixBuf_.data(), frames * 2 * a->outChannels_);
    }, this);
    if (!out_) { std::fprintf(stderr, "[AUDIO] the host's output could not be opened: %s\n", SDL_GetError()); return false; }
    SDL_ResumeAudioStreamDevice(out_);
    std::printf("[AUDIO] output open: %d Hz, %d channels\n", sampleRate, outChannels_);
    if (surround) std::printf("[AUDIO] the host's output device has %d channels: six-channel sound from the television is %s\n", hostChannels,
                              outChannels_ == 6 ? "played on six" : "mixed down to two");
    return true;
}

std::vector<std::string> Audio::ListMicrophones() {
    std::vector<std::string> out;
    if (!SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO)) return out;
    int count = 0;
    SDL_AudioDeviceID* devs = SDL_GetAudioRecordingDevices(&count);
    for (int i = 0; devs && i < count; i++) {
        if (const char* name = SDL_GetAudioDeviceName(devs[i]); name && *name) out.emplace_back(name);
    }
    SDL_free(devs);
    return out;
}

void Audio::Microphone(bool wanted, void (*give)(const int16_t*, int), const std::string& device) {
    static Uint64 s_retryAt = 0;
    if (!wanted) {
        if (mic_) {
            SDL_DestroyAudioStream(mic_);
            mic_ = nullptr;
            std::printf("[AUDIO] the host's microphone is closed\n");
        }
        micDevice_.clear();
        micFailed_ = false;
        s_retryAt = 0;
        return;
    }
    if (mic_ && device == micDevice_) return;
    if (mic_) {
        SDL_DestroyAudioStream(mic_);
        mic_ = nullptr;
        micFailed_ = false;
        s_retryAt = 0;
    }
    if (micFailed_ && device == micDevice_ && SDL_GetTicks() < s_retryAt) return;
    micDevice_ = device;
    micFailed_ = false;
    s_retryAt = SDL_GetTicks() + 2000;
    if (!SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO)) { micFailed_ = true; return; }
    SDL_AudioDeviceID devId = SDL_AUDIO_DEVICE_DEFAULT_RECORDING;
    if (!device.empty()) {
        int count = 0;
        SDL_AudioDeviceID* devs = SDL_GetAudioRecordingDevices(&count);
        for (int i = 0; devs && i < count; i++) {
            const char* name = SDL_GetAudioDeviceName(devs[i]);
            if (name && device == name) { devId = devs[i]; break; }
        }
        SDL_free(devs);
    }
    micGive_ = give;
    const SDL_AudioSpec spec{SDL_AUDIO_S16, 1, 48000};
    mic_ = SDL_OpenAudioDeviceStream(devId, &spec, [](void* self, SDL_AudioStream* stream, int, int) {
        auto* a = static_cast<Audio*>(self);
        int16_t buf[1024];
        // Drain all converted bytes available in the stream rather than capping by raw input `additional`.
        for (;;) {
            const int got = SDL_GetAudioStreamData(stream, buf, int(sizeof buf));
            if (got <= 0) break;
            a->micGive_(buf, got / 2);
        }
    }, this);
    if (!mic_) {
        micFailed_ = true;
        std::fprintf(stderr, "[AUDIO] the host's microphone could not be opened: %s\n", SDL_GetError());
        return;
    }
    SDL_ResumeAudioStreamDevice(mic_);
    const char* name = SDL_GetAudioDeviceName(SDL_GetAudioStreamDevice(mic_));
    std::printf("[AUDIO] the host's microphone is open for the GamePad's: %s\n", name ? name : "default");
}

void Audio::Shutdown() {
    if (mic_) { SDL_DestroyAudioStream(mic_); mic_ = nullptr; }
    if (out_) { SDL_DestroyAudioStream(out_); out_ = nullptr; }
}

void Audio::Ring::Write(const int16_t* frames, int n) {
    uint32_t at = w.load(std::memory_order_relaxed);
    const int space = int(kRing) - 1 - Have();
    n = std::min(n, space);   // a full ring loses the newest
    for (int i = 0; i < n; i++) {
        for (int c = 0; c < ch; c++) buf[size_t(at) * size_t(ch) + size_t(c)] = frames[i * ch + c];
        at = (at + 1) % kRing;
    }
    w.store(at, std::memory_order_release);
}

int Audio::Ring::FindStretchLag() const {
    constexpr int kMinLag = 720, kMaxLag = 1680; // 15..35 ms at 48 kHz
    const uint32_t at = r.load(std::memory_order_relaxed);
    auto monoAt = [&](uint32_t idx) -> double {
        const int16_t* p = &buf[size_t(idx % kRing) * size_t(ch)];
        return ch >= 2 ? 0.5 * (double(p[0]) + double(p[1])) : double(p[0]);
    };
    auto corr = [&](int lag) -> double {
        double dot = 0.0, e0 = 1.0, e1 = 1.0;
        const uint32_t base = (at + kRing - uint32_t(lag)) % kRing;
        for (int i = 0; i < kXfade; i += 4) {
            const double a = monoAt(at + uint32_t(i));
            const double b = monoAt(base + uint32_t(i));
            dot += a * b; e0 += a * a; e1 += b * b;
        }
        return dot / std::sqrt(e0 * e1);
    };
    int bestLag = 1200;
    double bestScore = -2.0;
    for (int lag = kMinLag; lag <= kMaxLag; lag += 8) {
        const double sc = corr(lag);
        if (sc > bestScore) { bestScore = sc; bestLag = lag; }
    }
    const int lo = std::max(kMinLag, bestLag - 8), hi = std::min(kMaxLag, bestLag + 8);
    for (int lag = lo; lag <= hi; lag++) {
        const double sc = corr(lag);
        if (sc > bestScore) { bestScore = sc; bestLag = lag; }
    }
    return bestLag;
}

bool Audio::Ring::ApplyStretch(int lag) {
    const int have = Have();
    if (lag < kXfade || lag > 2048 || played < uint32_t(lag) || have < kXfade + 2 || have + lag >= int(kRing) - 2048) return false;
    const uint32_t at = r.load(std::memory_order_relaxed);
    const uint32_t rew = (at + kRing - uint32_t(lag)) % kRing;
    for (int i = 0; i < kXfade; i++) {
        const float w = float(0.5 - 0.5 * std::cos(3.14159265358979323846 * double(i) / double(kXfade)));
        const int16_t* a = &buf[size_t((at + uint32_t(i)) % kRing) * size_t(ch)];
        const int16_t* b = &buf[size_t((rew + uint32_t(i)) % kRing) * size_t(ch)];
        for (int c = 0; c < ch; c++) xfade[size_t(i) * size_t(ch) + size_t(c)] = float(a[c]) * (1.0f - w) + float(b[c]) * w;
    }
    xfadePos = 0;
    xfadeLen = kXfade;
    // Advance past the crossfaded `kXfade` frames so after `xfade` drains, normal reads continue seamlessly at `rew + kXfade`.
    r.store((rew + uint32_t(kXfade)) % kRing, std::memory_order_release);
    // Keep `played` accurate to the remaining valid history behind the rewound read pointer.
    const uint32_t rewound = uint32_t(lag - kXfade);
    played = played > rewound ? played - rewound : 0u;
    frac = 0.0;
    return true;
}

bool Audio::Ring::Read(double step, float* out) {
    if (xfadePos < xfadeLen) {
        const float* src = &xfade[size_t(xfadePos) * size_t(ch)];
        for (int c = 0; c < ch; c++) out[c] = src[c];
        xfadePos++;
        return true;
    }
    uint32_t at = r.load(std::memory_order_relaxed);
    int have = Have();
    if (have < 2) return false;
    const uint32_t next = (at + 1) % kRing;
    const int16_t* a = &buf[size_t(at) * size_t(ch)];
    const int16_t* b = &buf[size_t(next) * size_t(ch)];
    for (int c = 0; c < ch; c++) out[c] = float(a[c] + (b[c] - a[c]) * frac);
    frac += step;
    while (frac >= 1.0 && have > 1) { frac -= 1.0; at = (at + 1) % kRing; have--; if (played < kRing) played++; }
    r.store(at, std::memory_order_release);
    return true;
}

void Audio::PushSamplesBe16(const uint8_t* data, size_t numBytes, int channels) {
    if (!out_ || !data || (channels != 2 && channels != kTvChannels)) return;
    const size_t frameBytes = size_t(channels) * 2;
    int16_t block[256 * kTvChannels];
    for (size_t i = 0; i + frameBytes <= numBytes; ) {
        int n = 0;
        for (; n < 256 && i + frameBytes <= numBytes; n++, i += frameBytes) {
            // The stream's order (right, left; centre, low frequencies; surround right, surround left) to the ring's.
            static constexpr int from[kTvChannels] = { 1, 0, 2, 3, 5, 4 };
            for (int c = 0; c < kTvChannels; c++) {
                const size_t at = i + size_t(from[c]) * 2;
                block[n * kTvChannels + c] = from[c] < channels ? int16_t((data[at] << 8) | data[at + 1]) : int16_t(0);
            }
        }
        tv_.Write(block, n);
    }
}

// The host's audio thread.
void Audio::Mix(int16_t* out, int frames) {
    if (auto take = padTake_.load(std::memory_order_relaxed)) {
        int16_t tmp[1024 * 2];
        for (;;) {
            const int n = take(tmp, std::min(1024, int(kRing) - 1 - pad_.Have()));
            if (n <= 0) break;
            pad_.Write(tmp, n);
        }
    }
    if (auto take = remoteTake_.load(std::memory_order_relaxed)) {
        int16_t tmp[1024];
        for (int n; (n = take(tmp, std::min(1024, int(kRing) - 1 - remote_.Have()))) > 0;) remote_.Write(tmp, n);
        if (!remotePlaying_ && remote_.Have() >= 2 && (remoteWait_ += frames) >= 2880) remotePlaying_ = true;
        if (const int have = remote_.Have(); have > 4 * kTarget) remote_.Drop(have - kTarget);
    }
    int haveTv = tv_.Have() + (tv_.xfadeLen - tv_.xfadePos);
    int havePad = pad_.Have() + (pad_.xfadeLen - pad_.xfadePos);
    if (haveTv > 4 * kTarget) {   // far behind (the machine ran ahead of the host's clock): catch up at once
        tv_.Drop(tv_.Have() - kTarget);
        haveTv = tv_.Have();
        tvFill_ = haveTv;
        padPlaying_ = false;
    }
    // Start playback once the ring has built a healthy 75 ms lead (`kTarget * 3 / 4`), and only
    // engage WSOLA time-stretch when approaching underrun (< 33 ms, `kTarget / 3`). That hysteresis
    // ensures WSOLA never triggers on normal 100%-speed jitter right after startup.
    if (!tvPlaying_ && haveTv >= kTarget * 3 / 4) { tvPlaying_ = true; tvFill_ = haveTv; tv_.frac = 0; tv_.xfadePos = tv_.xfadeLen = 0; tv_.played = 0; padPlaying_ = false; }
    // When guest runs below 100% speed (e.g. during heavy scenes or Wii U Chat calls), smoothly
    // time-stretch with a pitch-locked 10 ms Hann WSOLA grain before the ring can run dry.
    if (tvPlaying_ && haveTv < kTarget / 3 && tv_.xfadePos >= tv_.xfadeLen) {
        const int lag = tv_.FindStretchLag();
        if (tv_.ApplyStretch(lag)) {
            stretched_++;
            haveTv = tv_.Have() + (tv_.xfadeLen - tv_.xfadePos);
            if (padPlaying_ && pad_.xfadePos >= pad_.xfadeLen && havePad < kTarget / 2) {
                const int padLag = pad_.FindStretchLag();
                if (pad_.ApplyStretch(padLag)) havePad = pad_.Have() + (pad_.xfadeLen - pad_.xfadePos);
            }
        }
    }
    if (padPlaying_ && havePad < kTarget / 3 && pad_.xfadePos >= pad_.xfadeLen) {
        const int lag = pad_.FindStretchLag();
        if (pad_.ApplyStretch(lag)) havePad = pad_.Have() + (pad_.xfadeLen - pad_.xfadePos);
    }
    tvFill_ += 0.01 * (haveTv - tvFill_);   // slowly: a second or so, so that the pitch never moves audibly
    // The GamePad's sound joins with as much waiting as the television's has, and is kept there.
    if (padPlaying_ && tvPlaying_ && std::abs(havePad - haveTv) > kTarget * 3 / 2) { padPlaying_ = false; padResync_++; }
    if (!padPlaying_ && tvPlaying_ && havePad >= haveTv && havePad >= 2) {
        if (const int drop = pad_.Have() - haveTv; drop > 0) pad_.Drop(drop);
        havePad = pad_.Have();
        padPlaying_ = true; padFill_ = havePad; pad_.frac = tv_.frac;
    }
    // With no sound from the television at all (the console is off and the GamePad is in its own menu) the
    // GamePad's sound plays alone, paced by its own waiting; it joins the television's again when that starts.
    if (!padPlaying_ && !tvPlaying_ && haveTv == 0 && havePad >= kTarget * 3 / 4) { padPlaying_ = true; padFill_ = havePad; pad_.frac = 0; pad_.xfadePos = pad_.xfadeLen = 0; pad_.played = 0; }
    const bool padAlone = padPlaying_ && !tvPlaying_;
    if (padAlone && havePad < kTarget / 3 && pad_.xfadePos >= pad_.xfadeLen) {
        const int lag = pad_.FindStretchLag();
        if (pad_.ApplyStretch(lag)) havePad = pad_.Have() + (pad_.xfadeLen - pad_.xfadePos);
    }
    if (!tvPlaying_ && havePad > 4 * kTarget) { pad_.Drop(pad_.Have() - kTarget); havePad = pad_.Have(); padFill_ = havePad; }
    padFill_ += 0.01 * (havePad - padFill_);

    // At most 0.2 % (3 cents) for the pair, and 0.05 % more between the two.
    const double tvStep = 1.0 + 0.002 * std::clamp((tvFill_ - kTarget) / (kTarget / 2.0), -1.0, 1.0);
    const double padStep = padAlone ? 1.0 + 0.002 * std::clamp((padFill_ - kTarget) / (kTarget / 2.0), -1.0, 1.0)
                                    : tvStep + 0.0005 * std::clamp((padFill_ - tvFill_) / 480.0, -1.0, 1.0);
    const bool muted = muted_.load(std::memory_order_relaxed);
    const bool tvActive = !muted && tvOn_.load(std::memory_order_relaxed);
    const bool padActive = !muted && padOn_.load(std::memory_order_relaxed);
    // When both TV and GamePad play into the host's single output, apply -3 dB equal-power scaling so
    // identical streams (like Wii U Chat voice + SFX) don't double-sum into hard clipping.
    constexpr float kMinus3dB = 0.70710678f;
    const float dualScale = (tvActive && padActive && tvPlaying_ && padPlaying_) ? kMinus3dB : 1.0f;
    const float tvGain = tvActive ? tvVolume_.load(std::memory_order_relaxed) * dualScale : 0.0f;
    const float padGain = padActive ? dualScale : 0.0f;
    // The television's six channels are front left, front right, centre, low frequencies, surround left,
    // surround right; with two-channel sound the last four are silent.
    // On six host channels each goes to its own loudspeaker (SDL's order for six is the same). On two they are
    // mixed down by the coefficients of ITU-R BS.775: left + 0.7071 centre + 0.7071 surround left, and the same
    // on the right; the low-frequency channel is left out, as that recommendation has it. (A choice of ours: a
    // real television with two loudspeakers would have told the console so and been sent two channels.) The
    // GamePad's loudspeaker is heard from the front pair.
    auto clip = [](float v) -> int16_t {
        constexpr float kKnee = 26000.0f;
        constexpr float kHead = 32767.0f - kKnee;
        const float av = std::abs(v);
        if (av > kKnee) {
            const float over = av - kKnee;
            const float limited = kKnee + (kHead * over) / (kHead + over);
            v = v >= 0.0f ? limited : -limited;
        }
        return int16_t(std::clamp(v, -32768.0f, 32767.0f));
    };
    for (int i = 0; i < frames; i++) {
        float t[kTvChannels] = {}, p[2] = {};
        if (tvPlaying_ && !tv_.Read(tvStep, t)) { tvPlaying_ = false; padPlaying_ = false; dry_++; for (float& v : t) v = 0; }
        if (padPlaying_ && !pad_.Read(padStep, p)) { padPlaying_ = false; p[0] = p[1] = 0; }
        float rem = 0;
        if (remotePlaying_ && !remote_.Read(1.0, &rem)) { remotePlaying_ = false; remoteWait_ = 0; remote_.Drop(remote_.Have()); rem = 0; }
        if (muted) rem = 0;
        if (outChannels_ == 6) {
            int16_t* o = out + i * 6;
            o[0] = clip(t[0] * tvGain + p[0] * padGain + rem);
            o[1] = clip(t[1] * tvGain + p[1] * padGain + rem);
            for (int c = 2; c < 6; c++) o[c] = clip(t[c] * tvGain);
        } else {
            const float l = t[0] + kMinus3dB * (t[2] + t[4]), r = t[1] + kMinus3dB * (t[2] + t[5]);
            out[i * 2] = clip(l * tvGain + p[0] * padGain + rem);
            out[i * 2 + 1] = clip(r * tvGain + p[1] * padGain + rem);
        }
    }
    if (++blocks_ >= 470) {   // about every 5 s
        static const bool stats = debug::Value("audio.stats") != nullptr;
        if (stats) std::printf("[AUDIO] waiting: television %.0f, GamePad %.0f frames (target %d); rate %.4f / %.4f; stretched %u times, ran out %u times, GamePad realigned %u times\n",
                               tvFill_, padPlaying_ ? padFill_ : 0.0, kTarget, tvStep, padStep, stretched_, dry_, padResync_);
        blocks_ = dry_ = padResync_ = stretched_ = 0;
    }
}

} // namespace app
