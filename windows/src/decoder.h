#pragma once
// H.264 / HEVC (Annex-B) -> NV12 using a Media Foundation decoder MFT with DXVA (D3D11) acceleration
// when available. Supports both NV12 and P010 (10-bit HEVC Main10 -> NV12 conversion) outputs,
// plus rich per-stage error and capability diagnostics.
#include <windows.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <wmcodecdsp.h>
#include <codecapi.h>
#include <strmif.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>
#include "json_mini.h"

using Microsoft::WRL::ComPtr;

class VideoDecoder {
public:
    // base points at the tightly-packed or strided NV12 Y plane; UV plane follows at stride * planeHeight.
    using FrameCb = std::function<void(const uint8_t* base, uint32_t stride, uint32_t planeHeight,
                                       uint32_t width, uint32_t height, int64_t ptsUs)>;

    bool Init(const std::string& codec, uint32_t w, uint32_t h, uint32_t fps) {
        Reset();
        w_ = w; h_ = h;
        lastError_.clear();
        pipelined_ = (uint64_t)w * h * fps > 550000000ull; // keep 4K60 zero-delay; pipeline only 4K120+
        const bool hevc = (codec == "hevc");

        const GUID subtypes[2] = {
            hevc ? MFVideoFormat_HEVC_ES : MFVideoFormat_H264,
            hevc ? MFVideoFormat_HEVC    : MFVideoFormat_H264
        };
        const int numTries = hevc ? 2 : 1;

        for (int t = 0; t < numTries; ++t) {
            std::string tryErr;
            if (TryInitWithSubtype(subtypes[t], w, h, fps, tryErr)) {
                return true;
            }
            if (!lastError_.empty()) lastError_ += " | ";
            lastError_ += tryErr;
            ResetPartial();
        }
        return false;
    }

    void Reset() {
        ResetPartial();
        lastError_.clear();
    }

    bool Ready() const { return mft_ != nullptr; }
    bool Accelerated() const { return useD3D_; }
    const std::string& LastError() const { return lastError_; }
    const std::string& MftName() const { return mftName_; }
    const std::string& OutputFormatName() const { return outputFmtName_; }
    uint32_t OutputWidth() const { return w_; }
    uint32_t OutputHeight() const { return h_; }

    bool Decode(const uint8_t* data, size_t len, int64_t ptsUs, const FrameCb& cb) {
        if (!mft_) { lastError_ = "Decoder not initialized"; return false; }
        ComPtr<IMFMediaBuffer> buf;
        HRESULT hr = MFCreateMemoryBuffer((DWORD)len, &buf);
        if (FAILED(hr)) { lastError_ = FormatHr("MFCreateMemoryBuffer", hr); return false; }
        BYTE* dst = nullptr;
        hr = buf->Lock(&dst, nullptr, nullptr);
        if (FAILED(hr) || !dst) { lastError_ = FormatHr("Buffer Lock", hr); return false; }
        memcpy(dst, data, len);
        buf->Unlock();
        buf->SetCurrentLength((DWORD)len);

        ComPtr<IMFSample> sample;
        if (FAILED(hr = MFCreateSample(&sample))) { lastError_ = FormatHr("MFCreateSample", hr); return false; }
        sample->AddBuffer(buf.Get());
        sample->SetSampleTime(ptsUs * 10);

        hr = mft_->ProcessInput(0, sample.Get(), 0);
        if (hr == MF_E_NOTACCEPTING) {
            Drain(cb);
            hr = mft_->ProcessInput(0, sample.Get(), 0);
        }
        if (FAILED(hr)) {
            lastError_ = FormatHr("ProcessInput", hr);
            return false;
        }
        Drain(cb);
        return true;
    }

private:
    static std::string FormatHr(const char* step, HRESULT hr) {
        char buf[128];
        snprintf(buf, sizeof(buf), "%s failed (0x%08lX)", step, (unsigned long)hr);
        return buf;
    }

    void ResetPartial() {
        mft_.Reset(); staging_.Reset(); staging2_.Reset();
        havePrev_ = false; flip_ = false; prevT_ = 0; stagingW_ = 0; stagingH_ = 0;
        mgr_.Reset(); ctx_.Reset(); dev_.Reset();
        useD3D_ = false;
        isP010_ = false;
        mftName_.clear();
        outputFmtName_.clear();
        p010Conv_.clear();
    }

    bool TryInitWithSubtype(const GUID& subtype, uint32_t w, uint32_t h, uint32_t fps, std::string& errOut) {
        MFT_REGISTER_TYPE_INFO inInfo{ MFMediaType_Video, subtype };
        IMFActivate** acts = nullptr;
        UINT32 n = 0;
        HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                               MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                               &inInfo, nullptr, &acts, &n);
        if (FAILED(hr) || n == 0) {
            if (acts) CoTaskMemFree(acts);
            errOut = (n == 0) ? "No synchronous decoder MFT registered" : FormatHr("MFTEnumEx", hr);
            return false;
        }

        bool ok = false;
        for (UINT32 i = 0; i < n; ++i) {
            ResetPartial();
            WCHAR* fname = nullptr; UINT32 flen = 0;
            if (SUCCEEDED(acts[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &fname, &flen)) && fname) {
                mftName_ = js::WideToUtf8(fname);
                CoTaskMemFree(fname);
            } else {
                mftName_ = "MF Video Decoder";
            }

            hr = acts[i]->ActivateObject(IID_PPV_ARGS(&mft_));
            if (FAILED(hr)) { errOut = mftName_ + ": " + FormatHr("ActivateObject", hr); continue; }

            ComPtr<IMFAttributes> attrs;
            if (SUCCEEDED(mft_->GetAttributes(&attrs))) attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
            {
                ComPtr<ICodecAPI> api;
                if (SUCCEEDED(mft_.As(&api))) {
                    VARIANT v; VariantInit(&v);
                    v.vt = VT_BOOL; v.boolVal = VARIANT_TRUE;
                    api->SetValue(&CODECAPI_AVLowLatencyMode, &v);
                }
            }
            SetupD3D();

            ComPtr<IMFMediaType> in;
            MFCreateMediaType(&in);
            in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            in->SetGUID(MF_MT_SUBTYPE, subtype);
            MFSetAttributeSize(in.Get(), MF_MT_FRAME_SIZE, w, h);
            MFSetAttributeRatio(in.Get(), MF_MT_FRAME_RATE, fps, 1);
            in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            hr = mft_->SetInputType(0, in.Get(), 0);
            if (FAILED(hr)) { errOut = mftName_ + ": " + FormatHr("SetInputType", hr); continue; }

            if (!SelectOutput()) {
                errOut = mftName_ + ": no compatible NV12/P010 output type";
                continue;
            }

            mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
            mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
            ok = true;
            break;
        }

        for (UINT32 i = 0; i < n; ++i) acts[i]->Release();
        CoTaskMemFree(acts);
        return ok;
    }

    void SetupD3D() {
        D3D_FEATURE_LEVEL fl;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                     D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                     nullptr, 0, D3D11_SDK_VERSION, &dev_, &fl, &ctx_))) return;
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(dev_.As(&mt))) mt->SetMultithreadProtected(TRUE);
        UINT token = 0;
        if (FAILED(MFCreateDXGIDeviceManager(&token, &mgr_))) return;
        if (FAILED(mgr_->ResetDevice(dev_.Get(), token))) { mgr_.Reset(); return; }
        if (SUCCEEDED(mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)mgr_.Get()))) useD3D_ = true;
    }

    bool TryPickSubtype(const GUID& wantSub, bool markP010) {
        for (DWORD i = 0;; ++i) {
            ComPtr<IMFMediaType> t;
            if (FAILED(mft_->GetOutputAvailableType(0, i, &t))) return false;
            GUID sub{};
            t->GetGUID(MF_MT_SUBTYPE, &sub);
            if (sub != wantSub) continue;
            if (FAILED(mft_->SetOutputType(0, t.Get(), 0))) continue;
            UINT32 cw = 0, ch = 0;
            MFGetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, &cw, &ch);
            codedW_ = cw; codedH_ = ch;
            MFVideoArea ap{};
            if (SUCCEEDED(t->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&ap, sizeof(ap), nullptr)) &&
                ap.Area.cx > 0 && ap.Area.cy > 0) {
                w_ = (uint32_t)ap.Area.cx; h_ = (uint32_t)ap.Area.cy;
            } else if (cw && ch) {
                w_ = cw; h_ = ch;
            }
            UINT32 stride = 0;
            if (FAILED(t->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)) || stride == 0) {
                stride = markP010 ? (cw * 2) : cw;
            }
            stride_ = (int32_t)stride < 0 ? (uint32_t)(-(int32_t)stride) : stride;
            isP010_ = markP010;
            outputFmtName_ = markP010 ? "P010->NV12 (10-bit)" : "NV12 (8-bit)";
            return true;
        }
    }

    bool SelectOutput() {
        // Prefer NV12 directly; fall back to P010 (converted to NV12) for 10-bit HEVC Main10 MFTs.
        if (TryPickSubtype(MFVideoFormat_NV12, false)) return true;
        if (TryPickSubtype(MFVideoFormat_P010, true)) return true;
        return false;
    }

    void Drain(const FrameCb& cb) {
        for (;;) {
            MFT_OUTPUT_STREAM_INFO info{};
            mft_->GetOutputStreamInfo(0, &info);
            MFT_OUTPUT_DATA_BUFFER out{};
            ComPtr<IMFSample> own;
            const bool provides = (info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
            if (!provides) {
                DWORD sz = info.cbSize ? info.cbSize : ((codedW_ * codedH_ * 3 / 2) * (isP010_ ? 2 : 1));
                if (sz == 0) return;
                ComPtr<IMFMediaBuffer> mb;
                if (FAILED(MFCreateMemoryBuffer(sz, &mb))) return;
                if (FAILED(MFCreateSample(&own))) return;
                own->AddBuffer(mb.Get());
                out.pSample = own.Get();
            }
            DWORD status = 0;
            HRESULT hr = mft_->ProcessOutput(0, 1, &out, &status);
            ComPtr<IMFSample> provided;
            if (provides && out.pSample) provided.Attach(out.pSample);
            if (out.pEvents) { out.pEvents->Release(); out.pEvents = nullptr; }
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return;
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                if (!SelectOutput()) { lastError_ = "Stream change: no compatible NV12/P010 output"; return; }
                continue;
            }
            if (FAILED(hr)) { lastError_ = FormatHr("ProcessOutput", hr); return; }

            IMFSample* s = provides ? provided.Get() : own.Get();
            if (s) Deliver(s, cb);
        }
    }

    void EmitFrame(const uint8_t* base, uint32_t rowBytes, uint32_t planeH, int64_t ptsUs, const FrameCb& cb) {
        if (!isP010_) {
            cb(base, rowBytes, planeH, w_, h_, ptsUs);
            return;
        }
        // Convert P010 (16-bit LE with 10 significant MSBs) -> tightly packed NV12 (8 MSBs)
        uint32_t dw = w_ & ~1u, dh = h_ & ~1u;
        if (dw < 2 || dh < 2) return;
        p010Conv_.resize((size_t)dw * dh * 3 / 2);
        uint8_t* dY = p010Conv_.data();
        uint8_t* dUV = dY + (size_t)dw * dh;
        for (uint32_t y = 0; y < dh; ++y) {
            const uint16_t* sy = reinterpret_cast<const uint16_t*>(base + (size_t)y * rowBytes);
            uint8_t* dy = dY + (size_t)y * dw;
            for (uint32_t x = 0; x < dw; ++x) dy[x] = (uint8_t)(sy[x] >> 8);
        }
        const uint8_t* sUVBase = base + (size_t)rowBytes * planeH;
        for (uint32_t y = 0; y < dh / 2; ++y) {
            const uint16_t* suv = reinterpret_cast<const uint16_t*>(sUVBase + (size_t)y * rowBytes);
            uint8_t* duv = dUV + (size_t)y * dw;
            for (uint32_t x = 0; x < dw; ++x) duv[x] = (uint8_t)(suv[x] >> 8);
        }
        cb(p010Conv_.data(), dw, dh, dw, dh, ptsUs);
    }

    void Deliver(IMFSample* s, const FrameCb& cb) {
        LONGLONG t = 0;
        s->GetSampleTime(&t);
        ComPtr<IMFMediaBuffer> mb;
        if (FAILED(s->GetBufferByIndex(0, &mb))) return;

        ComPtr<IMFDXGIBuffer> dxb;
        if (useD3D_ && SUCCEEDED(mb.As(&dxb))) {
            ComPtr<ID3D11Texture2D> tex;
            UINT sub = 0;
            if (SUCCEEDED(dxb->GetResource(IID_PPV_ARGS(&tex))) && SUCCEEDED(dxb->GetSubresourceIndex(&sub))) {
                D3D11_TEXTURE2D_DESC d{};
                tex->GetDesc(&d);
                if (!staging_ || stagingW_ != d.Width || stagingH_ != d.Height) {
                    D3D11_TEXTURE2D_DESC sd = d;
                    sd.Usage = D3D11_USAGE_STAGING;
                    sd.BindFlags = 0;
                    sd.MiscFlags = 0;
                    sd.ArraySize = 1;
                    sd.MipLevels = 1;
                    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    staging_.Reset(); staging2_.Reset(); havePrev_ = false;
                    if (FAILED(dev_->CreateTexture2D(&sd, nullptr, &staging_))) return;
                    if (FAILED(dev_->CreateTexture2D(&sd, nullptr, &staging2_))) staging2_.Reset();
                    stagingW_ = d.Width; stagingH_ = d.Height;
                }
                if (pipelined_ && staging2_) {
                    ID3D11Texture2D* cur = flip_ ? staging2_.Get() : staging_.Get();
                    ID3D11Texture2D* prev = flip_ ? staging_.Get() : staging2_.Get();
                    ctx_->CopySubresourceRegion(cur, 0, 0, 0, 0, tex.Get(), sub, nullptr);
                    ctx_->Flush();
                    if (havePrev_) {
                        D3D11_MAPPED_SUBRESOURCE m{};
                        if (SUCCEEDED(ctx_->Map(prev, 0, D3D11_MAP_READ, 0, &m))) {
                            EmitFrame((const uint8_t*)m.pData, m.RowPitch, d.Height, prevT_ / 10, cb);
                            ctx_->Unmap(prev, 0);
                        }
                    }
                    prevT_ = t; havePrev_ = true; flip_ = !flip_;
                    return;
                }
                ctx_->CopySubresourceRegion(staging_.Get(), 0, 0, 0, 0, tex.Get(), sub, nullptr);
                D3D11_MAPPED_SUBRESOURCE m{};
                if (SUCCEEDED(ctx_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                    EmitFrame((const uint8_t*)m.pData, m.RowPitch, d.Height, t / 10, cb);
                    ctx_->Unmap(staging_.Get(), 0);
                }
                return;
            }
        }

        ComPtr<IMFMediaBuffer> contiguous;
        if (FAILED(s->ConvertToContiguousBuffer(&contiguous))) return;
        BYTE* p = nullptr; DWORD maxLen = 0, curLen = 0;
        if (SUCCEEDED(contiguous->Lock(&p, &maxLen, &curLen))) {
            EmitFrame(p, stride_, codedH_, t / 10, cb);
            contiguous->Unlock();
        }
    }

    ComPtr<IMFTransform> mft_;
    ComPtr<ID3D11Device> dev_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<IMFDXGIDeviceManager> mgr_;
    ComPtr<ID3D11Texture2D> staging_, staging2_;
    bool pipelined_ = false, flip_ = false, havePrev_ = false;
    LONGLONG prevT_ = 0;
    UINT stagingW_ = 0, stagingH_ = 0;
    bool useD3D_ = false;
    bool isP010_ = false;
    uint32_t w_ = 0, h_ = 0, codedW_ = 0, codedH_ = 0, stride_ = 0;
    std::string lastError_;
    std::string mftName_;
    std::string outputFmtName_;
    std::vector<uint8_t> p010Conv_;
};
