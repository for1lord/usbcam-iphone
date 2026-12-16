#define _WIN32_WINNT 0x0601
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include <shlwapi.h>
#include <shellapi.h>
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
#include "h264dec.h"

static const int kDevicePort = 7777;
static const int kProxyPort = 17777;

static std::mutex g_statusMutex;
static std::wstring g_status = L"Starting...";
static HANDLE g_map = nullptr;
static uint8_t *g_view = nullptr;
static std::atomic<bool> g_quit(false);
static ULONG_PTR g_gdiToken = 0;
static HWND g_hwnd = nullptr;
static HWND g_statusLabel = nullptr;
static HFONT g_font = nullptr;

static void SetStatus(const wchar_t *fmt, ...) {
    wchar_t buf[512];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf(buf, 511, fmt, ap);
    va_end(ap);
    buf[511] = 0;
    std::lock_guard<std::mutex> lk(g_statusMutex);
    g_status = buf;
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

static void SharedWriteFrame(const uint8_t *rgb, int w, int h) {
    if (!g_view) return;
    if ((size_t)w * h * 3 > USBCAM_FRAME_BYTES) return;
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
    if (w <= 0 || h <= 0 || w > USBCAM_MAX_W || h > USBCAM_MAX_H) { delete bmp; return false; }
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
    std::vector<uint8_t> rgb;
    while (!g_quit) {
        uint32_t id = 0;
        std::string serial;
        if (!UsbmuxGetDevice(id, serial)) {
            SharedClear();
            SetStatus(L"Waiting for iPhone...\nConnect USB and open USBCam on iPhone.");
            Sleep(1000);
            continue;
        }
        SetStatus(L"Connecting to %hs...", serial.c_str());
        SOCKET s = UsbmuxConnect(id, kDevicePort);
        if (s == INVALID_SOCKET) {
            SetStatus(L"iPhone found. Open USBCam app on iPhone.");
            Sleep(1200);
            continue;
        }
        // Request H.264 first. Older USBCam builds ignore the path and answer with MJPEG.
        std::string req = "GET /h264 HTTP/1.1\r\nHost: 127.0.0.1:7777\r\nConnection: close\r\n\r\n";
        if (!SendAll(s, req.data(), req.size())) { closesocket(s); Sleep(1000); continue; }
        std::string buf;
        size_t respEnd = std::string::npos;
        while (!g_quit) {
            respEnd = buf.find("\r\n\r\n");
            if (respEnd != std::string::npos) break;
            if (buf.size() > 65536) break;
            if (!RecvInto(s, buf, buf.size() + 1)) break;
        }
        if (respEnd == std::string::npos) {
            closesocket(s);
            SharedClear();
            SetStatus(L"iPhone stream closed. Reconnecting...");
            Sleep(500);
            continue;
        }
        std::string respHdr = buf.substr(0, respEnd);
        buf.erase(0, respEnd + 4);
        bool h264Mode = respHdr.find("application/x-usbcam-h264") != std::string::npos;

        uint64_t fpsStart = NowMs();
        int fpsFrames = 0;
        int lastW = 0, lastH = 0;
        auto reportFps = [&](const wchar_t *mode) {
            uint64_t now = NowMs();
            if (now - fpsStart >= 1000) {
                int fps = (int)(fpsFrames * 1000 / (now - fpsStart));
                SetStatus(L"Live: %dx%d, %d fps (%ls)\nCamera: \"USB Cam (iPhone)\"\nSettings: http://127.0.0.1:%d/control", lastW, lastH, fps, mode, kProxyPort);
                fpsStart = now;
                fpsFrames = 0;
            }
        };

        if (h264Mode) {
            H264Decoder dec;
            while (!g_quit) {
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
                bool key = (flags & 1) != 0;
                if (dec.IsOpen() && (pw != (uint32_t)dec.Width() || ph != (uint32_t)dec.Height())) dec.Close();
                if (!dec.IsOpen() && key) dec.Init(payload, pktLen, (int)pw, (int)ph);
                if (dec.IsOpen()) {
                    int outW = 0, outH = 0;
                    if (dec.Decode(payload, pktLen, (int64_t)NowMs(), rgb, outW, outH)) {
                        SharedWriteFrame(rgb.data(), outW, outH);
                        lastW = outW; lastH = outH;
                        fpsFrames++;
                    }
                }
                buf.erase(0, need);
                reportFps(L"H.264");
            }
        } else {
            while (!g_quit) {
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
                if (DecodeJpeg(jpg, contentLen, w, h, rgb)) {
                    SharedWriteFrame(rgb.data(), w, h);
                    lastW = w; lastH = h;
                    fpsFrames++;
                }
                buf.erase(0, bodyStart + contentLen);
                reportFps(L"MJPEG fallback");
            }
        }
        closesocket(s);
        SharedClear();
        SetStatus(L"iPhone stream closed. Reconnecting...");
        Sleep(500);
    }
}

// ---- local HTTP proxy to device port 7777 ----

static void ProxyClient(SOCKET c) {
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
    std::string path = (sp1 != std::string::npos && sp2 != std::string::npos) ? req.substr(sp1 + 1, sp2 - sp1 - 1) : "/";
    if (path == "/") {
        const char *red = "HTTP/1.1 302 Found\r\nLocation: /control\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send(c, red, (int)strlen(red), 0);
        closesocket(c);
        return;
    }
    uint32_t id = 0;
    std::string serial;
    SOCKET dev = INVALID_SOCKET;
    if (UsbmuxGetDevice(id, serial)) dev = UsbmuxConnect(id, kDevicePort);
    if (dev == INVALID_SOCKET) {
        const char *msg = "HTTP/1.1 503 Service Unavailable\r\nContent-Type: text/plain\r\nContent-Length: 21\r\nConnection: close\r\n\r\nOpen USBCam on iPhone";
        send(c, msg, (int)strlen(msg), 0);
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
    for (;;) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(c, &rfds);
        FD_SET(dev, &rfds);
        timeval tv2 = {5, 0};
        int sel = select(0, &rfds, nullptr, nullptr, &tv2);
        if (sel <= 0) break;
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

static void ProxyWorker() {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
    sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(kProxyPort);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (sockaddr *)&a, sizeof(a)) != 0 || listen(s, 16) != 0) {
        closesocket(s);
        return;
    }
    while (!g_quit) {
        SOCKET c = accept(s, nullptr, nullptr);
        if (c == INVALID_SOCKET) { Sleep(50); continue; }
        std::thread(ProxyClient, c).detach();
    }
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

// ---- window ----

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            g_font = CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            g_statusLabel = CreateWindowW(L"STATIC", L"Starting...", WS_CHILD | WS_VISIBLE, 14, 12, 420, 130, hwnd, nullptr, nullptr, nullptr);
            SendMessageW(g_statusLabel, WM_SETFONT, (WPARAM)g_font, TRUE);
            CreateWindowW(L"BUTTON", L"Open settings", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 14, 156, 130, 32, hwnd, (HMENU)1001, nullptr, nullptr);
            CreateWindowW(L"BUTTON", L"Exit", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 154, 156, 80, 32, hwnd, (HMENU)1002, nullptr, nullptr);
            SetTimer(hwnd, 1, 500, nullptr);
            return 0;
        }
        case WM_TIMER: {
            if (g_statusLabel) {
                std::lock_guard<std::mutex> lk(g_statusMutex);
                SetWindowTextW(g_statusLabel, g_status.c_str());
            }
            return 0;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == 1001) {
                ShellExecuteW(nullptr, L"open", L"http://127.0.0.1:17777/control", nullptr, nullptr, SW_SHOWNORMAL);
            } else if (LOWORD(wp) == 1002) {
                DestroyWindow(hwnd);
            }
            return 0;
        case WM_DESTROY:
            g_quit = true;
            KillTimer(hwnd, 1);
            if (g_font) DeleteObject(g_font);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR, int) {
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);
    Gdiplus::GdiplusStartupInput gi;
    Gdiplus::GdiplusStartup(&g_gdiToken, &gi, nullptr);

    g_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, (DWORD)usbcam_map_size(), USBCAM_SHARED_NAME);
    if (g_map) g_view = (uint8_t *)MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, (SIZE_T)usbcam_map_size());
    if (g_view) memset(g_view, 0, sizeof(USBCamSharedHeader));

    bool filterOk = RegisterFilterDll();

    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = L"USBCamPCWindow";
    RegisterClassW(&wc);
    g_hwnd = CreateWindowW(L"USBCamPCWindow", L"USBCam PC", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 460, 240, nullptr, nullptr, inst, nullptr);
    if (!filterOk) SetStatus(L"ERROR: USBCamVirtualCam.dll missing or registration failed.\nKeep USBCamPC.exe and USBCamVirtualCam.dll in one folder.");
    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);

    std::thread(StreamWorker).detach();
    std::thread(ProxyWorker).detach();
    // make proxy sure started before first click
    Sleep(150);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_quit = true;
    Sleep(200);
    if (g_view) UnmapViewOfFile(g_view);
    if (g_map) CloseHandle(g_map);
    Gdiplus::GdiplusShutdown(g_gdiToken);
    MFShutdown();
    CoUninitialize();
    WSACleanup();
    return 0;
}
