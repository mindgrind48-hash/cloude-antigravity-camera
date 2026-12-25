#pragma once
// WASAPI Audio Engine:
// - Receives iPhone PCM16 audio (PT_AUDIO)
// - Optional PC Microphone & System Loopback capture + mixer
// - Live Listen monitoring to any chosen Windows output device (headphones/speakers/VB-Cable)
// - Real-time L/R Peak & RMS dB VU meters + Noise Gate + Soft Limiter
// - Feeds mixed 48 kHz stereo PCM16 into local MP4 recorder / RTMP pipe
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "json_mini.h"

using Microsoft::WRL::ComPtr;

struct AudioDeviceInfo {
    std::wstring id;
    std::string name;
};

class PcAudioEngine {
public:
    std::function<void(const int16_t* stereo, size_t frames)> onMixedAudio;

    // Settings
    std::atomic<bool> liveListen{false};
    std::atomic<bool> mutePhone{false};
    std::atomic<bool> mixPcMic{false};
    std::atomic<bool> mixLoopback{false};
    std::atomic<float> phoneVol{1.0f};
    std::atomic<float> pcMicVol{1.0f};
    std::atomic<float> loopbackVol{0.7f};
    std::atomic<float> monitorVol{0.8f};
    std::atomic<float> noiseGateDb{-55.0f};   // -70 (off) to -20 dB
    std::atomic<int> bufferMs{30};            // 10 ... 120 ms live listen latency

    // Live meters (dBFS -60 ... 0)
    std::atomic<float> peakL{-60.0f}, peakR{-60.0f};
    std::atomic<float> rmsL{-60.0f}, rmsR{-60.0f};
    std::atomic<uint32_t> phoneRate{48000};
    std::atomic<uint16_t> phoneCh{1};

    std::vector<AudioDeviceInfo> outputs;
    std::vector<AudioDeviceInfo> inputs;
    int selectedOutput = 0; // 0 = Default
    int selectedInput = 0;  // 0 = Default

    ~PcAudioEngine() { Stop(); }

    void EnumerateDevices() {
        outputs.clear(); outputs.push_back({L"", "Default Output (Speakers / Headphones)"});
        inputs.clear();  inputs.push_back({L"", "Default PC Microphone"});
        ComPtr<IMMDeviceEnumerator> en;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return;
        EnumFlow(en.Get(), eRender, outputs);
        EnumFlow(en.Get(), eCapture, inputs);
    }

    void Start() {
        if (running_.exchange(true)) return;
        EnumerateDevices();
        playThread_ = std::thread([this] { RenderLoop(); });
        micThread_ = std::thread([this] { CaptureLoop(false); });
        loopThread_ = std::thread([this] { CaptureLoop(true); });
    }

    void Stop() {
        if (!running_.exchange(false)) return;
        if (playThread_.joinable()) playThread_.join();
        if (micThread_.joinable()) micThread_.join();
        if (loopThread_.joinable()) loopThread_.join();
    }

    void RestartDevices() { restartFlag_.store(true); }

    /// Called from network thread with decoded iPhone PCM16 samples.
    void PushPhonePcm(const int16_t* pcm, size_t frames, uint32_t sr, uint16_t ch) {
        if (frames == 0 || ch == 0) return;
        phoneRate.store(sr);
        phoneCh.store(ch);
        bool mute = mutePhone.load();
        float vol = mute ? 0.0f : phoneVol.load();
        float gateLin = (noiseGateDb.load() <= -68.0f) ? 0.0f : std::pow(10.0f, noiseGateDb.load() / 20.0f);

        // Resample crudely (linear) if phone is 44.1 kHz into 48 kHz internal bus
        double ratio = (double)sr / 48000.0;
        size_t outFrames = (sr == 48000) ? frames : (size_t)std::max<double>(1.0, frames / ratio);
        std::vector<float> stereo(outFrames * 2);
        float maxL = 0, maxR = 0, sumL = 0, sumR = 0;

        for (size_t i = 0; i < outFrames; ++i) {
            size_t idx = (sr == 48000) ? i : std::min(frames - 1, (size_t)(i * ratio));
            float l = pcm[idx * ch] / 32768.0f;
            float r = (ch > 1 ? pcm[idx * ch + 1] : pcm[idx * ch]) / 32768.0f;
            float mag = std::max(std::fabs(l), std::fabs(r));
            // Smooth simple noise gate envelope
            gateEnv_ = (mag > gateLin) ? (gateEnv_ * 0.6f + 0.4f) : (gateEnv_ * 0.995f);
            float g = vol * (gateLin > 0.0f ? gateEnv_ : 1.0f);
            l = std::tanh(l * g);
            r = std::tanh(r * g);
            stereo[i * 2] = l;
            stereo[i * 2 + 1] = r;
            maxL = std::max(maxL, std::fabs(l));
            maxR = std::max(maxR, std::fabs(r));
            sumL += l * l; sumR += r * r;
        }
        auto toDb = [](float v) { return v <= 0.0001f ? -60.0f : std::max(-60.0f, 20.0f * std::log10(v)); };
        peakL.store(std::max(toDb(maxL), peakL.load() - 1.5f));
        peakR.store(std::max(toDb(maxR), peakR.load() - 1.5f));
        rmsL.store(toDb(std::sqrt(sumL / outFrames)));
        rmsR.store(toDb(std::sqrt(sumR / outFrames)));

        std::lock_guard<std::mutex> lk(mu_);
        for (float s : stereo) phoneQ_.push_back(s);
        // Keep queue bounded so latency never drifts above ~250ms
        constexpr size_t kMaxSamples = 48000 * 2 / 4;
        while (phoneQ_.size() > kMaxSamples) phoneQ_.pop_front();
    }

private:
    static void EnumFlow(IMMDeviceEnumerator* en, EDataFlow flow, std::vector<AudioDeviceInfo>& out) {
        ComPtr<IMMDeviceCollection> col;
        if (FAILED(en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col))) return;
        UINT cnt = 0; col->GetCount(&cnt);
        for (UINT i = 0; i < cnt; ++i) {
            ComPtr<IMMDevice> dev;
            if (FAILED(col->Item(i, &dev))) continue;
            LPWSTR id = nullptr;
            if (FAILED(dev->GetId(&id)) || !id) continue;
            std::wstring wid(id); CoTaskMemFree(id);
            std::string name = "Audio Device";
            ComPtr<IPropertyStore> ps;
            if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &ps))) {
                static const PROPERTYKEY kFriendlyName = {
                    { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14
                };
                PROPVARIANT v; PropVariantInit(&v);
                if (SUCCEEDED(ps->GetValue(kFriendlyName, &v)) && v.vt == VT_LPWSTR && v.pwszVal) {
                    name = js::WideToUtf8(v.pwszVal);
                }
                PropVariantClear(&v);
            }
            out.push_back({wid, name});
        }
    }

    ComPtr<IMMDevice> OpenDevice(IMMDeviceEnumerator* en, EDataFlow flow, const std::wstring& id) {
        ComPtr<IMMDevice> dev;
        if (!id.empty() && SUCCEEDED(en->GetDevice(id.c_str(), &dev))) return dev;
        en->GetDefaultAudioEndpoint(flow, eConsole, &dev);
        return dev;
    }

    void RenderLoop() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        while (running_) {
            restartFlag_.store(false);
            ComPtr<IMMDeviceEnumerator> en;
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) {
                Sleep(500); continue;
            }
            std::wstring outId;
            if (selectedOutput > 0 && selectedOutput < (int)outputs.size()) outId = outputs[selectedOutput].id;
            ComPtr<IMMDevice> dev = OpenDevice(en.Get(), eRender, outId);
            if (!dev) { Sleep(500); continue; }
            ComPtr<IAudioClient> ac;
            if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&ac))) { Sleep(500); continue; }

            WAVEFORMATEX* mixFmt = nullptr;
            if (FAILED(ac->GetMixFormat(&mixFmt)) || !mixFmt) { Sleep(500); continue; }
            REFERENCE_TIME dur = (REFERENCE_TIME)std::max(10, std::min(120, bufferMs.load())) * 10000;
            DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
            WAVEFORMATEX want{};
            want.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
            want.nChannels = 2;
            want.nSamplesPerSec = 48000;
            want.wBitsPerSample = 32;
            want.nBlockAlign = 8;
            want.nAvgBytesPerSec = 48000 * 8;
            if (FAILED(ac->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, dur, 0, &want, nullptr))) {
                CoTaskMemFree(mixFmt); Sleep(500); continue;
            }
            CoTaskMemFree(mixFmt);

            UINT32 bufFrames = 0; ac->GetBufferSize(&bufFrames);
            ComPtr<IAudioRenderClient> rc;
            if (FAILED(ac->GetService(IID_PPV_ARGS(&rc)))) { Sleep(500); continue; }
            ac->Start();

            std::vector<int16_t> mixPcm;
            while (running_ && !restartFlag_.load()) {
                UINT32 pad = 0;
                if (FAILED(ac->GetCurrentPadding(&pad))) break;
                UINT32 avail = (bufFrames > pad) ? (bufFrames - pad) : 0;
                if (avail < 240) { Sleep(4); continue; }
                BYTE* dst = nullptr;
                if (FAILED(rc->GetBuffer(avail, &dst))) break;
                auto* out = reinterpret_cast<float*>(dst);
                bool monitor = liveListen.load();
                float mVol = monitor ? monitorVol.load() : 0.0f;
                float micV = mixPcMic.load() ? pcMicVol.load() : 0.0f;
                float lpV = mixLoopback.load() ? loopbackVol.load() : 0.0f;
                mixPcm.resize(avail * 2);

                std::lock_guard<std::mutex> lk(mu_);
                for (UINT32 i = 0; i < avail; ++i) {
                    float pl = 0, pr = 0, ml = 0, mr = 0, ll = 0, lr = 0;
                    if (phoneQ_.size() >= 2) { pl = phoneQ_.front(); phoneQ_.pop_front(); pr = phoneQ_.front(); phoneQ_.pop_front(); }
                    if (micQ_.size() >= 2)   { ml = micQ_.front(); micQ_.pop_front(); mr = micQ_.front(); micQ_.pop_front(); }
                    if (loopQ_.size() >= 2)  { ll = loopQ_.front(); loopQ_.pop_front(); lr = loopQ_.front(); loopQ_.pop_front(); }
                    float l = std::tanh(pl + ml * micV + ll * lpV);
                    float r = std::tanh(pr + mr * micV + lr * lpV);
                    mixPcm[i * 2] = (int16_t)(std::max(-1.0f, std::min(1.0f, l)) * 32767.0f);
                    mixPcm[i * 2 + 1] = (int16_t)(std::max(-1.0f, std::min(1.0f, r)) * 32767.0f);
                    // Monitor phone + PC mic (don't echo system loopback back to speakers!)
                    float monL = std::tanh(pl + ml * micV) * mVol;
                    float monR = std::tanh(pr + mr * micV) * mVol;
                    out[i * 2] = monL;
                    out[i * 2 + 1] = monR;
                }
                rc->ReleaseBuffer(avail, 0);
                if (onMixedAudio) onMixedAudio(mixPcm.data(), avail);
                Sleep(4);
            }
            ac->Stop();
        }
        CoUninitialize();
    }

    void CaptureLoop(bool loopback) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        while (running_) {
            bool active = loopback ? mixLoopback.load() : mixPcMic.load();
            if (!active) { Sleep(100); continue; }
            ComPtr<IMMDeviceEnumerator> en;
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) {
                Sleep(500); continue;
            }
            std::wstring id;
            if (!loopback && selectedInput > 0 && selectedInput < (int)inputs.size()) id = inputs[selectedInput].id;
            ComPtr<IMMDevice> dev = OpenDevice(en.Get(), loopback ? eRender : eCapture, id);
            if (!dev) { Sleep(500); continue; }
            ComPtr<IAudioClient> ac;
            if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&ac))) { Sleep(500); continue; }

            WAVEFORMATEX* mixFmt = nullptr;
            if (FAILED(ac->GetMixFormat(&mixFmt)) || !mixFmt) { Sleep(500); continue; }
            DWORD flags = (loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0) |
                          AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
            WAVEFORMATEX want{};
            want.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
            want.nChannels = 2;
            want.nSamplesPerSec = 48000;
            want.wBitsPerSample = 32;
            want.nBlockAlign = 8;
            want.nAvgBytesPerSec = 48000 * 8;
            if (FAILED(ac->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 300000, 0, &want, nullptr))) {
                CoTaskMemFree(mixFmt); Sleep(500); continue;
            }
            CoTaskMemFree(mixFmt);
            ComPtr<IAudioCaptureClient> cc;
            if (FAILED(ac->GetService(IID_PPV_ARGS(&cc)))) { Sleep(500); continue; }
            ac->Start();
            while (running_ && (loopback ? mixLoopback.load() : mixPcMic.load())) {
                UINT32 pkt = 0;
                if (FAILED(cc->GetNextPacketSize(&pkt))) break;
                while (pkt > 0) {
                    BYTE* data = nullptr; UINT32 frames = 0; DWORD fl = 0;
                    if (FAILED(cc->GetBuffer(&data, &frames, &fl, nullptr, nullptr))) break;
                    auto* f = reinterpret_cast<const float*>(data);
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        auto& q = loopback ? loopQ_ : micQ_;
                        for (UINT32 i = 0; i < frames * 2; ++i) {
                            q.push_back((fl & AUDCLNT_BUFFERFLAGS_SILENT) ? 0.0f : f[i]);
                        }
                        while (q.size() > 48000 * 2 / 4) q.pop_front();
                    }
                    cc->ReleaseBuffer(frames);
                    if (FAILED(cc->GetNextPacketSize(&pkt))) break;
                }
                Sleep(5);
            }
            ac->Stop();
        }
        CoUninitialize();
    }

    std::atomic<bool> running_{false};
    std::atomic<bool> restartFlag_{false};
    std::thread playThread_, micThread_, loopThread_;
    std::mutex mu_;
    std::deque<float> phoneQ_, micQ_, loopQ_;
    float gateEnv_ = 1.0f;
};
