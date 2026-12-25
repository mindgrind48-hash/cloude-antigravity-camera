#pragma once
// Multi-source PC webcam capture (Media Foundation IMFSourceReader) for fallback or PIP overlay.
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "json_mini.h"

using Microsoft::WRL::ComPtr;

struct WebcamInfo {
    std::wstring symbolicLink;
    std::string name;
};

class WebcamSource {
public:
    std::vector<WebcamInfo> devices;
    int selected = 0; // 0 = None

    ~WebcamSource() { Stop(); }

    void Enumerate() {
        devices.clear();
        devices.push_back({L"", "None"});
        ComPtr<IMFAttributes> attr;
        if (FAILED(MFCreateAttributes(&attr, 1))) return;
        attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        IMFActivate** acts = nullptr;
        UINT32 count = 0;
        if (FAILED(MFEnumDeviceSources(attr.Get(), &acts, &count))) return;
        for (UINT32 i = 0; i < count; ++i) {
            WCHAR* name = nullptr; UINT32 nLen = 0;
            WCHAR* link = nullptr; UINT32 lLen = 0;
            acts[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &nLen);
            acts[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link, &lLen);
            std::string n = name ? js::WideToUtf8(name) : "Webcam";
            if (name) CoTaskMemFree(name);
            // Skip our own virtual camera to avoid recursive feedback loops!
            if (n.find("Cloude Camera") == std::string::npos && link) {
                devices.push_back({ link, n });
            }
            if (link) CoTaskMemFree(link);
            acts[i]->Release();
        }
        CoTaskMemFree(acts);
    }

    void Start(int index) {
        Stop();
        if (index <= 0 || index >= (int)devices.size()) { selected = 0; return; }
        selected = index;
        std::wstring link = devices[index].symbolicLink;
        running_.store(true);
        thread_ = std::thread([this, link] { Loop(link); });
    }

    void Stop() {
        if (!running_.exchange(false)) return;
        if (thread_.joinable()) thread_.join();
        std::lock_guard<std::mutex> lk(mu_);
        frame_.clear(); fw_ = fh_ = 0;
    }

    bool GetFrame(std::vector<uint32_t>& out, int& w, int& h) {
        std::lock_guard<std::mutex> lk(mu_);
        if (frame_.empty() || fw_ < 2 || fh_ < 2) return false;
        out = frame_; w = fw_; h = fh_;
        return true;
    }

private:
    void Loop(std::wstring link) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ComPtr<IMFAttributes> attr;
        MFCreateAttributes(&attr, 2);
        attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        attr->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, link.c_str());

        ComPtr<IMFMediaSource> src;
        if (FAILED(MFCreateDeviceSource(attr.Get(), &src))) { CoUninitialize(); return; }
        ComPtr<IMFAttributes> rattr;
        MFCreateAttributes(&rattr, 1);
        rattr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        ComPtr<IMFSourceReader> reader;
        if (FAILED(MFCreateSourceReaderFromMediaSource(src.Get(), rattr.Get(), &reader))) {
            src->Shutdown(); CoUninitialize(); return;
        }
        ComPtr<IMFMediaType> mt;
        MFCreateMediaType(&mt);
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt.Get());

        ComPtr<IMFMediaType> cur;
        UINT32 w = 640, h = 360;
        if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur))) {
            MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &w, &h);
        }
        while (running_.load()) {
            DWORD idx = 0, flags = 0; LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            HRESULT hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &idx, &flags, &ts, &sample);
            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
            if (!sample) continue;
            ComPtr<IMFMediaBuffer> buf;
            if (FAILED(sample->ConvertToContiguousBuffer(&buf))) continue;
            BYTE* p = nullptr; DWORD mx = 0, curLen = 0;
            if (SUCCEEDED(buf->Lock(&p, &mx, &curLen)) && p && w >= 2 && h >= 2) {
                size_t need = (size_t)w * h * 4;
                if (curLen >= need) {
                    std::lock_guard<std::mutex> lk(mu_);
                    frame_.resize((size_t)w * h);
                    memcpy(frame_.data(), p, need);
                    fw_ = (int)w; fh_ = (int)h;
                }
                buf->Unlock();
            }
        }
        src->Shutdown();
        CoUninitialize();
    }

    std::atomic<bool> running_{false};
    std::thread thread_;
    std::mutex mu_;
    std::vector<uint32_t> frame_;
    int fw_ = 0, fh_ = 0;
};
