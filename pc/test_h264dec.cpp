#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <mfapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <vector>
#include "h264dec.h"

// Test harness: input is an Annex B H.264 stream with AUD NAL units (x264 aud=1).
int main(int argc, char **argv) {
    if (argc < 5) { printf("usage: test_h264dec in.264 out.ppm width height\n"); return 2; }
    int hintW = atoi(argv[3]);
    int hintH = atoi(argv[4]);
    if (hintW <= 0 || hintH <= 0) { printf("invalid width/height\n"); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { printf("cannot open input\n"); return 1; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> data((size_t)n);
    if (fread(data.data(), 1, data.size(), f) != data.size()) { fclose(f); return 1; }
    fclose(f);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

    IMFTransform *probe = nullptr;
    HRESULT probeHr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&probe));
    if (FAILED(probeHr) || !probe) {
        printf("SKIP: H.264 decoder MFT unavailable (hr=0x%08lx)\n", (unsigned long)probeHr);
        MFShutdown();
        CoUninitialize();
        return 0;
    }
    probe->Release();

    H264Decoder dec;
    bool accelerate = argc < 6 || atoi(argv[5]) != 0;
    int turn = argc >= 7 ? atoi(argv[6]) & 3 : 0;
    dec.SetTurn(turn);
    std::vector<uint8_t> rgb;
    int outW = 0, outH = 0, frames = 0, decoded = 0, lastW = 0, lastH = 0;
    std::vector<H264NalRange> nals;
    H264FindNals(data.data(), data.size(), nals);
    std::vector<uint8_t> au;
    auto flush = [&]() {
        if (au.empty()) return;
        frames++;
        bool key = false;
        for (size_t i = 0; i + 3 < au.size(); i++) {
            if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1) {
                int t = au[i + 3] & 0x1f;
                if (t == 5 || t == 7) key = true;
            }
        }
        if (!dec.IsOpen() && key) dec.Init(au.data(), au.size(), hintW, hintH, 30, accelerate);
        if (dec.IsOpen()) {
            if (dec.Decode(au.data(), au.size(), (int64_t)frames * 33, rgb, outW, outH)) {
                decoded++;
                lastW = outW;
                lastH = outH;
            }
        }
        au.clear();
    };
    for (size_t i = 0; i < nals.size(); i++) {
        const H264NalRange &r = nals[i];
        int type = r.data[0] & 0x1f;
        if (type == 9) { if (!au.empty()) flush(); continue; }
        au.insert(au.end(), {0, 0, 0, 1});
        au.insert(au.end(), r.data, r.data + r.size);
    }
    flush();
    printf("D3D11 attached=%d gpu=%d\n", dec.Attached(), dec.UsingGpu());
    bool ok = lastW == ((turn&1) ? hintH : hintW) && lastH == ((turn&1) ? hintW : hintH) && frames > 0 && decoded == frames && lastW > 0 && lastH > 0 && rgb.size() == (size_t)lastW * lastH * 3;
    printf("frames=%d decoded=%d size=%dx%d %s\n", frames, decoded, lastW, lastH, ok ? "OK" : "FAIL");
    if (ok) {
        FILE *o = fopen(argv[2], "wb");
        if (o) {
            fprintf(o, "P6\n%d %d\n255\n", lastW, lastH);
            fwrite(rgb.data(), 1, rgb.size(), o);
            fclose(o);
        }
    }
    dec.Close();
    MFShutdown();
    CoUninitialize();
    return ok ? 0 : 1;
}
