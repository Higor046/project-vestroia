// Host audio output (WASAPI shared mode). The title's XAudio2 engine submits frames of
// 256 samples x 6 channels (5.1, planar, big-endian float, 48 kHz) through
// XAudioSubmitRenderDriverFrame; they are downmixed to stereo and played here.
#include "../common.h"
#include "../kernel/thread.h"
#include "vestroia.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <thread>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <wrl/client.h>

#pragma comment(lib, "ole32.lib")

using Microsoft::WRL::ComPtr;

namespace rt
{
    namespace
    {
        constexpr uint32_t kRate = 48000;
        constexpr size_t kMaxQueuedFrames = kRate / 5; // cap latency at ~200 ms

        std::mutex s_mutex;
        std::vector<float> s_queue; // interleaved stereo
        size_t s_readPos = 0;
        std::atomic<bool> s_started{ false };
        std::atomic<bool> s_ok{ false };
        bool s_buffering = true;
        std::atomic<uint32_t> s_underruns{ 0 };
        // Player options (settings.ini [audio] volume / follow_fps; the pause menu changes them live).
        std::atomic<float> s_volume{ 1.0f };
        std::atomic<bool> s_followSetting{ true };
        std::atomic<bool> s_paused{ false }; // in-game menu: silence, the queue is not consumed

        // ---- Audio follows the video frame rate ----
        // When the game drops below 30 fps the picture runs slow while audio would stay in real
        // time (voices out of sync with the animation). The game's audio is then consumed at
        // speed = fps / 30 (0.75..1) and time-stretched without changing pitch (WSOLA), so the
        // guest mixer, paced by the host queue, produces audio at the speed of the picture.
        // Stalls (no frame for > 250 ms) are not stretched. BAKUGAN_AUDIO_FOLLOW_VIDEO=0 disables.
        constexpr int kFrameRing = 64;
        std::atomic<int64_t> s_frameTimes[kFrameRing] = {}; // QPC of the last VdSwaps
        std::atomic<uint32_t> s_frameCount{ 0 };

        // ---- achievement notice: a short rising arpeggio of our own, mixed over the game ----
        std::atomic<bool> s_chimeStart{ false };
        std::vector<float> s_chime; // mono; made on the render thread the first time
        size_t s_chimePos = 0;
        bool s_chimeOn = false;

        void MakeChime()
        {
            s_chime.assign(kRate * 9 / 10, 0.0f);
            const struct { double hz, at; } notes[] = { { 784, 0 }, { 1175, 0.09 }, { 1568, 0.18 } };
            for (auto& n : notes)
                for (size_t i = size_t(n.at * kRate); i < s_chime.size(); i++)
                {
                    double t = double(i) / kRate - n.at, w = 6.283185307179586 * n.hz * t;
                    double envelope = std::min(t / 0.01, 1.0) * std::exp(-t * 8.5);
                    s_chime[i] += float(0.13 * envelope * (std::sin(w) - std::sin(3 * w) / 9 + std::sin(5 * w) / 25)); // soft triangle
                }
            for (size_t i = 0; i < 960; i++) // no click at the end
                s_chime[s_chime.size() - 1 - i] *= float(i) / 960;
        }

        constexpr int kGrain = 1024;      // WSOLA window (frames, 21 ms)
        constexpr int kHop = kGrain / 2;  // output hop
        constexpr int kTolerance = 256;   // search +-5 ms around the nominal position
        constexpr int kCompare = 256;     // frames compared per candidate (every 2nd)
        constexpr size_t kHistory = 2048; // input frames kept behind the read position
        constexpr double kMinSpeed = 0.75;

        struct Stretcher
        {
            bool active = false;
            double speed = 1.0;    // smoothed
            double pos = 0;        // nominal input position (frames into s_queue)
            int64_t prevStart = 0; // input start of the previous grain
            float ola[kGrain * 2] = {};
            std::vector<float> ready; // finished output (interleaved), consumed from readyPos
            size_t readyPos = 0;
            float window[kGrain];
            Stretcher()
            {
                for (int n = 0; n < kGrain; n++) // periodic Hann: overlaps at 50% sum to exactly 1
                    window[n] = 0.5f - 0.5f * std::cos(6.283185307f * float(n) / float(kGrain));
            }
        } s_st;

        bool FollowVideoEnabled()
        {
            // The environment variable (tests) wins over settings.ini.
            static const int env = [] { const char* v = getenv("BAKUGAN_AUDIO_FOLLOW_VIDEO"); return v ? (v[0] == '0' ? 0 : 1) : -1; }();
            return env >= 0 ? env == 1 : s_followSetting.load();
        }

        // Video frame rate over the last 0.5 s; 0 when unknown or stalled (> 250 ms without a frame).
        double MeasuredFps(int64_t now, int64_t freq)
        {
            uint32_t count = s_frameCount.load();
            if (count < 4)
                return 0;
            int64_t last = s_frameTimes[(count - 1) % kFrameRing].load();
            if (now - last > freq / 4)
                return 0;
            int64_t first = last;
            int n = 1;
            for (int i = 2; i < kFrameRing && uint32_t(i) <= count; i++)
            {
                int64_t t = s_frameTimes[(count - i) % kFrameRing].load();
                if (now - t > freq / 2)
                    break;
                first = t;
                n = i;
            }
            if (n < 4 || last <= first)
                return 0;
            return double(n - 1) * double(freq) / double(last - first);
        }

        int64_t QueueFrames() { return int64_t(s_queue.size() / 2); }

        // One WSOLA grain (s_mutex held): returns false when there is not enough input queued.
        bool StretchGrain()
        {
            Stretcher& st = s_st;
            int64_t nominal = int64_t(st.pos);
            int64_t natural = st.prevStart + kHop; // seamless continuation of the previous grain
            int64_t lo = std::max<int64_t>(nominal - kTolerance, 0), hi = nominal + kTolerance;
            if (QueueFrames() < std::max(hi + kGrain, natural + kCompare) + 1)
                return false;
            const float* x = s_queue.data();
            int64_t best = std::clamp(natural, lo, hi);
            double bestScore = -1e30;
            for (int64_t c = lo; c <= hi; c++)
            {
                double dot = 0, energy = 1e-9;
                for (int i = 0; i < kCompare; i += 2)
                {
                    float a = x[(c + i) * 2] + x[(c + i) * 2 + 1];
                    float b = x[(natural + i) * 2] + x[(natural + i) * 2 + 1];
                    dot += double(a) * b;
                    energy += double(a) * a;
                }
                double score = dot / std::sqrt(energy);
                if (score > bestScore)
                {
                    bestScore = score;
                    best = c;
                }
            }
            for (int n = 0; n < kGrain; n++)
            {
                st.ola[n * 2] += st.window[n] * x[(best + n) * 2];
                st.ola[n * 2 + 1] += st.window[n] * x[(best + n) * 2 + 1];
            }
            st.ready.insert(st.ready.end(), st.ola, st.ola + kHop * 2);
            memmove(st.ola, st.ola + kHop * 2, kHop * 2 * sizeof(float));
            memset(st.ola + kHop * 2, 0, kHop * 2 * sizeof(float));
            st.prevStart = best;
            st.pos += kHop * st.speed;
            s_readPos = std::min(size_t(st.pos) * 2, s_queue.size());
            return true;
        }

        // Enter stretching at the read position: pretend a grain started kHop before it, so the
        // first output equals the input (that grain's fade-out half is put in the accumulator).
        void StretchEnter()
        {
            Stretcher& st = s_st;
            int64_t p = int64_t(s_readPos / 2);
            if (QueueFrames() < p + kHop)
                return;
            st.active = true;
            st.pos = double(p);
            st.prevStart = p - kHop;
            memset(st.ola, 0, sizeof(st.ola));
            for (int n = 0; n < kHop; n++)
            {
                st.ola[n * 2] = st.window[kHop + n] * s_queue[(p + n) * 2];
                st.ola[n * 2 + 1] = st.window[kHop + n] * s_queue[(p + n) * 2 + 1];
            }
            st.ready.clear();
            st.readyPos = 0;
        }

        // Leave: the accumulator holds the fade-out of the last grain, which together with the
        // fade-in of a contiguous next grain is exactly the input from prevStart + kHop on.
        void StretchLeave()
        {
            Stretcher& st = s_st;
            st.active = false;
            s_readPos = std::min(size_t(std::max<int64_t>(st.prevStart + kHop, 0)) * 2, s_queue.size());
            st.ready.clear();
            st.readyPos = 0;
        }

        void RenderThread()
        {
            SetHostThreadName("Host audio (WASAPI)");
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            ComPtr<IMMDeviceEnumerator> enumerator;
            ComPtr<IMMDevice> device;
            ComPtr<IAudioClient> client;
            ComPtr<IAudioRenderClient> render;
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) ||
                FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) ||
                FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client)))
            {
                LOGW("Host audio: no output device");
                return;
            }

            WAVEFORMATEX fmt{};
            fmt.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
            fmt.nChannels = 2;
            fmt.nSamplesPerSec = kRate;
            fmt.wBitsPerSample = 32;
            fmt.nBlockAlign = 8;
            fmt.nAvgBytesPerSec = kRate * 8;
            HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            HRESULT hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                            AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                                AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                            400000 /* 40 ms */, 0, &fmt, nullptr);
            if (FAILED(hr) || FAILED(client->SetEventHandle(event)) || FAILED(client->GetService(IID_PPV_ARGS(&render))))
            {
                LOGW("Host audio: IAudioClient::Initialize failed (0x%08lX)", hr);
                return;
            }
            UINT32 bufferFrames = 0;
            client->GetBufferSize(&bufferFrames);
            client->Start();
            s_ok = true;
            LOGI("Host audio: WASAPI %u Hz stereo, buffer %u frames", kRate, bufferFrames);

            for (;;)
            {
                WaitForSingleObject(event, 100);
                UINT32 padding = 0;
                if (FAILED(client->GetCurrentPadding(&padding)))
                    continue;
                UINT32 frames = bufferFrames - padding;
                if (!frames)
                    continue;
                const UINT32 total = frames;
                BYTE* data = nullptr;
                if (FAILED(render->GetBuffer(frames, &data)))
                    continue;
                if (s_paused)
                {
                    render->ReleaseBuffer(total, AUDCLNT_BUFFERFLAGS_SILENT);
                    continue;
                }
                float* out = reinterpret_cast<float*>(data);
                float* const outStart = out;
                {
                    std::lock_guard lock(s_mutex);
                    // Speed from the video frame rate, moved gradually (at most 0.5 per second).
                    LARGE_INTEGER now, freq;
                    QueryPerformanceCounter(&now);
                    QueryPerformanceFrequency(&freq);
                    static int64_t lastTick = now.QuadPart, lastLog = now.QuadPart;
                    double dt = double(now.QuadPart - lastTick) / double(freq.QuadPart);
                    lastTick = now.QuadPart;
                    double fps = FollowVideoEnabled() ? MeasuredFps(now.QuadPart, freq.QuadPart) : 0;
                    double target = (fps <= 0 || fps >= 28.5) ? 1.0 : std::clamp(fps / 30.0, kMinSpeed, 1.0);
                    double step = 0.5 * std::min(dt, 0.1);
                    s_st.speed += std::clamp(target - s_st.speed, -step, step);
                    if (g_traceImports && now.QuadPart - lastLog > 2 * freq.QuadPart)
                    {
                        lastLog = now.QuadPart;
                        LOGT("Host audio sync: video %.1f fps, speed %.3f%s, queue %zu frames", fps, s_st.speed,
                             s_st.active ? " (stretching)" : "", (s_queue.size() - s_readPos) / 2);
                    }
                    if (!s_st.active && s_st.speed < 0.99 && !s_buffering)
                        StretchEnter();
                    if (s_st.active)
                    {
                        UINT32 done = 0;
                        bool leave = false;
                        while (done < frames)
                        {
                            size_t have = (s_st.ready.size() - s_st.readyPos) / 2;
                            if (!have)
                            {
                                // Back to real time, or not enough input: continue in pass-through.
                                if ((s_st.speed >= 0.999 && target >= 1.0) || !StretchGrain())
                                {
                                    leave = true;
                                    break;
                                }
                                continue;
                            }
                            size_t n = std::min<size_t>(have, frames - done);
                            memcpy(out + done * 2, s_st.ready.data() + s_st.readyPos, n * 2 * sizeof(float));
                            s_st.readyPos += n * 2;
                            done += UINT32(n);
                        }
                        if (s_st.readyPos == s_st.ready.size())
                        {
                            s_st.ready.clear();
                            s_st.readyPos = 0;
                        }
                        if (leave)
                            StretchLeave();
                        out += done * 2;
                        frames -= done;
                    }
                    size_t avail = (s_queue.size() - s_readPos) / 2;
                    // prebuffer: after an underrun wait for ~40 ms of audio before resuming
                    if (s_buffering && avail >= kRate / 25)
                        s_buffering = false;
                    if (s_buffering)
                        avail = 0;
                    size_t n = std::min<size_t>(avail, frames);
                    if (n < frames && !s_buffering)
                    {
                        s_underruns++;
                        s_buffering = true;
                    }
                    memcpy(out, s_queue.data() + s_readPos, n * 2 * sizeof(float));
                    s_readPos += n * 2;
                    if (n < frames)
                        memset(out + n * 2, 0, (frames - n) * 2 * sizeof(float)); // underrun
                    // Drop consumed input, keeping kHistory frames for the stretcher's search.
                    size_t keep = s_readPos;
                    if (s_st.active)
                        keep = std::min(keep, size_t(std::max<int64_t>(s_st.prevStart, 0)) * 2);
                    keep = keep > kHistory * 2 ? (keep - kHistory * 2) & ~size_t(1) : 0;
                    if (keep > 1 << 16)
                    {
                        s_queue.erase(s_queue.begin(), s_queue.begin() + keep);
                        s_readPos -= keep;
                        s_st.pos -= double(keep / 2);
                        s_st.prevStart -= int64_t(keep / 2);
                    }
                }
                if (s_chimeStart.exchange(false))
                {
                    if (s_chime.empty())
                        MakeChime();
                    s_chimePos = 0;
                    s_chimeOn = true;
                }
                if (s_chimeOn)
                {
                    for (UINT32 i = 0; i < total && s_chimePos < s_chime.size(); i++, s_chimePos++)
                        for (int c = 0; c < 2; c++)
                            outStart[i * 2 + c] = std::clamp(outStart[i * 2 + c] + s_chime[s_chimePos], -1.0f, 1.0f);
                    s_chimeOn = s_chimePos < s_chime.size();
                }
                float volume = s_volume.load();
                if (volume < 0.999f)
                    for (UINT32 i = 0; i < total * 2; i++)
                        outStart[i] *= volume;
                render->ReleaseBuffer(total, 0);
            }
        }
    }

    // The title's mix can exceed full scale (the console output stage has headroom); hard
    // clipping is what makes it sound blown out. Linear below 0.8, smooth knee to +-1 above.
    static float SoftLimit(float x)
    {
        float a = std::fabs(x);
        if (a <= 0.8f)
            return x;
        float y = 0.8f + 0.2f * std::tanh((a - 0.8f) / 0.2f);
        return x < 0 ? -y : y;
    }

    // Called by VdSwap once per video frame (audio follows the frame rate, see Stretcher).
    void HostAudioVideoFrame()
    {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        uint32_t i = s_frameCount.load();
        s_frameTimes[i % kFrameRing].store(t.QuadPart);
        s_frameCount.store(i + 1);
    }

    // Options: volume 0..100 (perceptual curve), audio follows the frame rate, pause (silence).
    void HostAudioSetVolume(int percent)
    {
        float v = std::clamp(percent, 0, 100) / 100.0f;
        s_volume = v * v; // closer to perceived loudness than linear
    }
    void HostAudioSetFollowVideo(bool on) { s_followSetting = on; }
    void HostAudioSetPaused(bool paused) { s_paused = paused; }
    void HostAudioPlayChime() { s_chimeStart = true; }
    void HostAudioLoadSettings()
    {
        vestroia::Settings s = vestroia::LoadSettings();
        HostAudioSetVolume(s.volume);
        HostAudioSetFollowVideo(s.followFps);
        LOGI("Host audio options: volume %d%%, audio follows the frame rate %s%s", s.volume, s.followFps ? "on" : "off",
             getenv("BAKUGAN_AUDIO_FOLLOW_VIDEO") ? " (overridden by BAKUGAN_AUDIO_FOLLOW_VIDEO)" : "");
    }

    // Frames queued for the device; -1 when host audio is unavailable. The guest audio thread
    // paces itself on this (the sound card clock), so production never drifts from playback.
    int64_t HostAudioQueuedFrames()
    {
        bool expected = false;
        if (s_started.compare_exchange_strong(expected, true))
            std::thread(RenderThread).detach();
        if (!s_ok)
            return -1;
        std::lock_guard lock(s_mutex);
        return int64_t((s_queue.size() - s_readPos) / 2);
    }

    // samples: guest pointer to 6 x 256 big-endian floats (planar: FL, FR, C, LFE, SL, SR)
    void HostAudioSubmitFrame(uint32_t samples)
    {
        bool expected = false;
        if (s_started.compare_exchange_strong(expected, true))
            std::thread(RenderThread).detach();
        if (!s_ok)
            return;

        float frame[256 * 2];
        for (int i = 0; i < 256; i++)
        {
            auto ch = [&](int c)
            {
                uint32_t bits = r32(samples + (c * 256 + i) * 4);
                float f;
                memcpy(&f, &bits, 4);
                return f;
            };
            // ITU-style 5.1 -> stereo downmix, normalized so a full-scale signal on every
            // channel cannot exceed full scale (no hard clipping)
            constexpr float kNorm = 1.0f / (1.0f + 0.7071f + 0.7071f);
            float center = ch(2) * 0.7071f;
            float l = (ch(0) + center + ch(4) * 0.7071f) * kNorm;
            float r = (ch(1) + center + ch(5) * 0.7071f) * kNorm;
            // titles mostly mix to front L/R only: restore their level when the rest is silent
            if (ch(2) == 0.0f && ch(4) == 0.0f && ch(5) == 0.0f)
            {
                l = ch(0);
                r = ch(1);
            }
            frame[i * 2] = SoftLimit(l);
            frame[i * 2 + 1] = SoftLimit(r);
        }

        // level meter (trace): RMS + clipped samples over ~2 s
        static double sumSq = 0;
        static uint32_t meterFrames = 0, clipped = 0;
        for (float v : frame)
        {
            sumSq += double(v) * v;
            clipped += (v >= 1.0f || v <= -1.0f);
        }
        if (++meterFrames >= 375)
        {
            if (g_traceImports)
                LOGT("Host audio level: RMS %.4f, clipped %u, underruns %u", std::sqrt(sumSq / (meterFrames * 512.0)),
                     clipped, s_underruns.exchange(0));
            sumSq = 0;
            meterFrames = 0;
            clipped = 0;
        }

        std::lock_guard lock(s_mutex);
        size_t queued = (s_queue.size() - s_readPos) / 2;
        if (queued > kMaxQueuedFrames)
            return; // host is behind: drop rather than build up latency
        s_queue.insert(s_queue.end(), frame, frame + 512);
    }
}
