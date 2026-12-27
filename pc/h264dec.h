#pragma once
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mftransform.h>
#include <mferror.h>
#include <wmcodecdsp.h>
#include <codecapi.h>
#include <stdint.h>
#include <string.h>
#include <vector>
#include <deque>
#include <memory>
#include "gpu_video.h"
#include "rotation.h"

struct H264NalRange {
    const uint8_t *data;
    size_t size;
};

static inline void H264FindNals(const uint8_t *d, size_t n, std::vector<H264NalRange> &out) {
    out.clear();
    struct Sc { size_t pos; size_t nal; };
    std::vector<Sc> scs;
    for (size_t i = 0; i + 3 <= n;) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            scs.push_back({i, i + 3});
            i += 3;
        } else if (i + 4 <= n && d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 0 && d[i + 3] == 1) {
            scs.push_back({i, i + 4});
            i += 4;
        } else {
            i++;
        }
    }
    for (size_t k = 0; k < scs.size(); k++) {
        size_t end = (k + 1 < scs.size()) ? scs[k + 1].pos : n;
        size_t start = scs[k].nal;
        while (end > start && d[end - 1] == 0) end--;
        if (end > start) out.push_back({d + start, end - start});
    }
}

// Media Foundation H.264 decoder: Annex B input, NV12 output, converted to RGB24.
class H264Decoder {
public:
    H264Decoder() {}
    ~H264Decoder() { Close(); }

    void Close() {
        if (mft) {
            mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
            mft->Release();
            mft = nullptr;
        }
        width = height = 0;
        frameW = frameH = 0;
        cropX = cropY = 0;
        initialized = false;
        pending.clear();
        gpu.reset();
        gpuActive = false;
    }

    bool IsOpen() const { return initialized && mft != nullptr; }
    int Width() const { return width; }
    int Height() const { return height; }

    bool Init(const uint8_t *payload, size_t len, int hintW, int hintH, int hintFps = 30, bool accelerate = true) {
        return Start(payload, len, hintW, hintH, hintFps, accelerate) ||
            (accelerate && Start(payload, len, hintW, hintH, hintFps, false));
    }

    bool UsingGpu() const { return gpuActive; }
    bool Attached() const { return gpu != nullptr; }
    void SetTurn(int value) { turn = value & 3; }

private:
    bool Start(const uint8_t *payload, size_t len, int hintW, int hintH, int hintFps, bool accelerate) {
        Close();
        if (!payload || len < 8 || hintW <= 0 || hintH <= 0 || hintW > 8192 || hintH > 8192) return false;
        if (hintFps < 1 || hintFps > 240) hintFps = 30;
        std::vector<H264NalRange> nals;
        H264FindNals(payload, len, nals);
        std::vector<uint8_t> seq;
        for (size_t i = 0; i < nals.size(); i++) {
            if (nals[i].size == 0) continue;
            int type = nals[i].data[0] & 0x1f;
            if (type == 7 || type == 8) {
                seq.push_back(0); seq.push_back(0); seq.push_back(0); seq.push_back(1);
                seq.insert(seq.end(), nals[i].data, nals[i].data + nals[i].size);
            }
        }
        if (seq.size() < 8) return false;

        HRESULT hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&mft));
        if (FAILED(hr) || !mft) { mft = nullptr; return false; }

        if (accelerate) {
            gpu = std::make_unique<GpuVideo>();
            if (!gpu->attach(mft)) { Close(); return false; }
        }
        IMFMediaType *in = nullptr;
        if (FAILED(MFCreateMediaType(&in)) || !in) { Close(); return false; }
        in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(in, MF_MT_FRAME_SIZE, (UINT32)hintW, (UINT32)hintH);
        MFSetAttributeRatio(in, MF_MT_FRAME_RATE, (UINT32)hintFps, 1);
        in->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER, seq.data(), (UINT32)seq.size());
        hr = mft->SetInputType(0, in, 0);
        in->Release();
        if (FAILED(hr)) { Close(); return false; }

        width = hintW;
        height = hintH;
        frameW = hintW;
        frameH = hintH;
        if (!SelectOutput(hintW, hintH)) { Close(); return false; }

        // Microsoft's H.264 decoder MFT takes this property as VT_UI4 and buffers ~32 frames without it.
        ICodecAPI *codec = nullptr;
        if (SUCCEEDED(mft->QueryInterface(IID_ICodecAPI, (void **)&codec)) && codec) {
            VARIANT v;
            memset(&v, 0, sizeof(v));
            v.vt = VT_UI4;
            v.ulVal = 1;
            codec->SetValue(&CODECAPI_AVLowLatencyMode, &v);
            codec->Release();
        }

        hr = mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        if (FAILED(hr)) { Close(); return false; }
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        initialized = true;
        return true;
    }

public:
    // Feed one Annex B access unit. Returns true when a decoded RGB24 frame is ready.
    bool Decode(const uint8_t *data, size_t len, int64_t ptsMs, std::vector<uint8_t> &outRgb, int &outW, int &outH) {
        outW = outH = 0;
        if (!IsOpen() || !data || len == 0) return false;
        if (len > 32u * 1024u * 1024u) return false;
        IMFSample *sample = MakeSample(data, len, ptsMs);
        if (!sample) return false;
        bool submitted = false;
        for (int attempt = 0; attempt < 2 && !submitted; attempt++) {
            HRESULT hr = mft->ProcessInput(0, sample, 0);
            if (hr == MF_E_NOTACCEPTING) {
                DrainAll();
                continue;
            }
            if (FAILED(hr)) { sample->Release(); return PopQueued(outRgb, outW, outH); }
            submitted = true;
        }
        sample->Release();
        if (submitted) DrainAll();
        return PopQueued(outRgb, outW, outH);
    }

private:
    std::unique_ptr<GpuVideo> gpu;
    bool gpuActive = false;
    int turn = 0;
    std::vector<uint8_t> scratch;
    IMFTransform *mft = nullptr;
    int width = 0, height = 0;   // visible cropped size
    int frameW = 0, frameH = 0;  // coded size returned by the decoder
    int cropX = 0, cropY = 0;
    bool initialized = false;
    std::vector<uint8_t> rgb;
    struct QueuedFrame {
        std::vector<uint8_t> data;
        int w;
        int h;
    };
    std::deque<QueuedFrame> pending;

    static inline uint8_t Clamp8(int v) {
        return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
    }

    IMFSample *MakeSample(const uint8_t *data, size_t len, int64_t ptsMs) {
        IMFMediaBuffer *buf = nullptr;
        if (FAILED(MFCreateMemoryBuffer((DWORD)len, &buf)) || !buf) return nullptr;
        BYTE *dst = nullptr;
        if (FAILED(buf->Lock(&dst, nullptr, nullptr)) || !dst) { buf->Release(); return nullptr; }
        memcpy(dst, data, len);
        buf->Unlock();
        buf->SetCurrentLength((DWORD)len);
        IMFSample *sample = nullptr;
        if (FAILED(MFCreateSample(&sample)) || !sample) { buf->Release(); return nullptr; }
        sample->AddBuffer(buf);
        buf->Release();
        if (ptsMs > 0) sample->SetSampleTime((LONGLONG)ptsMs * 10000);
        return sample;
    }

    bool ReadOutputFormat(IMFMediaType *cur) {
        if (!cur) return false;
        UINT64 v = 0;
        int fw = frameW, fh = frameH;
        if (SUCCEEDED(cur->GetUINT64(MF_MT_FRAME_SIZE, &v))) {
            UINT32 w = (UINT32)(v >> 32), h = (UINT32)(v & 0xffffffffu);
            if (w > 0 && h > 0 && w <= 8192 && h <= 8192) { fw = (int)w; fh = (int)h; }
        }
        int cx = 0, cy = 0, vw = fw, vh = fh;
        MFVideoArea area;
        memset(&area, 0, sizeof(area));
        if (SUCCEEDED(cur->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8 *)&area, sizeof(area), nullptr)) &&
            area.Area.cx > 0 && area.Area.cy > 0 && area.OffsetX.value >= 0 && area.OffsetY.value >= 0 &&
            area.OffsetX.value + area.Area.cx <= fw && area.OffsetY.value + area.Area.cy <= fh) {
            cx = area.OffsetX.value;
            cy = area.OffsetY.value;
            vw = area.Area.cx;
            vh = area.Area.cy;
        }
        frameW = fw;
        frameH = fh;
        cropX = cx;
        cropY = cy;
        width = vw;
        height = vh;
        return width > 0 && height > 0;
    }

    bool UpdateOutputSize() {
        IMFMediaType *cur = nullptr;
        if (FAILED(mft->GetOutputCurrentType(0, &cur)) || !cur) return true;
        bool ok = ReadOutputFormat(cur);
        cur->Release();
        return ok;
    }

    bool SelectOutput(int hintW, int hintH) {
        IMFMediaType *out = nullptr;
        if (SUCCEEDED(MFCreateMediaType(&out)) && out) {
            out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            MFSetAttributeSize(out, MF_MT_FRAME_SIZE, (UINT32)hintW, (UINT32)hintH);
            HRESULT hr = mft->SetOutputType(0, out, 0);
            out->Release();
            if (SUCCEEDED(hr)) return UpdateOutputSize();
        }
        return RenegotiateOutput();
    }

    bool RenegotiateOutput() {
        for (DWORD i = 0; i < 32; i++) {
            IMFMediaType *t = nullptr;
            if (FAILED(mft->GetOutputAvailableType(0, i, &t)) || !t) break;
            GUID sub;
            memset(&sub, 0, sizeof(sub));
            t->GetGUID(MF_MT_SUBTYPE, &sub);
            if (sub == MFVideoFormat_NV12) {
                HRESULT hr = mft->SetOutputType(0, t, 0);
                if (SUCCEEDED(hr)) {
                    bool ok = ReadOutputFormat(t);
                    t->Release();
                    return ok;
                }
            }
            t->Release();
        }
        return false;
    }

    bool PopQueued(std::vector<uint8_t> &outRgb, int &outW, int &outH) {
        if (pending.empty()) return false;
        QueuedFrame &f = pending.front();
        outRgb.swap(f.data);
        if (rgb.empty()) rgb.swap(f.data);
        outW = f.w;
        outH = f.h;
        pending.pop_front();
        return true;
    }

    void DrainAll() {
        if (!mft) return;
        for (int guard = 0; guard < 64; guard++) {
            MFT_OUTPUT_STREAM_INFO si;
            memset(&si, 0, sizeof(si));
            if (FAILED(mft->GetOutputStreamInfo(0, &si))) break;
            MFT_OUTPUT_DATA_BUFFER odb;
            memset(&odb, 0, sizeof(odb));
            odb.dwStreamID = 0;
            IMFSample *allocated = nullptr;
            if (!(si.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
                if (FAILED(MFCreateSample(&allocated)) || !allocated) break;
                DWORD cap = si.cbSize;
                if (cap == 0) cap = (DWORD)((size_t)frameW * frameH * 3 / 2 + 4096);
                if (cap < 1024) cap = 1024;
                IMFMediaBuffer *b = nullptr;
                if (FAILED(MFCreateMemoryBuffer(cap, &b)) || !b) { allocated->Release(); break; }
                allocated->AddBuffer(b);
                b->Release();
                odb.pSample = allocated;
            }
            DWORD status = 0;
            HRESULT hr = mft->ProcessOutput(0, 1, &odb, &status);
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                if (allocated) allocated->Release();
                if (odb.pEvents) odb.pEvents->Release();
                break;
            }
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                if (allocated) allocated->Release();
                if (odb.pEvents) odb.pEvents->Release();
                if (!RenegotiateOutput()) break;
                continue;
            }
            if (FAILED(hr)) {
                if (allocated) allocated->Release();
                if (odb.pEvents) odb.pEvents->Release();
                break;
            }
            if (odb.pSample) {
                gpuActive = gpu && gpu->convert(odb.pSample, width, height, cropX, cropY, turn, rgb);
                if (gpuActive || ConvertNv12(odb.pSample)) {
                    int w = width, h = height;
                    if (!gpuActive) RotateRgb(rgb, w, h, turn, scratch);
                    else if (turn & 1) std::swap(w, h);
                    // Bound queued output so a slow consumer cannot grow latency without limit.
                    // Keep room for the 6-frame IDR batch from the Media Foundation decoder.
                    while (pending.size() >= 12) pending.pop_front();
                    pending.push_back({std::move(rgb), w, h});
                }
                odb.pSample->Release();
            } else if (allocated) {
                allocated->Release();
            }
            if (odb.pEvents) odb.pEvents->Release();
        }
    }

    bool ConvertNv12(IMFSample *sample) {
        if (!sample || width <= 0 || height <= 0 || frameW <= 0 || frameH <= 0) return false;
        IMFMediaBuffer *buf = nullptr;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) return false;
        const uint8_t *base = nullptr;
        LONG pitch = 0;
        IMF2DBuffer *b2d = nullptr;
        bool locked2d = false, locked1d = false;
        BYTE *p1d = nullptr;
        if (SUCCEEDED(buf->QueryInterface(IID_IMF2DBuffer, (void **)&b2d)) && b2d) {
            BYTE *scan0 = nullptr;
            if (SUCCEEDED(b2d->Lock2D(&scan0, &pitch)) && scan0) {
                base = scan0;
                locked2d = true;
            }
        }
        if (!base) {
            DWORD maxLen = 0, curLen = 0;
            if (FAILED(buf->Lock(&p1d, &maxLen, &curLen)) || !p1d) {
                if (b2d) b2d->Release();
                buf->Release();
                return false;
            }
            base = p1d;
            pitch = (LONG)frameW;
            locked1d = true;
        }
        if (pitch <= 0) pitch = frameW;
        int w = width, h = height;
        const int stride = (int)pitch;
        rgb.resize((size_t)w * h * 3);
        const uint8_t *uvBase = base + (size_t)stride * frameH;
        for (int y = 0; y < h; y++) {
            const uint8_t *yp = base + (size_t)(y + cropY) * stride + cropX;
            const uint8_t *uvp = uvBase + (size_t)((y + cropY) >> 1) * stride + (cropX & ~1);
            uint8_t *dst = rgb.data() + (size_t)y * w * 3;
            for (int x = 0; x + 1 < w; x += 2) {
                int u = (int)uvp[x] - 128;
                int v = (int)uvp[x + 1] - 128;
                int c0 = (int)yp[x] - 16;
                int c1 = (int)yp[x + 1] - 16;
                int rv = 459 * v + 128;
                int gu = -55 * u, gv = -136 * v + 128;
                int bv = 541 * u + 128;
                int c = 298 * c0;
                dst[0] = Clamp8((c + rv) >> 8);
                dst[1] = Clamp8((c + gu + gv) >> 8);
                dst[2] = Clamp8((c + bv) >> 8);
                c = 298 * c1;
                dst[3] = Clamp8((c + rv) >> 8);
                dst[4] = Clamp8((c + gu + gv) >> 8);
                dst[5] = Clamp8((c + bv) >> 8);
                dst += 6;
            }
            if (w & 1) {
                int x = w - 1;
                int u = (int)uvp[x & ~1] - 128;
                int v = (int)uvp[(x & ~1) + 1] - 128;
                int c = 298 * ((int)yp[x] - 16);
                dst[0] = Clamp8((c + 459 * v + 128) >> 8);
                dst[1] = Clamp8((c - 55 * u - 136 * v + 128) >> 8);
                dst[2] = Clamp8((c + 541 * u + 128) >> 8);
            }
        }
        if (locked2d && b2d) b2d->Unlock2D();
        if (locked1d) buf->Unlock();
        if (b2d) b2d->Release();
        buf->Release();
        return true;
    }
};
