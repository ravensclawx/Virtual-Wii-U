// The host's sound output. The emulated world has loudspeakers in the television, the GamePad and the Wii Remote; the
// host has one output, so all are mixed into it here. (What follows is about the first two.)
//
// Both carry sound on the emulated world's clock, and the GamePad's is the console's GamePad sound about 30 ms
// later (the time the stream takes). The mixer keeps that relation: it holds the same amount of each waiting,
// so what leaves together was made together. One slow rate correction, too small to hear (at most 0.2 %), keeps
// the amount waiting at its target against the host's own clock; when the machine falls behind for longer than
// that covers and it runs out, there is silence until it has built up again.
//
// The television's sound has two channels or six (5.1, when the television of the settings is the surround
// capable one and the console is set to Surround). Six are played on six channels of the host's output when its
// device has that many, and are otherwise mixed down to two here: see Mix.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct SDL_AudioStream;

namespace app {

class Audio {
public:
    Audio();
    ~Audio();

    // `surround`: the television can be sent six channels; the host's output is then opened with six if its
    // device has them.
    bool Init(int sampleRate = 48000, bool surround = false);
    void Shutdown();
    bool IsReady() const { return out_ != nullptr; }

    // The television: interleaved big-endian 16-bit samples, as the console's audio interface sends them, two
    // channels (right, left) or six (front right, front left, centre, low frequencies, surround right, surround
    // left): console/latte/dsp_interface.h says where that order comes from. From the machine's thread.
    void PushSamplesBe16(const uint8_t* data, size_t numBytes, int channels = 2);
    // The GamePad's loudspeaker: `take` hands over up to `max` stereo frames made since it was last asked and
    // returns how many. It is called from the host's audio thread.
    void SetPadSource(int (*take)(int16_t* out, int max)) { padTake_.store(take); }

    // The Wii Remote's loudspeaker, in the same way but one channel. Its sounds are short and come over the radio in
    // small pieces: each is begun once 60 ms have passed since its first piece, and played until none is left.
    void SetRemoteSource(int (*take)(int16_t* out, int max)) { remoteTake_.store(take); }

    // The host's microphone, standing in for the GamePad's: opened while `wanted` (the GamePad's software has
    // its microphone on), closed otherwise. What it hears goes to `give` (48 kHz, 16 bits, one channel) from
    // the host's audio thread. From the main thread.
    void Microphone(bool wanted, void (*give)(const int16_t* samples, int count), const std::string& device = {});
    static std::vector<std::string> ListMicrophones();

    void SetTvVolume(float v) { tvVolume_.store(v); }               // the television's volume control, 0..1
    void SetMuted(bool m) { muted_.store(m); }
    void SetSpeakers(bool tv, bool pad) { tvOn_.store(tv); padOn_.store(pad); }   // which of the two is heard

private:
    static constexpr uint32_t kRing = 32768;      // frames
    static constexpr int kTarget = 4800;          // frames kept waiting: 100 ms
    // The television's ring always holds six: front left, front right, centre, low frequencies, surround left,
    // surround right (two-channel sound: the last four silent).
    static constexpr int kTvChannels = 6;
    struct Ring {
        explicit Ring(int channels) : ch(channels), buf(size_t(kRing) * size_t(channels)), xfade(size_t(kXfade) * size_t(channels)) {}
        static constexpr int kXfade = 480;        // 10 ms Hann crossfade for WSOLA time-stretch
        const int ch;                             // channels to a frame
        std::vector<int16_t> buf;
        std::vector<float> xfade;                 // blended overlap-add head (audio thread only)
        int xfadePos = 0, xfadeLen = 0;
        uint32_t played = 0;                      // frames read since start/reset (valid history depth behind `r`)
        std::atomic<uint32_t> w{0}, r{0};
        double frac = 0;                          // the reader's position between two frames
        int Have() const { return int((w.load(std::memory_order_acquire) + kRing - r.load(std::memory_order_relaxed)) % kRing); }
        void Write(const int16_t* frames, int n);
        void Drop(int n) { r.store((r.load() + uint32_t(n)) % kRing); xfadePos = xfadeLen = 0; played = 0; }
        // Find best pitch-locked WSOLA lag in [720..1680] frames behind `r`.
        int FindStretchLag() const;
        // Rewind `r` by `lag` frames with a 10 ms Hann crossfade in `xfade` so playback never runs dry when guest < 100%.
        bool ApplyStretch(int lag);
        // One output frame (`ch` values) at `step` input frames per output frame. False when the ring has run out.
        bool Read(double step, float* out);
    };
    void Mix(int16_t* out, int frames);

    SDL_AudioStream* out_ = nullptr;        // the host's output and microphone (SDL3 streams)
    SDL_AudioStream* mic_ = nullptr;
    void (*micGive_)(const int16_t*, int) = nullptr;
    std::vector<int16_t> mixBuf_;
    std::string micDevice_;
    bool micFailed_ = false;
    Ring tv_{kTvChannels}, pad_{2}, remote_{1};
    int remoteWait_ = 0; bool remotePlaying_ = false;   // frames passed since a sound's first piece
    std::atomic<int (*)(int16_t*, int)> remoteTake_{nullptr};
    int outChannels_ = 2;                         // the host's output as it was opened: 2 or 6
    bool tvPlaying_ = false, padPlaying_ = false;
    double tvFill_ = 0, padFill_ = 0;             // smoothed amounts waiting
    std::atomic<int (*)(int16_t*, int)> padTake_{nullptr};
    std::atomic<float> tvVolume_{1.0f};
    std::atomic<bool> muted_{false}, tvOn_{true}, padOn_{true};
    uint32_t blocks_ = 0, dry_ = 0, stretched_ = 0, padResync_ = 0;
};

} // namespace app
