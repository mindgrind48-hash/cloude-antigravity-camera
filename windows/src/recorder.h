#pragma once
// Local PC Recording (Media Foundation IMFSinkWriter -> MP4 H.264 + AAC 48kHz stereo),
// PNG Snapshot (stb_image_write.h), and optional FFmpeg RTMP live streaming.
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wrl/client.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include "stb_image_write.h"
#include "json_mini.h"

using Microsoft::WRL::ComPtr;

class StudioRecorder {
public:
    std::atomic<bool> recording{false};
    std::atomic<bool> rtmpActive{false};
    std::string lastStatus;
    std::string lastFile;
    int width = 0, height = 0;

    ~StudioRecorder() { StopRecording(); StopRtmp(); }

    double ElapsedSec() const {
        if (!recording.load()) return 0.0;
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - startTp_).count();
    }

    static bool SaveSnapshotPng(const std::vector<uint32_t>& bgra, int w, int h, const std::string& folder, std::string& outPath) {
        if (bgra.empty() || w < 2 || h < 2) return false;
        CreateDirectoryW(js::Utf8ToWide(folder).c_str(), nullptr);
        SYSTEMTIME st{}; GetLocalTime(&st);
        char fn[MAX_PATH];
        snprintf(fn, sizeof(fn), "%s\\CloudeCam_%04d%02d%02d_%02d%02d%02d.png",
                 folder.c_str(), st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        std::vector<uint8_t> rgba((size_t)w * h * 4);
        for (size_t i = 0; i < (size_t)w * h; ++i) {
            uint32_t p = bgra[i];
            rgba[i * 4 + 0] = (uint8_t)((p >> 16) & 255);
            rgba[i * 4 + 1] = (uint8_t)((p >> 8) & 255);
            rgba[i * 4 + 2] = (uint8_t)(p & 255);
            rgba[i * 4 + 3] = 255;
        }
        bool ok = false;
        FILE* fp = _wfopen(js::Utf8ToWide(fn).c_str(), L"wb");
        if (fp) {
            auto writeCb = [](void* ctx, void* data, int size) {
                fwrite(data, 1, (size_t)size, (FILE*)ctx);
            };
            ok = stbi_write_png_to_func(writeCb, fp, w, h, 4, rgba.data(), w * 4) != 0;
            fclose(fp);
        }
        if (ok) outPath = fn;
        return ok;
    }

    bool StartRecording(const std::string& folder, int w, int h, int fps = 30, int bitrateMbps = 18) {
        std::lock_guard<std::mutex> lk(mu_);
        if (recording.load()) return true;
        if (w < 2 || h < 2) { lastStatus = "No video frame yet"; return false; }
        CreateDirectoryW(js::Utf8ToWide(folder).c_str(), nullptr);
        SYSTEMTIME st{}; GetLocalTime(&st);
        char fn[MAX_PATH];
        snprintf(fn, sizeof(fn), "%s\\CloudeCam_%04d%02d%02d_%02d%02d%02d.mp4",
                 folder.c_str(), st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        std::wstring wfn = js::Utf8ToWide(fn);

        ComPtr<IMFAttributes> attrs;
        MFCreateAttributes(&attrs, 2);
        attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);

        if (FAILED(MFCreateSinkWriterFromURL(wfn.c_str(), nullptr, attrs.Get(), &writer_))) {
            lastStatus = "Failed to open MP4 sink writer";
            return false;
        }

        // Video output (H.264)
        ComPtr<IMFMediaType> vOut, vIn;
        MFCreateMediaType(&vOut);
        vOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        vOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        vOut->SetUINT32(MF_MT_AVG_BITRATE, (UINT32)(bitrateMbps * 1000000));
        vOut->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(vOut.Get(), MF_MT_FRAME_SIZE, w, h);
        MFSetAttributeRatio(vOut.Get(), MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(vOut.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (FAILED(writer_->AddStream(vOut.Get(), &videoIdx_))) {
            writer_.Reset(); lastStatus = "Add video stream failed"; return false;
        }

        // Video input (RGB32 bottom-up)
        MFCreateMediaType(&vIn);
        vIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        vIn->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        vIn->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(vIn.Get(), MF_MT_FRAME_SIZE, w, h);
        MFSetAttributeRatio(vIn.Get(), MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(vIn.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (FAILED(writer_->SetInputMediaType(videoIdx_, vIn.Get(), nullptr))) {
            writer_.Reset(); lastStatus = "Set video input failed"; return false;
        }

        // Audio output (AAC 48kHz stereo 192kbps)
        ComPtr<IMFMediaType> aOut, aIn;
        audioOk_ = false;
        MFCreateMediaType(&aOut);
        aOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        aOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        aOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        aOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        aOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        aOut->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000);
        if (SUCCEEDED(writer_->AddStream(aOut.Get(), &audioIdx_))) {
            MFCreateMediaType(&aIn);
            aIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            aIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            aIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            aIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
            aIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
            aIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
            aIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 48000 * 4);
            audioOk_ = SUCCEEDED(writer_->SetInputMediaType(audioIdx_, aIn.Get(), nullptr));
        }

        if (FAILED(writer_->BeginWriting())) {
            writer_.Reset(); lastStatus = "BeginWriting failed"; return false;
        }
        width = w; height = h; fps_ = fps;
        audioSamples_ = 0;
        startTp_ = std::chrono::steady_clock::now();
        lastFile = fn;
        lastStatus = std::string("Recording: ") + fn;
        recording.store(true);
        return true;
    }

    void PushVideoBGRA(const uint32_t* bgra, int w, int h) {
        if (rtmpActive.load() && rtmpPipe_ && w == rtmpW_ && h == rtmpH_) {
            DWORD wr = 0;
            WriteFile(rtmpPipe_, bgra, (DWORD)((size_t)w * h * 4), &wr, nullptr);
        }
        if (!recording.load()) return;
        std::lock_guard<std::mutex> lk(mu_);
        if (!writer_ || w != width || h != height) return;
        DWORD bytes = (DWORD)(width * height * 4);
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(MFCreateMemoryBuffer(bytes, &buf))) return;
        BYTE* dst = nullptr;
        if (FAILED(buf->Lock(&dst, nullptr, nullptr)) || !dst) return;
        // Flip vertically for bottom-up RGB32 SinkWriter
        for (int y = 0; y < height; ++y) {
            memcpy(dst + (size_t)y * width * 4, bgra + (size_t)(height - 1 - y) * width, (size_t)width * 4);
        }
        buf->Unlock();
        buf->SetCurrentLength(bytes);

        ComPtr<IMFSample> s;
        if (FAILED(MFCreateSample(&s))) return;
        s->AddBuffer(buf.Get());
        LONGLONG t = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - startTp_).count() / 100;
        s->SetSampleTime(t);
        s->SetSampleDuration(10000000LL / std::max(1, fps_));
        writer_->WriteSample(videoIdx_, s.Get());
    }

    void PushAudioPCM16(const int16_t* stereo, size_t frames) {
        if (!recording.load() || !audioOk_) return;
        std::lock_guard<std::mutex> lk(mu_);
        if (!writer_ || frames == 0) return;
        DWORD bytes = (DWORD)(frames * 4);
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(MFCreateMemoryBuffer(bytes, &buf))) return;
        BYTE* dst = nullptr;
        if (FAILED(buf->Lock(&dst, nullptr, nullptr)) || !dst) return;
        memcpy(dst, stereo, bytes);
        buf->Unlock();
        buf->SetCurrentLength(bytes);
        ComPtr<IMFSample> s;
        if (FAILED(MFCreateSample(&s))) return;
        s->AddBuffer(buf.Get());
        LONGLONG t = (LONGLONG)(audioSamples_ * 10000000ULL / 48000ULL);
        audioSamples_ += frames;
        s->SetSampleTime(t);
        s->SetSampleDuration((LONGLONG)(frames * 10000000ULL / 48000ULL));
        writer_->WriteSample(audioIdx_, s.Get());
    }

    void StopRecording() {
        std::lock_guard<std::mutex> lk(mu_);
        if (!recording.exchange(false)) return;
        if (writer_) {
            writer_->Finalize();
            writer_.Reset();
        }
        lastStatus = "Saved MP4: " + lastFile;
    }

    // Optional RTMP streaming using `ffmpeg` on PATH (clean zero-bloat integration!)
    bool StartRtmp(const std::string& url, const std::string& key, int w, int h, int fps = 30, int kbps = 4500) {
        StopRtmp();
        if (url.empty() || w < 2 || h < 2) { lastStatus = "Enter RTMP URL first"; return false; }
        std::string full = url;
        if (!key.empty()) {
            if (full.back() != '/') full += '/';
            full += key;
        }
        SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
        HANDLE rd = nullptr, wr = nullptr;
        if (!CreatePipe(&rd, &wr, &sa, 0)) return false;
        SetHandleInformation(wr, HANDLE_FLAG_INHERIT, 0);

        char cmd[1024];
        snprintf(cmd, sizeof(cmd),
                 "ffmpeg -y -f rawvideo -pix_fmt bgra -s %dx%d -r %d -i - -f lavfi -i anullsrc=r=48000:cl=stereo "
                 "-c:v libx264 -preset veryfast -tune zerolatency -b:v %dk -maxrate %dk -bufsize %dk -pix_fmt yuv420p "
                 "-g %d -c:a aac -b:a 128k -f flv \"%s\"",
                 w, h, fps, kbps, kbps, kbps * 2, fps * 2, full.c_str());

        STARTUPINFOA si{}; si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.hStdInput = rd;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        BOOL ok = CreateProcessA(nullptr, cmd, nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        CloseHandle(rd);
        if (!ok) {
            CloseHandle(wr);
            lastStatus = "RTMP requires ffmpeg installed on PATH";
            return false;
        }
        rtmpPipe_ = wr;
        rtmpProc_ = pi.hProcess;
        CloseHandle(pi.hThread);
        rtmpW_ = w; rtmpH_ = h;
        rtmpActive.store(true);
        lastStatus = "Streaming RTMP...";
        return true;
    }

    void StopRtmp() {
        if (!rtmpActive.exchange(false)) return;
        if (rtmpPipe_) { CloseHandle(rtmpPipe_); rtmpPipe_ = nullptr; }
        if (rtmpProc_) { WaitForSingleObject(rtmpProc_, 2000); CloseHandle(rtmpProc_); rtmpProc_ = nullptr; }
        lastStatus = "RTMP stopped";
    }

private:
    std::mutex mu_;
    ComPtr<IMFSinkWriter> writer_;
    DWORD videoIdx_ = 0, audioIdx_ = 0;
    bool audioOk_ = false;
    int fps_ = 30;
    uint64_t audioSamples_ = 0;
    std::chrono::steady_clock::time_point startTp_{};

    HANDLE rtmpPipe_ = nullptr;
    HANDLE rtmpProc_ = nullptr;
    int rtmpW_ = 0, rtmpH_ = 0;
};
