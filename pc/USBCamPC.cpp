#define _WIN32_WINNT 0x0A00
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include <shlwapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <bcrypt.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>
#include <mutex>
#include <thread>
#include <atomic>
#include <chrono>
#include "shared.h"
#include "codec_policy.h"
#include "frame_pacer.h"
#include "h264dec.h"
#if defined(__has_include)
#  if __has_include("usbcam_version.h")
#    include "usbcam_version.h"
#  endif
#endif
#ifndef USBCAM_VERSION
#define USBCAM_VERSION L"dev"
#endif

static const int kDevicePort = 7777;
static const int kDefaultProxyPort = 17777; // preferred; fallback is any free loopback port
static const UINT kTrayMsg = WM_APP + 1;
static const UINT kTrayId = 1;

static std::mutex g_statusMutex;
static bool g_liveStatus = false;
static std::wstring g_status = L"Starting...";
static std::atomic<int> g_turn{0};
static std::wstring SettingsPath() {
    wchar_t path[MAX_PATH];
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, path))) return {};
    return std::wstring(path) + L"\\USBCam.ini";
}

static std::atomic<Codec> g_codec{Codec::Auto};
static std::atomic<uint64_t> g_lastFrame{0}, g_retryAt{0};
static std::atomic<unsigned> g_sessions{0}, g_failures{0}, g_noOutput{0};
static std::atomic<uint64_t> g_maxGapMs{0};
static std::wstring g_lastIssue = L"none";

static void RecordIssue(const wchar_t *reason) {
    std::lock_guard<std::mutex> lk(g_statusMutex);
    g_lastIssue = reason;
}

static HANDLE g_map = nullptr;
static uint8_t *g_view = nullptr;
static std::atomic<bool> g_quit(false);
static std::atomic<bool> g_proxyOk(false);
static std::atomic<int> g_proxyPort(kDefaultProxyPort);
static std::atomic<int> g_activeProxyClients(0);
static std::string g_sessionToken;
static bool g_filterOk = false;
static bool g_trayAdded = false;
static ULONG_PTR g_gdiToken = 0;
static HWND g_hwnd = nullptr;
static HWND g_statusLabel = nullptr;
static HFONT g_font = nullptr;

static void UpdateStatus(bool live, const wchar_t *fmt, ...) {
    wchar_t buf[512];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf(buf, 511, fmt, ap);
    va_end(ap);
    buf[511] = 0;
    std::lock_guard<std::mutex> lk(g_statusMutex);
    g_status = buf;
    g_liveStatus = live;
}

static uint64_t NowMs() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---- usbmux plist client ----

static bool SendAll(SOCKET s, const void *data, size_t len) {
    const char *p = (const char *)data;
    while (len > 0) {
        int n = send(s, p, (int)(len > 65536 ? 65536 : len), 0);
        if (n <= 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool RecvExact(SOCKET s, void *data, size_t len) {
    char *p = (char *)data;
    while (len > 0) {
        int n = recv(s, p, (int)(len > 65536 ? 65536 : len), 0);
        if (n <= 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static SOCKET ConnectTcp(uint16_t port, int timeoutMs = 3000) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    DWORD tv = timeoutMs;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof(tv));
    sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (sockaddr *)&a, sizeof(a)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

static bool SendMuxPlist(SOCKET s, const std::string &xml, uint32_t tag) {
    uint32_t total = (uint32_t)(4 + 12 + xml.size());
    uint8_t hdr[16];
    hdr[0] = total & 0xff; hdr[1] = (total >> 8) & 0xff; hdr[2] = (total >> 16) & 0xff; hdr[3] = (total >> 24) & 0xff;
    hdr[4] = 1; hdr[5] = 0; hdr[6] = 0; hdr[7] = 0;       // version 1 (plist)
    hdr[8] = 8; hdr[9] = 0; hdr[10] = 0; hdr[11] = 0;      // message PLIST
    hdr[12] = tag & 0xff; hdr[13] = (tag >> 8) & 0xff; hdr[14] = (tag >> 16) & 0xff; hdr[15] = (tag >> 24) & 0xff;
    return SendAll(s, hdr, 16) && SendAll(s, xml.data(), xml.size());
}

static bool RecvMuxPlist(SOCKET s, std::string &xml) {
    uint8_t lenBuf[4];
    if (!RecvExact(s, lenBuf, 4)) return false;
    uint32_t total = lenBuf[0] | (lenBuf[1] << 8) | (lenBuf[2] << 16) | ((uint32_t)lenBuf[3] << 24);
    if (total < 16 || total > 16 * 1024 * 1024) return false;
    std::string body(total - 4, '\0');
    if (!RecvExact(s, &body[0], body.size())) return false;
    xml.assign(body.begin() + 12, body.end());
    return true;
}

static std::string PlistHeader() {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
           "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
           "<plist version=\"1.0\">\n<dict>\n";
}

static bool ExtractTag(const std::string &xml, size_t from, const char *tag, size_t &pos, std::string &val) {
    std::string open = std::string("<") + tag + ">";
    std::string close = std::string("</") + tag + ">";
    size_t a = xml.find(open, from);
    if (a == std::string::npos) return false;
    size_t b = xml.find(close, a + open.size());
    if (b == std::string::npos) return false;
    val = xml.substr(a + open.size(), b - (a + open.size()));
    pos = b + close.size();
    return true;
}

static bool FindKeyValue(const std::string &chunk, const char *key, const char *tag, std::string &val) {
    std::string k = std::string("<key>") + key + "</key>";
    size_t a = chunk.find(k);
    if (a == std::string::npos) return false;
    size_t p = a + k.size();
    return ExtractTag(chunk, p, tag, p, val);
}

static bool UsbmuxGetDevice(uint32_t &devid, std::string &serial) {
    SOCKET s = ConnectTcp(27015, 2000);
    if (s == INVALID_SOCKET) return false;
    std::string xml = PlistHeader() +
        "<key>ClientVersionString</key><string>USBCamPC</string>\n"
        "<key>MessageType</key><string>ListDevices</string>\n"
        "<key>ProgName</key><string>USBCamPC</string>\n"
        "<key>kLibUSBMuxVersion</key><integer>3</integer>\n"
        "</dict></plist>\n";
    bool ok = false;
    if (SendMuxPlist(s, xml, 1)) {
        std::string resp;
        if (RecvMuxPlist(s, resp)) {
            size_t listPos = resp.find("<key>DeviceList</key>");
            if (listPos != std::string::npos) {
                size_t p = resp.find("<dict>", listPos);
                while (p != std::string::npos) {
                    size_t end = resp.find("</dict>\n", p);
                    if (end == std::string::npos) end = resp.find("</dict>", p);
                    if (end == std::string::npos) break;
                    // Device entry ends with Properties dict; include enough text.
                    size_t scanEnd = resp.find("<key>MessageType</key><string>Attached</string>", end);
                    std::string chunk = resp.substr(p, (scanEnd == std::string::npos ? resp.size() : scanEnd) - p);
                    std::string type, sdev, sserial;
                    FindKeyValue(chunk, "ConnectionType", "string", type);
                    FindKeyValue(chunk, "DeviceID", "integer", sdev);
                    FindKeyValue(chunk, "SerialNumber", "string", sserial);
                    if (!sdev.empty() && (type == "USB" || type.empty())) {
                        devid = (uint32_t)strtoul(sdev.c_str(), nullptr, 10);
                        serial = sserial;
                        ok = true;
                        break;
                    }
                    // advance past Properties dict close
                    size_t props = resp.find("<key>Properties</key>", p);
                    if (props == std::string::npos) break;
                    size_t propsClose = resp.find("</dict>", props);
                    if (propsClose == std::string::npos) break;
                    p = resp.find("<dict>", propsClose);
                }
            }
        }
    }
    closesocket(s);
    return ok && devid != 0;
}

static SOCKET UsbmuxConnect(uint32_t devid, uint16_t port) {
    SOCKET s = ConnectTcp(27015, 2000);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    uint32_t netPort = htons(port);
    char buf[512];
    snprintf(buf, sizeof(buf),
        "<key>ClientVersionString</key><string>USBCamPC</string>\n"
        "<key>MessageType</key><string>Connect</string>\n"
        "<key>DeviceID</key><integer>%u</integer>\n"
        "<key>PortNumber</key><integer>%u</integer>\n"
        "<key>ProgName</key><string>USBCamPC</string>\n"
        "<key>kLibUSBMuxVersion</key><integer>3</integer>\n",
        devid, netPort);
    std::string xml = PlistHeader() + buf + "</dict></plist>\n";
    bool ok = false;
    if (SendMuxPlist(s, xml, 1)) {
        std::string resp;
        if (RecvMuxPlist(s, resp)) {
            std::string num;
            FindKeyValue(resp, "Number", "integer", num);
            ok = (num == "0");
        }
    }
    if (!ok) { closesocket(s); return INVALID_SOCKET; }
    DWORD tv = 2000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof(tv));
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
    return s;
}

// ---- shared frame ----

static void SharedClear() {
    USBCamSharedHeader *h = (USBCamSharedHeader *)g_view;
    if (!h) return;
    InterlockedIncrement64(&h->seq);
    h->width = 0; h->height = 0;
    MemoryBarrier();
    InterlockedIncrement64(&h->seq);
}

static bool SharedWriteFrame(const uint8_t *rgb, int w, int h) {
    if (!g_view) return false;
    if (w <= 0 || h <= 0 || w > USBCAM_MAX_DIM || h > USBCAM_MAX_DIM || (size_t)w * h > USBCAM_MAX_PIXELS) return false;
    USBCamSharedHeader *sh = (USBCamSharedHeader *)g_view;
    uint8_t *px = g_view + sizeof(USBCamSharedHeader);
    InterlockedIncrement64(&sh->seq); // odd: writer active
    sh->width = w;
    sh->height = h;
    sh->format = 1;
    sh->timestampMs = (LONGLONG)GetTickCount64();
    memcpy(px, rgb, (size_t)w * h * 3);
    MemoryBarrier();
    InterlockedIncrement64(&sh->seq); // even: stable
    uint64_t now = GetTickCount64();
    uint64_t prev = g_lastFrame.exchange(now);
    if (prev && now - prev > g_maxGapMs.load()) g_maxGapMs = now - prev;
    return true;
}

// ---- JPEG decode via GDI+ ----

static bool DecodeJpeg(const uint8_t *data, size_t len, int &w, int &h, std::vector<uint8_t> &rgb) {
    IStream *stream = SHCreateMemStream(data, (UINT)len);
    if (!stream) return false;
    Gdiplus::Bitmap *bmp = Gdiplus::Bitmap::FromStream(stream, FALSE);
    stream->Release();
    if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok) { delete bmp; return false; }
    w = (int)bmp->GetWidth();
    h = (int)bmp->GetHeight();
    if (w <= 0 || h <= 0 || w > USBCAM_MAX_DIM || h > USBCAM_MAX_DIM || (size_t)w * h > USBCAM_MAX_PIXELS) { delete bmp; return false; }
    Gdiplus::Rect r(0, 0, w, h);
    Gdiplus::BitmapData bd;
    memset(&bd, 0, sizeof(bd));
    if (bmp->LockBits(&r, Gdiplus::ImageLockModeRead, PixelFormat24bppRGB, &bd) != Gdiplus::Ok) {
        delete bmp;
        return false;
    }
    rgb.resize((size_t)w * h * 3);
    const uint8_t *scan = (const uint8_t *)bd.Scan0;
    if (bd.Stride >= 0) {
        for (int y = 0; y < h; y++) {
            memcpy(rgb.data() + (size_t)y * w * 3, scan + (size_t)y * bd.Stride, (size_t)w * 3);
        }
    } else {
        for (int y = 0; y < h; y++) {
            memcpy(rgb.data() + (size_t)y * w * 3, scan + (size_t)(h - 1 - y) * (-bd.Stride), (size_t)w * 3);
        }
    }
    // GDI+ returns BGR24, while the shared buffer and shader use RGB24.
    for (size_t i = 0; i < rgb.size(); i += 3) std::swap(rgb[i], rgb[i+2]);
    bmp->UnlockBits(&bd);
    delete bmp;
    return true;
}

// ---- stream receiver ----

static bool RecvInto(SOCKET s, std::string &buf, size_t need) {
    while (buf.size() < need) {
        char tmp[65536];
        int n = recv(s, tmp, sizeof(tmp), 0);
        if (n <= 0) return false;
        buf.append(tmp, n);
    }
    return true;
}

static uint32_t ReadLE32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void StreamWorker() {
    std::vector<uint8_t> rgb, scratch;
    bool allowGpu = true;
    int fpsEstimate = 60;
    CodecPolicy policy;
    HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    while (!g_quit) {
        policy.select(g_codec.load());
        g_retryAt = policy.retryAt;
        uint32_t id = 0;
        std::string serial;
        if (!UsbmuxGetDevice(id, serial)) {
            SharedClear();
            UpdateStatus(false, L"Waiting for iPhone...\nConnect USB and open USBCam on iPhone.");
            Sleep(500);
            continue;
        }
        UpdateStatus(false, L"Connecting to %hs...", serial.c_str());
        SOCKET s = UsbmuxConnect(id, kDevicePort);
        if (s == INVALID_SOCKET) {
            UpdateStatus(false, L"iPhone found. Open USBCam app on iPhone.");
            Sleep(400);
            continue;
        }
        // Request H.264 first. Older USBCam builds ignore the path and answer with MJPEG.
        // If no H.264 MFT is installed (e.g. Windows N), fall back to full MJPEG via /stream.
        bool requestedMjpeg = policy.useMjpeg(NowMs());
        std::string req = std::string("GET ") + (requestedMjpeg ? "/stream" : "/h264") +
            " HTTP/1.1\r\nHost: 127.0.0.1:7777\r\nConnection: close\r\n\r\n";
        if (!SendAll(s, req.data(), req.size())) { closesocket(s); Sleep(300); continue; }
        std::string buf;
        size_t respEnd = std::string::npos;
        while (!g_quit) {
            respEnd = buf.find("\r\n\r\n");
            if (respEnd != std::string::npos) break;
            if (buf.size() > 65536) break;
            if (!RecvInto(s, buf, buf.size() + 1)) break;
        }
        if (respEnd == std::string::npos) {
            RecordIssue(L"Stream header missing or timed out");
            closesocket(s);
            SharedClear();
            UpdateStatus(false, L"iPhone stream closed. Reconnecting...");
            Sleep(150);
            continue;
        }
        std::string respHdr = buf.substr(0, respEnd);
        buf.erase(0, respEnd + 4);
        bool h264Mode = respHdr.find("application/x-usbcam-h264") != std::string::npos;

        FramePacer pacer(SharedWriteFrame);
        ++g_sessions;
        uint64_t fpsStart = NowMs(), lastOutput = fpsStart, bytes = 0;
        uint64_t publishedStart = pacer.published();
        int lastW = 0, lastH = 0;
        double decodeMs = 0;
        unsigned packets = 0;
        const wchar_t *issue = nullptr;
        bool gpuActive = false;
        bool retryCpu = false;
        auto publish = [&](int w, int h) {
            pacer.submit(rgb, w, h);
            lastW = w;
            lastH = h;
            lastOutput = NowMs();
            if (h264Mode) {
                policy.recovered();
                g_retryAt = 0;
            }
        };
        auto report = [&](size_t size, std::chrono::steady_clock::time_point start, bool output) {
            decodeMs += std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start).count();
            ++packets;
            bytes += size;
            if (!output) ++g_noOutput;
            uint64_t now = NowMs();
            if (!issue && now - lastOutput >= 2000)
                issue = h264Mode ? L"No H.264 output for 2 s" : L"No MJPEG output for 2 s";
            if (now - fpsStart >= 1000) {
                uint64_t publishedNow = pacer.published();
                int fps = (int)((publishedNow - publishedStart) * 1000 / (now - fpsStart));
                if (fps >= 1 && fps <= 240) fpsEstimate = fps;
                const wchar_t *mode = h264Mode ? (gpuActive ? L"H.264 GPU" : L"H.264 CPU") :
                    (policy.mode == Codec::Mjpeg ? L"MJPEG" : L"MJPEG fallback");
                UpdateStatus(true, L"%dx%d, %d fps (%ls)\n%.2f Mbps | Decode + publish: %.2f ms/packet\n"
                          L"Camera: \"USB Cam (iPhone)\"\nSettings: http://127.0.0.1:%d/control",
                          lastW, lastH, fps, mode, bytes * 0.008 / (now - fpsStart),
                          decodeMs / packets, g_proxyPort.load());
                fpsStart = now;
                publishedStart = publishedNow;
                bytes = packets = 0;
                decodeMs = 0;
            }
        };

        if (h264Mode) {
            H264Decoder dec;
            while (!g_quit && !issue && g_codec.load() == policy.mode) {
                if (buf.size() < 20) {
                    if (!RecvInto(s, buf, buf.size() + 1)) break;
                    continue;
                }
                const uint8_t *hp = (const uint8_t *)buf.data();
                uint32_t magic = ReadLE32(hp);
                uint32_t pktLen = ReadLE32(hp + 4);
                uint32_t pw = ReadLE32(hp + 8);
                uint32_t ph = ReadLE32(hp + 12);
                uint32_t flags = ReadLE32(hp + 16);
                if (magic != 0x31485355u || pktLen == 0 || pktLen > 32u * 1024u * 1024u || pw > 8192 || ph > 8192) break;
                size_t need = 20 + (size_t)pktLen;
                if (buf.size() < need) {
                    if (!RecvInto(s, buf, buf.size() + 1)) break;
                    continue;
                }
                const uint8_t *payload = (const uint8_t *)buf.data() + 20;
                auto start = std::chrono::steady_clock::now();
                bool key = (flags & 1) != 0;
                if (dec.IsOpen() && (pw != (uint32_t)dec.Width() || ph != (uint32_t)dec.Height())) dec.Close();
                if (!dec.IsOpen() && key) {
                    if (!dec.Init(payload, pktLen, (int)pw, (int)ph, fpsEstimate, allowGpu)) {
                        issue = L"H.264 initialization failed";
                        break;
                    }
                }
                int outW = 0, outH = 0;
                dec.SetTurn(g_turn.load());
                bool output = dec.IsOpen() && dec.Decode(payload, pktLen, (int64_t)NowMs(), rgb, outW, outH);
                gpuActive = dec.UsingGpu();
                if (output) publish(outW, outH);
                report(pktLen, start, output);
                if (issue && dec.Attached() && g_view) {
                    allowGpu = false;
                    retryCpu = true;
                    issue = L"GPU stalled, retrying H.264 on CPU";
                }
                buf.erase(0, need);
            }
        } else if (policy.mode == Codec::H264) {
            issue = L"iPhone did not provide H.264";
        } else {
            while (!g_quit && !issue && g_codec.load() == policy.mode) {
                if (requestedMjpeg && !policy.useMjpeg(NowMs())) {
                    // Keep a working MJPEG stream alive on machines without the decoder.
                    IMFTransform *probe = nullptr;
                    if (SUCCEEDED(CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr,
                            CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&probe))) && probe) {
                        probe->Release();
                        break;
                    }
                    policy.failed(NowMs());
                    g_retryAt = policy.retryAt;
                    RecordIssue(L"H.264 decoder unavailable");
                }
                size_t hdrEnd = buf.find("\r\n\r\n");
                if (hdrEnd == std::string::npos) {
                    if (buf.size() > 65536) break;
                    char tmp[65536];
                    int n = recv(s, tmp, sizeof(tmp), 0);
                    if (n <= 0) break;
                    buf.append(tmp, n);
                    continue;
                }
                std::string hdr = buf.substr(0, hdrEnd);
                size_t clPos = hdr.find("Content-Length:");
                if (clPos == std::string::npos) clPos = hdr.find("content-length:");
                if (clPos == std::string::npos) { buf.erase(0, hdrEnd + 4); continue; }
                size_t contentLen = (size_t)strtoull(hdr.c_str() + clPos + 15, nullptr, 10);
                if (contentLen == 0 || contentLen > 32 * 1024 * 1024) { buf.erase(0, hdrEnd + 4); continue; }
                size_t bodyStart = hdrEnd + 4;
                if (!RecvInto(s, buf, bodyStart + contentLen)) break;
                const uint8_t *jpg = (const uint8_t *)buf.data() + bodyStart;
                int w = 0, h = 0;
                auto start = std::chrono::steady_clock::now();
                bool output = DecodeJpeg(jpg, contentLen, w, h, rgb);
                if (output) {
                    RotateRgb(rgb, w, h, g_turn.load(), scratch);
                    publish(w, h);
                }
                report(contentLen, start, output);
                buf.erase(0, bodyStart + contentLen);
            }
        }
        if (issue) {
            ++g_failures;
            RecordIssue(issue);
            if (h264Mode && g_view && !retryCpu) {
                policy.failed(NowMs());
                g_retryAt = policy.retryAt;
            }
        } else if (!g_quit && g_codec.load() == policy.mode &&
                   !(requestedMjpeg && !policy.useMjpeg(NowMs()))) {
            RecordIssue(L"Stream interrupted or timed out");
        }
        pacer.stop();
        closesocket(s);
        SharedClear();
        UpdateStatus(false, L"%ls. Reconnecting...", issue ? issue : L"Stream closed");
        Sleep(issue && policy.mode == Codec::H264 ? 1000 : 150);
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

// ---- local HTTP proxy to device port 7777 ----

static std::string LowerAscii(std::string s) {
    for (char &c : s) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    return s;
}

static std::string TrimAscii(const std::string &s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) b--;
    return s.substr(a, b - a);
}

static bool GetHeaderValue(const std::string &req, const char *name, std::string &out) {
    size_t hdrEnd = req.find("\r\n\r\n");
    size_t end = (hdrEnd == std::string::npos) ? req.size() : hdrEnd;
    size_t pos = req.find("\r\n");
    if (pos == std::string::npos) return false;
    pos += 2;
    size_t nlen = strlen(name);
    while (pos < end) {
        size_t lineEnd = req.find("\r\n", pos);
        if (lineEnd == std::string::npos || lineEnd > end) lineEnd = end;
        if (lineEnd - pos > nlen && req[pos + nlen] == ':' && _strnicmp(req.data() + pos, name, nlen) == 0) {
            out = TrimAscii(req.substr(pos + nlen + 1, lineEnd - pos - nlen - 1));
            return true;
        }
        pos = lineEnd + 2;
    }
    return false;
}

static bool IsAllowedHost(const std::string &req) {
    std::string host;
    if (!GetHeaderValue(req, "Host", host)) return false;
    host = LowerAscii(host);
    std::string port = std::to_string(g_proxyPort.load());
    return host == "127.0.0.1" || host == "localhost" ||
           host == "127.0.0.1:" + port || host == "localhost:" + port;
}

static bool IsSameOriginRequest(const std::string &req) {
    std::string origin;
    if (GetHeaderValue(req, "Origin", origin)) {
        origin = LowerAscii(origin);
        std::string port = std::to_string(g_proxyPort.load());
        if (origin != "http://127.0.0.1:" + port && origin != "http://localhost:" + port) return false;
    }
    std::string site;
    if (GetHeaderValue(req, "Sec-Fetch-Site", site)) {
        if (LowerAscii(site) == "cross-site") return false;
    }
    return true;
}

static bool HasSessionCookie(const std::string &req) {
    if (g_sessionToken.empty()) return false;
    std::string cookies;
    if (!GetHeaderValue(req, "Cookie", cookies)) return false;
    std::string needle = "usbcam_session=" + g_sessionToken;
    size_t pos = 0;
    while ((pos = cookies.find(needle, pos)) != std::string::npos) {
        bool startOk = (pos == 0 || cookies[pos - 1] == ' ' || cookies[pos - 1] == ';');
        size_t end = pos + needle.size();
        bool endOk = (end == cookies.size() || cookies[end] == ';');
        if (startOk && endOk) return true;
        pos = end;
    }
    return false;
}

static void SendHttpError(SOCKET c, const char *status, const char *body) {
    char resp[512];
    int n = snprintf(resp, sizeof(resp),
        "HTTP/1.1 %s\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: %zu\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n%s",
        status, strlen(body), body);
    if (n > 0) send(c, resp, n, 0);
}

static void ProxyClientInner(SOCKET c) {
    DWORD tv = 3000;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
    std::string req;
    char tmp[4096];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 16384) {
        int n = recv(c, tmp, sizeof(tmp), 0);
        if (n <= 0) { closesocket(c); return; }
        req.append(tmp, n);
    }
    size_t sp1 = req.find(' ');
    size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : req.find(' ', sp1 + 1);
    std::string method = (sp1 == std::string::npos) ? std::string() : req.substr(0, sp1);
    std::string path = (sp1 != std::string::npos && sp2 != std::string::npos) ? req.substr(sp1 + 1, sp2 - sp1 - 1) : "/";
    if (method != "GET" && method != "HEAD") {
        SendHttpError(c, "405 Method Not Allowed", "Only GET is allowed");
        closesocket(c);
        return;
    }
    // Reject DNS-rebinding hosts and cross-origin browser requests.
    if (!IsAllowedHost(req) || !IsSameOriginRequest(req)) {
        SendHttpError(c, "403 Forbidden", "Forbidden origin");
        closesocket(c);
        return;
    }
    if (path == "/") {
        const char *red = "HTTP/1.1 302 Found\r\nLocation: /control\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send(c, red, (int)strlen(red), 0);
        closesocket(c);
        return;
    }
    bool isControl = path.compare(0, 8, "/control") == 0;
    if (isControl && !HasSessionCookie(req)) {
        // Local UI bootstrap: set a SameSite=Strict per-process cookie, then redirect to the same page.
        std::string resp = "HTTP/1.1 302 Found\r\nLocation: /control\r\nSet-Cookie: usbcam_session=" + g_sessionToken +
            "; Path=/; HttpOnly; SameSite=Strict\r\nCache-Control: no-store\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send(c, resp.data(), (int)resp.size(), 0);
        closesocket(c);
        return;
    }
    if (!HasSessionCookie(req)) {
        std::string msg = "Open http://127.0.0.1:" + std::to_string(g_proxyPort.load()) + "/control first";
        SendHttpError(c, "403 Forbidden", msg.c_str());
        closesocket(c);
        return;
    }
    uint32_t id = 0;
    std::string serial;
    SOCKET dev = INVALID_SOCKET;
    if (UsbmuxGetDevice(id, serial)) dev = UsbmuxConnect(id, kDevicePort);
    if (dev == INVALID_SOCKET) {
        SendHttpError(c, "503 Service Unavailable", "Open USBCam on iPhone");
        closesocket(c);
        return;
    }
    std::string forwarded = req;
    // ensure Host header points to device port
    size_t hp = forwarded.find("\r\nHost:");
    if (hp != std::string::npos) {
        size_t endl = forwarded.find("\r\n", hp + 2);
        if (endl != std::string::npos) forwarded.replace(hp + 2, endl - (hp + 2), "Host: 127.0.0.1:7777");
    }
    if (!SendAll(dev, forwarded.data(), forwarded.size())) { closesocket(dev); closesocket(c); return; }
    DWORD devTv = 0;
    setsockopt(dev, SOL_SOCKET, SO_RCVTIMEO, (const char *)&devTv, sizeof(devTv));
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&devTv, sizeof(devTv));
    char buf[65536];
    while (!g_quit) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(c, &rfds);
        FD_SET(dev, &rfds);
        timeval tv2 = {1, 0};
        int sel = select(0, &rfds, nullptr, nullptr, &tv2);
        if (sel <= 0) {
            if (sel == 0) continue;
            break;
        }
        if (FD_ISSET(dev, &rfds)) {
            int n = recv(dev, buf, sizeof(buf), 0);
            if (n <= 0) break;
            if (!SendAll(c, buf, n)) break;
        }
        if (FD_ISSET(c, &rfds)) {
            int n = recv(c, buf, sizeof(buf), 0);
            if (n <= 0) break;
            if (!SendAll(dev, buf, n)) break;
        }
    }
    closesocket(dev);
    closesocket(c);
}

static void ProxyClient(SOCKET c) {
    g_activeProxyClients++;
    ProxyClientInner(c);
    g_activeProxyClients--;
}

static SOCKET BindProxyListener(uint16_t requestedPort, int &actualPort) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&one, sizeof(one));
    sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(requestedPort);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (sockaddr *)&a, sizeof(a)) != 0 || listen(s, 16) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    sockaddr_in bound;
    int boundLen = sizeof(bound);
    memset(&bound, 0, sizeof(bound));
    if (getsockname(s, (sockaddr *)&bound, &boundLen) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    actualPort = ntohs(bound.sin_port);
    return s;
}

static void ProxyWorker() {
    int port = 0;
    SOCKET s = BindProxyListener((uint16_t)kDefaultProxyPort, port);
    if (s == INVALID_SOCKET) {
        // Preferred port is busy: let the OS pick any free loopback port.
        s = BindProxyListener(0, port);
    }
    if (s == INVALID_SOCKET) return;
    g_proxyPort = port;
    g_proxyOk = true;
    while (!g_quit) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        timeval tv = {0, 200000};
        int sel = select(0, &rfds, nullptr, nullptr, &tv);
        if (sel <= 0) continue;
        SOCKET c = accept(s, nullptr, nullptr);
        if (c == INVALID_SOCKET) { Sleep(50); continue; }
        std::thread(ProxyClient, c).detach();
    }
    g_proxyOk = false;
    closesocket(s);
}

// ---- filter registration ----

static bool RegisterFilterDll() {
    wchar_t exePath[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    wchar_t *slash = wcsrchr(exePath, L'\\');
    if (!slash) return false;
    *(slash + 1) = 0;
    std::wstring dllPath = std::wstring(exePath) + L"USBCamVirtualCam.dll";
    HMODULE mod = LoadLibraryW(dllPath.c_str());
    if (!mod) return false;
    typedef HRESULT (STDAPICALLTYPE *RegFn)(void);
    RegFn reg = (RegFn)GetProcAddress(mod, "DllRegisterServer");
    bool ok = reg && SUCCEEDED(reg());
    FreeLibrary(mod);
    return ok;
}

// ---- window, tray, diagnostics, autostart ----

static const wchar_t *kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t *kRunValue = L"USBCamPC";

static bool IsAutostartEnabled() {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    wchar_t buf[MAX_PATH * 2 + 8];
    DWORD sz = sizeof(buf);
    LONG r = RegQueryValueExW(k, kRunValue, nullptr, nullptr, (LPBYTE)buf, &sz);
    RegCloseKey(k);
    if (r != ERROR_SUCCESS) return false;
    buf[(sizeof(buf) / sizeof(buf[0])) - 1] = 0;
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    std::wstring want = std::wstring(L"\"") + exe + L"\"";
    return _wcsicmp(buf, want.c_str()) == 0;
}

static bool SetAutostart(bool on) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return false;
    LONG r = ERROR_SUCCESS;
    if (on) {
        wchar_t exe[MAX_PATH];
        DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) { RegCloseKey(k); return false; }
        std::wstring val = std::wstring(L"\"") + exe + L"\"";
        r = RegSetValueExW(k, kRunValue, 0, REG_SZ, (const BYTE *)val.c_str(), (DWORD)((val.size() + 1) * sizeof(wchar_t)));
    } else {
        r = RegDeleteValueW(k, kRunValue);
        if (r == ERROR_FILE_NOT_FOUND) r = ERROR_SUCCESS;
    }
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}

static std::string MakeSessionToken() {
    unsigned char bytes[16] = {0};
    if (BCryptGenRandom(nullptr, bytes, (ULONG)sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        uint64_t v = (uint64_t)q.QuadPart ^ GetTickCount64() ^ (uintptr_t)&bytes;
        memcpy(bytes, &v, sizeof(v));
        memcpy(bytes + 8, &v, sizeof(v));
    }
    static const char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(sizeof(bytes) * 2);
    for (unsigned char b : bytes) {
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 15]);
    }
    return out;
}

static std::wstring BuildDiagnostics() {
    wchar_t exe[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dll = exe;
    size_t slash = dll.find_last_of(L'\\');
    if (slash != std::wstring::npos) dll = dll.substr(0, slash + 1);
    dll += L"USBCamVirtualCam.dll";
    std::wstring status, lastIssue;
    {
        std::lock_guard<std::mutex> lk(g_statusMutex);
        status = g_status;
        lastIssue = g_lastIssue;
    }
    int sw = 0, sh = 0;
    if (g_view) {
        USBCamSharedHeader *h = (USBCamSharedHeader *)g_view;
        sw = h->width;
        sh = h->height;
    }
    uint64_t last = g_lastFrame.load(), retry = g_retryAt.load(), now = NowMs();
    std::wstring age = last ? std::to_wstring(GetTickCount64() - last) + L" ms" : L"none";
    std::wstring wait = retry > now ? std::to_wstring((retry - now + 999)/1000) + L" s" : L"none";
    wchar_t buf[2048];
    _snwprintf(buf, 2047,
        L"USBCam PC diagnostics\r\nVersion: %ls\r\nStatus: %ls\r\nProxy 127.0.0.1:%d: %ls\r\n"
        L"Filter registration: %ls\r\nAutostart: %ls\r\nShared frame: %dx%d | Mount: %d deg CW\r\n"
        L"Last published frame age: %ls | Max gap: %llu ms\r\nStream sessions: %u | Failures: %u\r\n"
        L"Packets without immediate output: %u\r\nLast issue: %ls\r\nH.264 retry in: %ls\r\nExe: %ls\r\nDLL: %ls",
        USBCAM_VERSION, status.c_str(), g_proxyPort.load(), g_proxyOk ? L"OK" : L"FAILED",
        g_filterOk ? L"OK" : L"FAILED", IsAutostartEnabled() ? L"on" : L"off",
        sw, sh, g_turn.load()*90, age.c_str(), (unsigned long long)g_maxGapMs.load(), g_sessions.load(), g_failures.load(), g_noOutput.load(),
        lastIssue.c_str(), wait.c_str(), exe, dll.c_str());
    buf[2047] = 0;
    return buf;
}

static void CopyToClipboard(HWND hwnd, const std::wstring &text) {
    if (!OpenClipboard(hwnd)) return;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem) {
        void *p = GlobalLock(mem);
        if (p) {
            memcpy(p, text.c_str(), bytes);
            GlobalUnlock(mem);
            if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
        } else {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
}

static void AddTrayIcon() {
    if (g_trayAdded) return;
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwnd;
    nid.uID = kTrayId;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kTrayMsg;
    nid.hIcon = LoadIconW(nullptr, MAKEINTRESOURCEW(32512)); // IDI_APPLICATION
    wcscpy(nid.szTip, L"USBCam PC");
    if (Shell_NotifyIconW(NIM_ADD, &nid)) g_trayAdded = true;
}

static void RemoveTrayIcon() {
    if (!g_trayAdded) return;
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwnd;
    nid.uID = kTrayId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    g_trayAdded = false;
}

static void ShowTrayMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, 1001, L"Open settings");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 1002, L"Exit");
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            g_font = CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            g_statusLabel = CreateWindowW(L"STATIC", L"Starting...", WS_CHILD | WS_VISIBLE, 14, 12, 420, 130, hwnd, nullptr, nullptr, nullptr);
            SendMessageW(g_statusLabel, WM_SETFONT, (WPARAM)g_font, TRUE);
            CreateWindowW(L"BUTTON", L"Open settings", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 14, 156, 130, 32, hwnd, (HMENU)1001, nullptr, nullptr);
            CreateWindowW(L"BUTTON", L"Exit", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 154, 156, 80, 32, hwnd, (HMENU)1002, nullptr, nullptr);
            CreateWindowW(L"BUTTON", L"Autostart: off", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 14, 198, 140, 30, hwnd, (HMENU)1003, nullptr, nullptr);
            CreateWindowW(L"BUTTON", L"Diagnostics", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 164, 198, 100, 30, hwnd, (HMENU)1004, nullptr, nullptr);
            HWND label = CreateWindowW(L"STATIC", L"Codec", WS_CHILD | WS_VISIBLE,
                280, 161, 52, 24, hwnd, nullptr, nullptr, nullptr);
            HWND codec = CreateWindowW(L"COMBOBOX", nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST,
                334, 157, 94, 120, hwnd, (HMENU)1005, nullptr, nullptr);
            SendMessageW(label, WM_SETFONT, (WPARAM)g_font, TRUE);
            SendMessageW(codec, WM_SETFONT, (WPARAM)g_font, TRUE);
            for (auto name : {L"Auto", L"H.264", L"MJPEG"})
                SendMessageW(codec, CB_ADDSTRING, 0, (LPARAM)name);
            SendMessageW(codec, CB_SETCURSEL, (WPARAM)g_codec.load(), 0);
            HWND mount = CreateWindowW(L"STATIC", L"Mount", WS_CHILD | WS_VISIBLE,
                280, 203, 54, 24, hwnd, nullptr, nullptr, nullptr);
            HWND angle = CreateWindowW(L"COMBOBOX", nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST,
                334, 199, 94, 150, hwnd, (HMENU)1006, nullptr, nullptr);
            SendMessageW(mount, WM_SETFONT, (WPARAM)g_font, TRUE);
            SendMessageW(angle, WM_SETFONT, (WPARAM)g_font, TRUE);
            for (auto name : {L"0°", L"90° CW", L"180°", L"90° CCW"})
                SendMessageW(angle, CB_ADDSTRING, 0, (LPARAM)name);
            std::wstring ini = SettingsPath();
            if (!ini.empty()) g_turn = GetPrivateProfileIntW(L"Video", L"MountQuarterTurns", 0, ini.c_str()) & 3;
            SendMessageW(angle, CB_SETCURSEL, g_turn.load(), 0);
            SetDlgItemTextW(hwnd, 1003, IsAutostartEnabled() ? L"Autostart: on" : L"Autostart: off");
            SetTimer(hwnd, 1, 500, nullptr);
            return 0;
        }
        case WM_TIMER: {
            if (g_statusLabel) {
                std::wstring text;
                bool live;
                {
                    std::lock_guard<std::mutex> lk(g_statusMutex);
                    text = g_status;
                    live = g_liveStatus;
                }
                uint64_t retry = g_retryAt.load(), now = NowMs();
                if (retry > now && g_codec == Codec::Auto)
                    text += L"\nH.264 retry in " + std::to_wstring((retry - now + 999)/1000) + L" s";
                uint64_t last = g_lastFrame.load();
                if (last && GetTickCount64() - last >= 1000 && live)
                    text = L"No new frames. Waiting for stream recovery...";
                if (!g_proxyOk) text = L"WARNING: local control server is unavailable.\r\n" + text;
                if (!g_filterOk) text = L"ERROR: USBCamVirtualCam.dll missing or registration failed.\r\n" + text;
                SetWindowTextW(g_statusLabel, text.c_str());
            }
            return 0;
        }
        case WM_SIZE:
            if (wp == SIZE_MINIMIZED) {
                ShowWindow(hwnd, SW_HIDE);
                AddTrayIcon();
            }
            return 0;
        case kTrayMsg:
            if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK) {
                RemoveTrayIcon();
                ShowWindow(hwnd, SW_SHOW);
                ShowWindow(hwnd, SW_RESTORE);
                SetForegroundWindow(hwnd);
            } else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
                ShowTrayMenu(hwnd);
            }
            return 0;
        case WM_COMMAND: {
            int id = LOWORD(wp);
            if (id == 1001) {
                wchar_t url[128];
                _snwprintf(url, 127, L"http://127.0.0.1:%d/control", g_proxyPort.load());
                url[127] = 0;
                ShellExecuteW(nullptr, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
            } else if (id == 1002) {
                DestroyWindow(hwnd);
            } else if (id == 1003) {
                bool enable = !IsAutostartEnabled();
                if (SetAutostart(enable)) SetDlgItemTextW(hwnd, 1003, enable ? L"Autostart: on" : L"Autostart: off");
                else MessageBoxW(hwnd, L"Failed to update the Windows autostart registry key.", L"USBCam PC", MB_ICONWARNING);
            } else if (id == 1005 && HIWORD(wp) == CBN_SELCHANGE) {
                LRESULT choice = SendDlgItemMessageW(hwnd, 1005, CB_GETCURSEL, 0, 0);
                if (choice >= 0 && choice <= 2) g_codec = static_cast<Codec>(choice);
            } else if (id == 1006 && HIWORD(wp) == CBN_SELCHANGE) {
                LRESULT choice = SendDlgItemMessageW(hwnd, 1006, CB_GETCURSEL, 0, 0);
                if (choice >= 0 && choice <= 3) {
                    g_turn = (int)choice;
                    std::wstring ini = SettingsPath();
                    if (ini.empty() || !WritePrivateProfileStringW(L"Video", L"MountQuarterTurns",
                            std::to_wstring(choice).c_str(), ini.c_str()))
                        MessageBoxW(hwnd, L"Could not save mount angle.", L"USBCam PC", MB_ICONWARNING);
                }
            } else if (id == 1004) {
                std::wstring diag = BuildDiagnostics();
                CopyToClipboard(hwnd, diag);
                std::wstring msg = L"Diagnostics copied to clipboard:\r\n\r\n" + diag;
                MessageBoxW(hwnd, msg.c_str(), L"USBCam PC diagnostics", MB_ICONINFORMATION);
            }
            return 0;
        }
        case WM_DESTROY:
            RemoveTrayIcon();
            g_quit = true;
            KillTimer(hwnd, 1);
            if (g_font) DeleteObject(g_font);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR, int) {
    HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\USBCamPCSingleInstance");
    if (single && GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(nullptr, L"USBCam PC is already running. Check the notification area for its window.", L"USBCam PC", MB_ICONINFORMATION);
        CloseHandle(single);
        return 0;
    }
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);
    Gdiplus::GdiplusStartupInput gi;
    Gdiplus::GdiplusStartup(&g_gdiToken, &gi, nullptr);

    g_sessionToken = MakeSessionToken();
    g_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, (DWORD)usbcam_map_size(), USBCAM_SHARED_NAME);
    if (g_map) g_view = (uint8_t *)MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, (SIZE_T)usbcam_map_size());
    if (g_view) memset(g_view, 0, sizeof(USBCamSharedHeader));

    g_filterOk = RegisterFilterDll();

    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = L"USBCamPCWindow";
    RegisterClassW(&wc);
    g_hwnd = CreateWindowW(L"USBCamPCWindow", L"USBCam PC " USBCAM_VERSION, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 460, 280, nullptr, nullptr, inst, nullptr);
    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);

    std::thread streamThread(StreamWorker);
    std::thread proxyThread(ProxyWorker);
    // let the proxy bind before the first click on Open settings
    Sleep(150);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_quit = true;
    streamThread.join();
    proxyThread.join();
    for (int i = 0; i < 50 && g_activeProxyClients.load() > 0; i++) Sleep(100);
    if (g_view) UnmapViewOfFile(g_view);
    if (g_map) CloseHandle(g_map);
    Gdiplus::GdiplusShutdown(g_gdiToken);
    MFShutdown();
    CoUninitialize();
    WSACleanup();
    if (single) CloseHandle(single);
    return 0;
}
