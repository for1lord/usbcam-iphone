#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <timeapi.h>
#include <objbase.h>
#include <dshow.h>
#include <strmif.h>
#include <uuids.h>
#include <ks.h>
#include <ksmedia.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <vector>
#include <string>
#include <atomic>
#include <thread>
#include <mutex>
#include "frame_reader.h"

static const GUID kFilterClsid = {0x7c3e4b61, 0x9a2d, 0x4e8f, {0x9b, 0x11, 0x2a, 0x5c, 0x7d, 0xe0, 0x1f, 0x42}};
static const GUID kVideoInputCategory = {0x860bb310, 0x5d01, 0x11d0, {0xbd, 0x3b, 0x00, 0xa0, 0xc9, 0x11, 0xce, 0x86}};
static const wchar_t *kFriendlyName = L"USB Cam (iPhone)";
static const wchar_t *kFilterClsidStr = L"{7C3E4B61-9A2D-4E8F-9B11-2A5C7DE01F42}";

static const int kFps = 60;
static const REFERENCE_TIME kFrameDur = 10000000 / kFps;

static volatile LONG g_cDllRefs = 0;
static HINSTANCE g_hinst = nullptr;

struct FormatDesc {
    int width;
    int height;
    const GUID *subtype;
    int bits;
};

// RGB32 only: libdshowcapture (OBS) maps MEDIASUBTYPE_RGB24 to 4-byte XRGB.
static const FormatDesc kFormats[] = {
    {640, 480, &MEDIASUBTYPE_RGB32, 32},
    {1280, 720, &MEDIASUBTYPE_RGB32, 32},
    {1920, 1080, &MEDIASUBTYPE_RGB32, 32},
    {720, 1280, &MEDIASUBTYPE_RGB32, 32},
    {1080, 1920, &MEDIASUBTYPE_RGB32, 32},
};
static const int kFormatCount = (int)(sizeof(kFormats) / sizeof(kFormats[0]));

static int FrameBytes(int w, int h, const GUID &subtype) {
    if (subtype == MEDIASUBTYPE_RGB32) return w * h * 4;
    if (subtype == MEDIASUBTYPE_YUY2) return w * h * 2;
    return w * h * 3;
}

static void FreeMediaType(AM_MEDIA_TYPE &mt) {
    if (mt.cbFormat) CoTaskMemFree(mt.pbFormat);
    if (mt.pUnk) mt.pUnk->Release();
    memset(&mt, 0, sizeof(mt));
}

static bool CopyMediaType(AM_MEDIA_TYPE &dst, const AM_MEDIA_TYPE &src) {
    dst = src;
    if (src.cbFormat) {
        dst.pbFormat = (BYTE *)CoTaskMemAlloc(src.cbFormat);
        if (!dst.pbFormat) return false;
        memcpy(dst.pbFormat, src.pbFormat, src.cbFormat);
    }
    if (dst.pUnk) dst.pUnk->AddRef();
    return true;
}

static bool MakeVideoType(int idx, AM_MEDIA_TYPE &mt) {
    if (idx < 0 || idx >= kFormatCount) return false;
    const FormatDesc &f = kFormats[idx];
    memset(&mt, 0, sizeof(mt));
    mt.majortype = MEDIATYPE_Video;
    mt.subtype = *f.subtype;
    mt.bFixedSizeSamples = TRUE;
    mt.bTemporalCompression = FALSE;
    mt.lSampleSize = FrameBytes(f.width, f.height, mt.subtype);
    mt.formattype = FORMAT_VideoInfo;
    mt.cbFormat = sizeof(VIDEOINFOHEADER);
    mt.pbFormat = (BYTE *)CoTaskMemAlloc(mt.cbFormat);
    if (!mt.pbFormat) return false;
    memset(mt.pbFormat, 0, mt.cbFormat);
    VIDEOINFOHEADER *vih = (VIDEOINFOHEADER *)mt.pbFormat;
    vih->AvgTimePerFrame = kFrameDur;
    vih->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    vih->bmiHeader.biWidth = f.width;
    vih->bmiHeader.biHeight = -(LONG)f.height;
    vih->bmiHeader.biPlanes = 1;
    vih->bmiHeader.biBitCount = (WORD)f.bits;
    vih->bmiHeader.biCompression = (mt.subtype == MEDIASUBTYPE_YUY2) ? MAKEFOURCC('Y', 'U', 'Y', '2') : BI_RGB;
    vih->bmiHeader.biSizeImage = mt.lSampleSize;
    vih->rcTarget = {0, 0, f.width, f.height};
    vih->rcSource = vih->rcTarget;
    return true;
}

static int FindFormatIndex(const AM_MEDIA_TYPE *pmt) {
    if (!pmt || pmt->formattype != FORMAT_VideoInfo || !pmt->pbFormat || pmt->cbFormat < sizeof(VIDEOINFOHEADER)) return -1;
    const VIDEOINFOHEADER *vih = (const VIDEOINFOHEADER *)pmt->pbFormat;
    for (int i = 0; i < kFormatCount; i++) {
        if (*kFormats[i].subtype == pmt->subtype && kFormats[i].width == vih->bmiHeader.biWidth && kFormats[i].height == abs(vih->bmiHeader.biHeight)) return i;
    }
    return -1;
}

static void InterpRGB(const uint8_t *src, int sw, int sh, float fx, float fy, uint8_t *out) {
    if (fx < 0) fx = 0;
    if (fy < 0) fy = 0;
    if (fx > sw - 1) fx = (float)(sw - 1);
    if (fy > sh - 1) fy = (float)(sh - 1);
    int x0 = (int)fx, y0 = (int)fy;
    int x1 = x0 + 1 < sw ? x0 + 1 : x0;
    int y1 = y0 + 1 < sh ? y0 + 1 : y0;
    float ax = fx - x0, ay = fy - y0;
    const uint8_t *p00 = src + (size_t)y0 * sw * 3 + x0 * 3;
    const uint8_t *p10 = src + (size_t)y0 * sw * 3 + x1 * 3;
    const uint8_t *p01 = src + (size_t)y1 * sw * 3 + x0 * 3;
    const uint8_t *p11 = src + (size_t)y1 * sw * 3 + x1 * 3;
    for (int c = 0; c < 3; c++) {
        float v = (p00[c] * (1 - ax) + p10[c] * ax) * (1 - ay) + (p01[c] * (1 - ax) + p11[c] * ax) * ay;
        int iv = (int)(v + 0.5f);
        out[c] = (uint8_t)(iv < 0 ? 0 : (iv > 255 ? 255 : iv));
    }
}

class CamPin;

class CamFilter : public IBaseFilter {
public:
    CamFilter();
    virtual ~CamFilter();

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    // IPersist
    HRESULT STDMETHODCALLTYPE GetClassID(CLSID *pClassID) override;
    // IMediaFilter
    HRESULT STDMETHODCALLTYPE Stop() override;
    HRESULT STDMETHODCALLTYPE Pause() override;
    HRESULT STDMETHODCALLTYPE Run(REFERENCE_TIME tStart) override;
    HRESULT STDMETHODCALLTYPE GetState(DWORD dwMilliSeconds, FILTER_STATE *pState) override;
    HRESULT STDMETHODCALLTYPE SetSyncSource(IReferenceClock *pClock) override;
    HRESULT STDMETHODCALLTYPE GetSyncSource(IReferenceClock **ppClock) override;
    // IBaseFilter
    HRESULT STDMETHODCALLTYPE EnumPins(IEnumPins **ppEnum) override;
    HRESULT STDMETHODCALLTYPE FindPin(LPCWSTR Id, IPin **ppPin) override;
    HRESULT STDMETHODCALLTYPE QueryFilterInfo(FILTER_INFO *pInfo) override;
    HRESULT STDMETHODCALLTYPE JoinFilterGraph(IFilterGraph *pGraph, LPCWSTR pName) override;
    HRESULT STDMETHODCALLTYPE QueryVendorInfo(LPWSTR *pVendorInfo) override;

    // internal
    void OnPinConnected();
    void OnPinDisconnected();
    void SetOutputFormat(int idx);
    int OutputFormat() const { return m_formatIdx; }
    void GetOutputSize(int &w, int &h) const { w = kFormats[m_formatIdx].width; h = kFormats[m_formatIdx].height; }

private:
    volatile LONG m_ref;
    IReferenceClock *m_clock;
    IFilterGraph *m_graph;
    std::atomic<FILTER_STATE> m_state;
    CamPin *m_pin;
    int m_formatIdx;
    std::thread m_thread;
    std::atomic<bool> m_stop;
    std::atomic<bool> m_connected;
    HANDLE m_map;
    USBCamSharedHeader *m_hdr;
    uint8_t *m_view;
    std::mutex m_mapMutex;
    // Fixed-point horizontal sampling map for the scaling path, cached across frames.
    std::vector<int> m_mapX0, m_mapX1, m_mapWx;
    int m_mapSw = -1, m_mapDw = -1;

    void OpenShared();
    void CloseShared();
    void Render(int tw, int th, const GUID &subtype, uint8_t *out, const std::vector<uint8_t> &src, int sw, int sh);
    void Worker();
    void StartWorker();
    void StopWorker();
    friend class CamPin;
    friend class EnumPinsImpl;
};

class CamPin : public IPin, public IAMStreamConfig, public IKsPropertySet {
public:
    explicit CamPin(CamFilter *filter);
    virtual ~CamPin();

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    // IPin
    HRESULT STDMETHODCALLTYPE Connect(IPin *pReceivePin, const AM_MEDIA_TYPE *pmt) override;
    HRESULT STDMETHODCALLTYPE ReceiveConnection(IPin *pConnector, const AM_MEDIA_TYPE *pmt) override;
    HRESULT STDMETHODCALLTYPE Disconnect() override;
    HRESULT STDMETHODCALLTYPE ConnectedTo(IPin **pPin) override;
    HRESULT STDMETHODCALLTYPE ConnectionMediaType(AM_MEDIA_TYPE *pmt) override;
    HRESULT STDMETHODCALLTYPE QueryPinInfo(PIN_INFO *pInfo) override;
    HRESULT STDMETHODCALLTYPE QueryDirection(PIN_DIRECTION *pPinDir) override;
    HRESULT STDMETHODCALLTYPE QueryId(LPWSTR *Id) override;
    HRESULT STDMETHODCALLTYPE QueryAccept(const AM_MEDIA_TYPE *pmt) override;
    HRESULT STDMETHODCALLTYPE EnumMediaTypes(IEnumMediaTypes **ppEnum) override;
    HRESULT STDMETHODCALLTYPE QueryInternalConnections(IPin **apPin, ULONG *nPin) override;
    HRESULT STDMETHODCALLTYPE EndOfStream() override;
    HRESULT STDMETHODCALLTYPE BeginFlush() override;
    HRESULT STDMETHODCALLTYPE EndFlush() override;
    HRESULT STDMETHODCALLTYPE NewSegment(REFERENCE_TIME tStart, REFERENCE_TIME tStop, double dRate) override;
    // IAMStreamConfig
    HRESULT STDMETHODCALLTYPE SetFormat(AM_MEDIA_TYPE *pmt) override;
    HRESULT STDMETHODCALLTYPE GetFormat(AM_MEDIA_TYPE **pmt) override;
    HRESULT STDMETHODCALLTYPE GetNumberOfCapabilities(int *piCount, int *piSize) override;
    HRESULT STDMETHODCALLTYPE GetStreamCaps(int iIndex, AM_MEDIA_TYPE **pmt, BYTE *pSCC) override;
    // IKsPropertySet
    HRESULT STDMETHODCALLTYPE Set(REFGUID guidPropSet, DWORD dwPropID, LPVOID pInstanceData, DWORD cbInstanceData, LPVOID pPropData, DWORD cbPropData) override;
    HRESULT STDMETHODCALLTYPE Get(REFGUID guidPropSet, DWORD dwPropID, LPVOID pInstanceData, DWORD cbInstanceData, LPVOID pPropData, DWORD cbPropData, DWORD *pcbReturned) override;
    HRESULT STDMETHODCALLTYPE QuerySupported(REFGUID guidPropSet, DWORD dwPropID, DWORD *pTypeSupport) override;

    bool IsConnected() const { return m_peer != nullptr; }
    IMemAllocator *Allocator() { return m_alloc; }
    IMemInputPin *MemInput() { return m_memIn; }
    const AM_MEDIA_TYPE& MediaType() const { return m_mt; }

private:
    volatile LONG m_ref;
    CamFilter *m_filter;
    IPin *m_peer;
    IMemAllocator *m_alloc;
    IMemInputPin *m_memIn;
    AM_MEDIA_TYPE m_mt;
    bool m_hasMt;
};

class EnumMediaTypesImpl : public IEnumMediaTypes {
public:
    EnumMediaTypesImpl() : m_ref(1), m_pos(0) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IEnumMediaTypes)) { *ppv = this; AddRef(); return S_OK; }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&m_ref); if (!r) delete this; return (ULONG)r; }
    HRESULT STDMETHODCALLTYPE Next(ULONG cMediaTypes, AM_MEDIA_TYPE **ppMediaTypes, ULONG *pcFetched) override {
        if (!ppMediaTypes) return E_POINTER;
        ULONG fetched = 0;
        for (ULONG i = 0; i < cMediaTypes && m_pos < kFormatCount; i++, m_pos++) {
            AM_MEDIA_TYPE mt;
            if (!MakeVideoType(m_pos, mt)) break;
            ppMediaTypes[i] = (AM_MEDIA_TYPE *)CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE));
            if (!ppMediaTypes[i]) { FreeMediaType(mt); break; }
            if (!CopyMediaType(*ppMediaTypes[i], mt)) { FreeMediaType(mt); CoTaskMemFree(ppMediaTypes[i]); ppMediaTypes[i] = nullptr; break; }
            FreeMediaType(mt);
            fetched++;
        }
        if (pcFetched) *pcFetched = fetched;
        return (fetched == cMediaTypes) ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Skip(ULONG cMediaTypes) override { m_pos += cMediaTypes; if (m_pos > kFormatCount) { m_pos = kFormatCount; return S_FALSE; } return S_OK; }
    HRESULT STDMETHODCALLTYPE Reset() override { m_pos = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE Clone(IEnumMediaTypes **ppEnum) override {
        if (!ppEnum) return E_POINTER;
        EnumMediaTypesImpl *e = new EnumMediaTypesImpl();
        e->m_pos = m_pos;
        e->AddRef();
        *ppEnum = e;
        return S_OK;
    }
private:
    volatile LONG m_ref;
    int m_pos;
};

class EnumPinsImpl : public IEnumPins {
public:
    EnumPinsImpl(CamFilter *filter) : m_ref(1), m_filter(filter), m_pos(0) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IEnumPins)) { *ppv = this; AddRef(); return S_OK; }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&m_ref); if (!r) delete this; return (ULONG)r; }
    HRESULT STDMETHODCALLTYPE Next(ULONG cPins, IPin **ppPins, ULONG *pcFetched) override {
        if (!ppPins) return E_POINTER;
        ULONG fetched = 0;
        if (m_pos == 0 && cPins > 0) {
            CamPin *pin = m_filter->m_pin;
            pin->AddRef();
            ppPins[0] = static_cast<IPin *>(pin);
            fetched = 1; m_pos = 1;
        }
        if (pcFetched) *pcFetched = fetched;
        return (fetched == cPins) ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Skip(ULONG cPins) override { m_pos += (int)cPins; if (m_pos > 1) { m_pos = 1; return S_FALSE; } return S_OK; }
    HRESULT STDMETHODCALLTYPE Reset() override { m_pos = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE Clone(IEnumPins **ppEnum) override {
        if (!ppEnum) return E_POINTER;
        EnumPinsImpl *e = new EnumPinsImpl(m_filter);
        e->m_pos = m_pos;
        e->AddRef();
        *ppEnum = e;
        return S_OK;
    }
private:
    volatile LONG m_ref;
    CamFilter *m_filter;
    int m_pos;
};

// ---- CamPin ----

CamPin::CamPin(CamFilter *filter) : m_ref(1), m_filter(filter), m_peer(nullptr), m_alloc(nullptr), m_memIn(nullptr), m_hasMt(false) {
    memset(&m_mt, 0, sizeof(m_mt));
    InterlockedIncrement(&g_cDllRefs);
}

CamPin::~CamPin() {
    Disconnect();
    if (m_hasMt) FreeMediaType(m_mt);
    InterlockedDecrement(&g_cDllRefs);
}

HRESULT CamPin::QueryInterface(REFIID riid, void **ppv) {
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IPin)) {
        *ppv = static_cast<IPin *>(this);
    } else if (IsEqualIID(riid, IID_IAMStreamConfig)) {
        *ppv = static_cast<IAMStreamConfig *>(this);
    } else if (IsEqualIID(riid, IID_IKsPropertySet)) {
        *ppv = static_cast<IKsPropertySet *>(this);
    } else {
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}
ULONG CamPin::AddRef() { return (ULONG)InterlockedIncrement(&m_ref); }
ULONG CamPin::Release() { LONG r = InterlockedDecrement(&m_ref); if (!r) delete this; return (ULONG)r; }

HRESULT CamPin::Connect(IPin *pReceivePin, const AM_MEDIA_TYPE *pmt) {
    if (!pReceivePin) return E_POINTER;
    if (m_peer) return VFW_E_ALREADY_CONNECTED;
    AM_MEDIA_TYPE chosen;
    memset(&chosen, 0, sizeof(chosen));
    bool ok = false;
    if (pmt && pmt->formattype == FORMAT_VideoInfo && pmt->pbFormat) {
        int idx = FindFormatIndex(pmt);
        if (idx >= 0) {
            MakeVideoType(idx, chosen);
            ok = true;
        }
    }
    if (!ok) {
        // try current output format first, then all others
        int order[16];
        int n = 0;
        order[n++] = m_filter->OutputFormat();
        for (int i = 0; i < kFormatCount; i++) if (i != order[0]) order[n++] = i;
        for (int i = 0; i < n; i++) {
            AM_MEDIA_TYPE mt;
            if (!MakeVideoType(order[i], mt)) continue;
            HRESULT hr = pReceivePin->ReceiveConnection(this, &mt);
            if (SUCCEEDED(hr)) { chosen = mt; ok = true; break; }
            FreeMediaType(mt);
        }
        if (!ok) return VFW_E_NO_ACCEPTABLE_TYPES;
    } else {
        HRESULT hr = pReceivePin->ReceiveConnection(this, &chosen);
        if (FAILED(hr)) { FreeMediaType(chosen); return hr; }
    }

    int idx = FindFormatIndex(&chosen);
    if (idx < 0) { FreeMediaType(chosen); return VFW_E_TYPE_NOT_ACCEPTED; }
    m_filter->SetOutputFormat(idx);

    IMemInputPin *memIn = nullptr;
    if (SUCCEEDED(pReceivePin->QueryInterface(IID_IMemInputPin, (void **)&memIn)) && memIn) {
        IMemAllocator *alloc = nullptr;
        memIn->GetAllocator(&alloc);
        if (!alloc) {
            CoCreateInstance(CLSID_MemoryAllocator, nullptr, CLSCTX_INPROC_SERVER, IID_IMemAllocator, (void **)&alloc);
        }
        if (alloc) {
            ALLOCATOR_PROPERTIES req, actual;
            memset(&req, 0, sizeof(req));
            int bytes = FrameBytes(kFormats[idx].width, kFormats[idx].height, chosen.subtype);
            req.cBuffers = 2;
            req.cbBuffer = bytes;
            req.cbAlign = 1;
            req.cbPrefix = 0;
            alloc->SetProperties(&req, &actual);
            memIn->NotifyAllocator(alloc, FALSE);
            alloc->Commit();
            m_alloc = alloc;
        }
        m_memIn = memIn; // keep ref from QI
    }

    m_peer = pReceivePin;
    m_peer->AddRef();
    m_mt = chosen;
    m_hasMt = true;
    m_filter->OnPinConnected();
    return S_OK;
}

HRESULT CamPin::ReceiveConnection(IPin *, const AM_MEDIA_TYPE *) { return E_UNEXPECTED; }

HRESULT CamPin::Disconnect() {
    m_filter->OnPinDisconnected();
    if (m_alloc) { m_alloc->Decommit(); m_alloc->Release(); m_alloc = nullptr; }
    if (m_memIn) { m_memIn->Release(); m_memIn = nullptr; }
    if (m_peer) { m_peer->Release(); m_peer = nullptr; }
    if (m_hasMt) { FreeMediaType(m_mt); m_hasMt = false; }
    return S_OK;
}

HRESULT CamPin::ConnectedTo(IPin **pPin) {
    if (!pPin) return E_POINTER;
    if (!m_peer) { *pPin = nullptr; return VFW_E_NOT_CONNECTED; }
    *pPin = m_peer; m_peer->AddRef();
    return S_OK;
}

HRESULT CamPin::ConnectionMediaType(AM_MEDIA_TYPE *pmt) {
    if (!pmt) return E_POINTER;
    if (!m_hasMt) return VFW_E_NOT_CONNECTED;
    return CopyMediaType(*pmt, m_mt) ? S_OK : E_OUTOFMEMORY;
}

HRESULT CamPin::QueryPinInfo(PIN_INFO *pInfo) {
    if (!pInfo) return E_POINTER;
    pInfo->pFilter = static_cast<IBaseFilter *>(m_filter);
    m_filter->AddRef();
    pInfo->dir = PINDIR_OUTPUT;
    wcsncpy(pInfo->achName, L"Capture", 127);
    pInfo->achName[127] = 0;
    return S_OK;
}

HRESULT CamPin::QueryDirection(PIN_DIRECTION *pPinDir) {
    if (!pPinDir) return E_POINTER;
    *pPinDir = PINDIR_OUTPUT;
    return S_OK;
}

HRESULT CamPin::QueryId(LPWSTR *Id) {
    if (!Id) return E_POINTER;
    const wchar_t *name = L"Capture";
    size_t len = wcslen(name) + 1;
    *Id = (LPWSTR)CoTaskMemAlloc(len * sizeof(wchar_t));
    if (!*Id) return E_OUTOFMEMORY;
    wcscpy(*Id, name);
    return S_OK;
}

HRESULT CamPin::QueryAccept(const AM_MEDIA_TYPE *pmt) {
    return FindFormatIndex(pmt) >= 0 ? S_OK : S_FALSE;
}

HRESULT CamPin::EnumMediaTypes(IEnumMediaTypes **ppEnum) {
    if (!ppEnum) return E_POINTER;
    EnumMediaTypesImpl *e = new EnumMediaTypesImpl();
    e->AddRef();
    *ppEnum = e;
    return S_OK;
}

HRESULT CamPin::QueryInternalConnections(IPin **, ULONG *) { return E_NOTIMPL; }
HRESULT CamPin::EndOfStream() { return S_OK; }
HRESULT CamPin::BeginFlush() { return S_OK; }
HRESULT CamPin::EndFlush() { return S_OK; }
HRESULT CamPin::NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) { return S_OK; }

HRESULT CamPin::SetFormat(AM_MEDIA_TYPE *pmt) {
    int idx = FindFormatIndex(pmt);
    if (idx < 0) return VFW_E_TYPE_NOT_ACCEPTED;
    if (m_peer) return VFW_E_ALREADY_CONNECTED;
    m_filter->SetOutputFormat(idx);
    if (m_hasMt) { FreeMediaType(m_mt); m_hasMt = false; }
    MakeVideoType(idx, m_mt);
    m_hasMt = true;
    return S_OK;
}

HRESULT CamPin::GetFormat(AM_MEDIA_TYPE **pmt) {
    if (!pmt) return E_POINTER;
    *pmt = (AM_MEDIA_TYPE *)CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE));
    if (!*pmt) return E_OUTOFMEMORY;
    AM_MEDIA_TYPE tmp;
    if (!MakeVideoType(m_filter->OutputFormat(), tmp)) { CoTaskMemFree(*pmt); *pmt = nullptr; return E_OUTOFMEMORY; }
    CopyMediaType(**pmt, tmp);
    FreeMediaType(tmp);
    return S_OK;
}

HRESULT CamPin::GetNumberOfCapabilities(int *piCount, int *piSize) {
    if (!piCount || !piSize) return E_POINTER;
    *piCount = kFormatCount;
    *piSize = sizeof(VIDEO_STREAM_CONFIG_CAPS);
    return S_OK;
}

HRESULT CamPin::GetStreamCaps(int iIndex, AM_MEDIA_TYPE **pmt, BYTE *pSCC) {
    if (iIndex < 0 || iIndex >= kFormatCount) return S_FALSE;
    if (!pmt || !pSCC) return E_POINTER;
    AM_MEDIA_TYPE tmp;
    if (!MakeVideoType(iIndex, tmp)) return E_OUTOFMEMORY;
    *pmt = (AM_MEDIA_TYPE *)CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE));
    if (!*pmt) { FreeMediaType(tmp); return E_OUTOFMEMORY; }
    CopyMediaType(**pmt, tmp);
    FreeMediaType(tmp);

    VIDEO_STREAM_CONFIG_CAPS *caps = (VIDEO_STREAM_CONFIG_CAPS *)pSCC;
    memset(caps, 0, sizeof(*caps));
    caps->guid = FORMAT_VideoInfo;
    caps->VideoStandard = AnalogVideo_None;
    int w = kFormats[iIndex].width, h = kFormats[iIndex].height;
    caps->InputSize = {w, h};
    caps->MinCroppingSize = {w, h};
    caps->MaxCroppingSize = {w, h};
    caps->CropGranularityX = w;
    caps->CropGranularityY = h;
    caps->CropAlignX = w;
    caps->CropAlignY = h;
    caps->MinOutputSize = {w, h};
    caps->MaxOutputSize = {w, h};
    caps->OutputGranularityX = w;
    caps->OutputGranularityY = h;
    caps->MinFrameInterval = kFrameDur;
    caps->MaxFrameInterval = kFrameDur;
    caps->MinBitsPerSecond = (int)(8LL * FrameBytes(w, h, *kFormats[iIndex].subtype) * kFps);
    caps->MaxBitsPerSecond = caps->MinBitsPerSecond;
    return S_OK;
}

HRESULT CamPin::Set(REFGUID, DWORD, LPVOID, DWORD, LPVOID, DWORD) { return E_NOTIMPL; }

HRESULT CamPin::Get(REFGUID guidPropSet, DWORD dwPropID, LPVOID, DWORD, LPVOID pPropData, DWORD cbPropData, DWORD *pcbReturned) {
    if (IsEqualGUID(guidPropSet, AMPROPSETID_Pin) && dwPropID == AMPROPERTY_PIN_CATEGORY) {
        if (pcbReturned) *pcbReturned = sizeof(GUID);
        if (!pPropData) return S_OK;
        if (cbPropData < sizeof(GUID)) return E_NOT_SUFFICIENT_BUFFER;
        GUID cat = PIN_CATEGORY_CAPTURE;
        memcpy(pPropData, &cat, sizeof(GUID));
        return S_OK;
    }
    if (IsEqualGUID(guidPropSet, AMPROPSETID_Pin) && dwPropID == AMPROPERTY_PIN_MEDIUM) {
        return E_PROP_ID_UNSUPPORTED;
    }
    return E_PROP_ID_UNSUPPORTED;
}

HRESULT CamPin::QuerySupported(REFGUID guidPropSet, DWORD dwPropID, DWORD *pTypeSupport) {
    if (!pTypeSupport) return E_POINTER;
    if (IsEqualGUID(guidPropSet, AMPROPSETID_Pin) && dwPropID == AMPROPERTY_PIN_CATEGORY) {
        *pTypeSupport = 1;
        return S_OK;
    }
    *pTypeSupport = 0;
    return E_PROP_ID_UNSUPPORTED;
}

// ---- CamFilter ----

CamFilter::CamFilter()
    : m_ref(1), m_clock(nullptr), m_graph(nullptr), m_state(State_Stopped), m_pin(nullptr), m_formatIdx(2),
      m_stop(false), m_connected(false), m_map(nullptr), m_hdr(nullptr), m_view(nullptr) {
    m_pin = new CamPin(this);
    InterlockedIncrement(&g_cDllRefs);
}

CamFilter::~CamFilter() {
    StopWorker();
    CloseShared();
    if (m_pin) { m_pin->Release(); m_pin = nullptr; }
    if (m_clock) m_clock->Release();
    if (m_graph) m_graph->Release();
    InterlockedDecrement(&g_cDllRefs);
}

HRESULT CamFilter::QueryInterface(REFIID riid, void **ppv) {
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IPersist) || IsEqualIID(riid, IID_IMediaFilter) || IsEqualIID(riid, IID_IBaseFilter)) {
        *ppv = static_cast<IBaseFilter *>(this);
    } else {
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}
ULONG CamFilter::AddRef() { return (ULONG)InterlockedIncrement(&m_ref); }
ULONG CamFilter::Release() { LONG r = InterlockedDecrement(&m_ref); if (!r) delete this; return (ULONG)r; }

HRESULT CamFilter::GetClassID(CLSID *pClassID) {
    if (!pClassID) return E_POINTER;
    *pClassID = kFilterClsid;
    return S_OK;
}

HRESULT CamFilter::Stop() {
    m_state.store(State_Stopped);
    StopWorker();
    return S_OK;
}
HRESULT CamFilter::Pause() {
    m_state.store(State_Paused);
    return S_OK;
}
HRESULT CamFilter::Run(REFERENCE_TIME) {
    m_state.store(State_Running);
    if (m_connected) StartWorker();
    return S_OK;
}
HRESULT CamFilter::GetState(DWORD, FILTER_STATE *pState) {
    if (!pState) return E_POINTER;
    *pState = m_state.load();
    return S_OK;
}
HRESULT CamFilter::SetSyncSource(IReferenceClock *pClock) {
    if (m_clock) m_clock->Release();
    m_clock = pClock;
    if (m_clock) m_clock->AddRef();
    return S_OK;
}
HRESULT CamFilter::GetSyncSource(IReferenceClock **ppClock) {
    if (!ppClock) return E_POINTER;
    *ppClock = m_clock;
    if (m_clock) m_clock->AddRef();
    return S_OK;
}
HRESULT CamFilter::EnumPins(IEnumPins **ppEnum) {
    if (!ppEnum) return E_POINTER;
    EnumPinsImpl *e = new EnumPinsImpl(this);
    e->AddRef();
    *ppEnum = e;
    return S_OK;
}
HRESULT CamFilter::FindPin(LPCWSTR Id, IPin **ppPin) {
    if (!Id || !ppPin) return E_POINTER;
    if (wcscmp(Id, L"Capture") == 0) {
        m_pin->AddRef();
        *ppPin = static_cast<IPin *>(m_pin);
        return S_OK;
    }
    *ppPin = nullptr;
    return VFW_E_NOT_FOUND;
}
HRESULT CamFilter::QueryFilterInfo(FILTER_INFO *pInfo) {
    if (!pInfo) return E_POINTER;
    wcsncpy(pInfo->achName, kFriendlyName, 127);
    pInfo->achName[127] = 0;
    pInfo->pGraph = m_graph;
    if (m_graph) m_graph->AddRef();
    return S_OK;
}
HRESULT CamFilter::JoinFilterGraph(IFilterGraph *pGraph, LPCWSTR pName) {
    if (m_graph) { m_graph->Release(); m_graph = nullptr; }
    m_graph = pGraph;
    if (m_graph) m_graph->AddRef();
    (void)pName;
    return S_OK;
}
HRESULT CamFilter::QueryVendorInfo(LPWSTR *pVendorInfo) {
    if (pVendorInfo) *pVendorInfo = nullptr;
    return E_NOTIMPL;
}

void CamFilter::SetOutputFormat(int idx) {
    if (idx >= 0 && idx < kFormatCount) m_formatIdx = idx;
}

void CamFilter::OnPinConnected() {
    m_connected = true;
    OpenShared();
    if (m_state.load() == State_Running) StartWorker();
}

void CamFilter::OnPinDisconnected() {
    StopWorker();
    m_connected = false;
}

void CamFilter::OpenShared() {
    std::lock_guard<std::mutex> lk(m_mapMutex);
    if (m_view) return;
    m_map = OpenFileMappingW(FILE_MAP_READ, FALSE, USBCAM_SHARED_NAME);
    if (!m_map) return;
    m_view = (uint8_t *)MapViewOfFile(m_map, FILE_MAP_READ, 0, 0, (SIZE_T)usbcam_map_size());
    if (!m_view) { CloseHandle(m_map); m_map = nullptr; return; }
    m_hdr = (USBCamSharedHeader *)m_view;
}

void CamFilter::CloseShared() {
    std::lock_guard<std::mutex> lk(m_mapMutex);
    if (m_view) { UnmapViewOfFile(m_view); m_view = nullptr; }
    if (m_map) { CloseHandle(m_map); m_map = nullptr; }
    m_hdr = nullptr;
}

// Draw once per outage. DirectShow advertises top-down RGB32 only.
static void DrawOffline(std::vector<uint8_t> &pixels, int w, int h) {
    memset(pixels.data(), 0, pixels.size());
    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = w;
    info.bmiHeader.biHeight = -h;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return;
    void *bits = nullptr;
    HBITMAP image = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (image) {
        auto old = SelectObject(dc, image);
        RECT rect = {0, 0, w, h};
        FillRect(dc, &rect, (HBRUSH)GetStockObject(BLACK_BRUSH));
        HFONT font = CreateFontW(-(w < h ? w : h)/20, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, 0, L"Segoe UI");
        auto prev = SelectObject(dc, font);
        SetTextColor(dc, RGB(210, 216, 225));
        SetBkMode(dc, TRANSPARENT);
        DrawTextW(dc, L"USBCam   |   Reconnecting...", -1, &rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        GdiFlush();
        memcpy(pixels.data(), bits, pixels.size());
        SelectObject(dc, prev);
        DeleteObject(font);
        SelectObject(dc, old);
        DeleteObject(image);
    }
    DeleteDC(dc);
}

void CamFilter::Render(int tw, int th, const GUID &subtype, uint8_t *out, const std::vector<uint8_t> &src, int sw, int sh) {
    int bpp = (subtype == MEDIASUBTYPE_RGB32) ? 4 : (subtype == MEDIASUBTYPE_YUY2) ? 2 : 3;
    size_t total = (size_t)tw * th * bpp;

    float scale = (float)tw / sw;
    if ((float)th / sh < scale) scale = (float)th / sh;
    int dw = (int)(sw * scale + 0.5f);
    int dh = (int)(sh * scale + 0.5f);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    if (dw > tw) dw = tw;
    if (dh > th) dh = th;
    if (dw != tw || dh != th) memset(out, 0, total);
    int x0 = (tw - dw) / 2;
    int y0 = (th - dh) / 2;

    if (subtype == MEDIASUBTYPE_RGB24) {
        for (int y = 0; y < dh; y++) {
            float sy = ((y + 0.5f) * sh / dh) - 0.5f;
            uint8_t *row = out + ((size_t)(y + y0) * tw + x0) * 3;
            for (int x = 0; x < dw; x++) {
                float sx = ((x + 0.5f) * sw / dw) - 0.5f;
                InterpRGB(src.data(), sw, sh, sx, sy, row + x * 3);
            }
        }
    } else if (subtype == MEDIASUBTYPE_RGB32) {
        if (dw == sw && dh == sh) {
            for (int y = 0; y < dh; y++) {
                uint8_t *row = out + ((size_t)(y + y0) * tw + x0) * 4;
                const uint8_t *srow = src.data() + (size_t)y * sw * 3;
                uint32_t *drow = (uint32_t *)row;
                for (int x = 0; x < dw; x++) {
                    drow[x] = ((uint32_t)srow[x * 3 + 2]) | ((uint32_t)srow[x * 3 + 1] << 8) |
                              ((uint32_t)srow[x * 3 + 0] << 16) | 0xFF000000u;
                }
            }
        } else {
            if (m_mapSw != sw || m_mapDw != dw) {
                m_mapX0.resize((size_t)dw);
                m_mapX1.resize((size_t)dw);
                m_mapWx.resize((size_t)dw);
                for (int x = 0; x < dw; x++) {
                    // 8-bit fixed point: 0..(sw-1)*256
                    long long sx = ((long long)(2 * x + 1) * sw * 256LL) / (2LL * dw) - 128LL;
                    long long maxSx = (long long)(sw - 1) << 8;
                    if (sx < 0) sx = 0;
                    if (sx > maxSx) sx = maxSx;
                    int ix = (int)(sx >> 8);
                    m_mapX0[x] = ix;
                    m_mapX1[x] = (ix + 1 < sw) ? ix + 1 : ix;
                    m_mapWx[x] = (int)(sx & 255);
                }
                m_mapSw = sw;
                m_mapDw = dw;
            }
            const int *mapX0 = m_mapX0.data();
            const int *mapX1 = m_mapX1.data();
            const int *mapWx = m_mapWx.data();
            const uint8_t *srcData = src.data();
            for (int y = 0; y < dh; y++) {
                long long sy = ((long long)(2 * y + 1) * sh * 256LL) / (2LL * dh) - 128LL;
                long long maxSy = (long long)(sh - 1) << 8;
                if (sy < 0) sy = 0;
                if (sy > maxSy) sy = maxSy;
                int iy = (int)(sy >> 8);
                int fy = (int)(sy & 255);
                int iwy = 256 - fy;
                int iy1 = (iy + 1 < sh) ? iy + 1 : iy;
                const uint8_t *r0 = srcData + (size_t)iy * sw * 3;
                const uint8_t *r1 = srcData + (size_t)iy1 * sw * 3;
                uint8_t *row = out + ((size_t)(y + y0) * tw + x0) * 4;
                for (int x = 0; x < dw; x++) {
                    int xa = mapX0[x], xb = mapX1[x];
                    int wx = mapWx[x], iwx = 256 - wx;
                    const uint8_t *p00 = r0 + xa * 3;
                    const uint8_t *p10 = r0 + xb * 3;
                    const uint8_t *p01 = r1 + xa * 3;
                    const uint8_t *p11 = r1 + xb * 3;
                    int tr = p00[0] * iwx + p10[0] * wx;
                    int tg = p00[1] * iwx + p10[1] * wx;
                    int tb = p00[2] * iwx + p10[2] * wx;
                    int br = p01[0] * iwx + p11[0] * wx;
                    int bg = p01[1] * iwx + p11[1] * wx;
                    int bb = p01[2] * iwx + p11[2] * wx;
                    uint8_t *px = row + x * 4;
                    int r = (tr * iwy + br * fy + 128) >> 16;
                    int g = (tg * iwy + bg * fy + 128) >> 16;
                    int b = (tb * iwy + bb * fy + 128) >> 16;
                    px[0] = (uint8_t)b;
                    px[1] = (uint8_t)g;
                    px[2] = (uint8_t)r;
                    px[3] = 255;
                }
            }
        }
    } else {
        // YUY2
        for (int y = 0; y < dh; y++) {
            float sy = ((y + 0.5f) * sh / dh) - 0.5f;
            uint8_t *row = out + ((size_t)(y + y0) * tw + x0) * 2;
            for (int x = 0; x < dw; x += 2) {
                uint8_t rgb[2][3];
                float sx0 = ((x + 0.5f) * sw / dw) - 0.5f;
                InterpRGB(src.data(), sw, sh, sx0, sy, rgb[0]);
                if (x + 1 < dw) {
                    float sx1 = ((x + 1.5f) * sw / dw) - 0.5f;
                    InterpRGB(src.data(), sw, sh, sx1, sy, rgb[1]);
                } else {
                    memcpy(rgb[1], rgb[0], 3);
                }
                int r = (rgb[0][0] + rgb[1][0]) / 2;
                int g = (rgb[0][1] + rgb[1][1]) / 2;
                int b = (rgb[0][2] + rgb[1][2]) / 2;
                int y0v = (77 * r + 150 * g + 29 * b) >> 8;
                int u = ((-43 * r - 85 * g + 128 * b) >> 8) + 128;
                int v = ((128 * r - 107 * g - 21 * b) >> 8) + 128;
                int y1v = (77 * rgb[1][0] + 150 * rgb[1][1] + 29 * rgb[1][2]) >> 8;
                if (y0v < 16) y0v = 16; if (y0v > 235) y0v = 235;
                if (y1v < 16) y1v = 16; if (y1v > 235) y1v = 235;
                if (u < 16) u = 16; if (u > 240) u = 240;
                if (v < 16) v = 16; if (v > 240) v = 240;
                row[x * 2 + 0] = (uint8_t)y0v;
                row[x * 2 + 1] = (uint8_t)u;
                row[x * 2 + 2] = (uint8_t)y1v;
                row[x * 2 + 3] = (uint8_t)v;
            }
        }
    }
}

void CamFilter::StartWorker() {
    if (m_thread.joinable()) return;
    m_stop = false;
    m_thread = std::thread(&CamFilter::Worker, this);
}

void CamFilter::StopWorker() {
    m_stop = true;
    if (m_thread.joinable()) m_thread.join();
}

void CamFilter::Worker() {
    struct TimerResolution {
        TimerResolution() { timeBeginPeriod(1); }
        ~TimerResolution() { timeEndPeriod(1); }
    } timerResolution;
    IMemAllocator *alloc = m_pin ? m_pin->Allocator() : nullptr;
    IMemInputPin *memIn = m_pin ? m_pin->MemInput() : nullptr;
    if (!alloc || !memIn) return;
    AM_MEDIA_TYPE *pmtCopy = (AM_MEDIA_TYPE *)CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE));
    memset(pmtCopy, 0, sizeof(AM_MEDIA_TYPE));
    const AM_MEDIA_TYPE &mt = m_pin->MediaType();
    CopyMediaType(*pmtCopy, mt);
    int idx = FindFormatIndex(pmtCopy);
    FreeMediaType(*pmtCopy);
    CoTaskMemFree(pmtCopy);
    if (idx < 0) idx = m_formatIdx;
    int tw = kFormats[idx].width, th = kFormats[idx].height;
    const GUID subtype = *kFormats[idx].subtype;
    int frameBytes = FrameBytes(tw, th, subtype);
    FrameReader reader;
    std::vector<uint8_t> rendered(frameBytes);
    REFERENCE_TIME rt = 0;
    auto next = std::chrono::steady_clock::now();
    const auto framePeriod = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(1.0 / kFps));

    while (!m_stop) {
        FILTER_STATE state = m_state.load();
        if (state == State_Paused) { Sleep(5); next = std::chrono::steady_clock::now(); continue; }
        if (state != State_Running) { Sleep(5); continue; }

        IMediaSample *sample = nullptr;
        HRESULT hr = alloc->GetBuffer(&sample, nullptr, nullptr, 0);
        if (FAILED(hr) || !sample) { Sleep(5); continue; }
        BYTE *dst = nullptr;
        if (SUCCEEDED(sample->GetPointer(&dst)) && dst) {
            LONG cap = sample->GetSize();
            LONG n = cap < frameBytes ? cap : frameBytes;
            if (n == frameBytes) {
                if (!m_view) OpenShared();
                FrameState state = reader.poll(m_hdr, GetTickCount64());
                if (state == FrameState::Repeat) {
                    // Give a slightly late producer a short grace period before repeating the cached frame.
                    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5);
                    while (!m_stop && std::chrono::steady_clock::now() < deadline) {
                        Sleep(1);
                        state = reader.poll(m_hdr, GetTickCount64());
                        if (state != FrameState::Repeat) break;
                    }
                }
                switch (state) {
                    case FrameState::Fresh:
                        Render(tw, th, subtype, rendered.data(), reader.rgb, reader.width, reader.height);
                        break;
                    case FrameState::Offline:
                        DrawOffline(rendered, tw, th);
                        break;
                    case FrameState::Repeat:
                        break;
                }
                memcpy(dst, rendered.data(), rendered.size());
            } else {
                sample->Release();
                break;
            }
            sample->SetActualDataLength(n);
            REFERENCE_TIME rtEnd = rt + kFrameDur;
            sample->SetTime(&rt, &rtEnd);
            sample->SetSyncPoint(TRUE);
            sample->SetDiscontinuity(FALSE);
            memIn->Receive(sample);
            rt += kFrameDur;
        }
        sample->Release();

        next += framePeriod;
        auto now = std::chrono::steady_clock::now();
        if (next > now) std::this_thread::sleep_until(next);
        else if (now - next > std::chrono::milliseconds(200)) next = now;
    }
}

// ---- COM plumbing ----

class CamFactory : public IClassFactory {
public:
    CamFactory() : m_ref(1) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) { *ppv = static_cast<IClassFactory *>(this); AddRef(); return S_OK; }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&m_ref); if (!r) delete this; return (ULONG)r; }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown *pUnkOuter, REFIID riid, void **ppv) override {
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;
        CamFilter *f = new CamFilter();
        if (!f) return E_OUTOFMEMORY;
        HRESULT hr = f->QueryInterface(riid, ppv);
        f->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
        if (lock) InterlockedIncrement(&g_cDllRefs);
        else InterlockedDecrement(&g_cDllRefs);
        return S_OK;
    }
private:
    volatile LONG m_ref;
};

static HRESULT SetRegString(HKEY root, const wchar_t *subkey, const wchar_t *name, const wchar_t *val) {
    HKEY k = nullptr;
    LONG r = RegCreateKeyExW(root, subkey, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr);
    if (r != ERROR_SUCCESS) return HRESULT_FROM_WIN32(r);
    r = RegSetValueExW(k, name, 0, REG_SZ, (const BYTE *)val, (DWORD)((wcslen(val) + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
    return (r == ERROR_SUCCESS) ? S_OK : HRESULT_FROM_WIN32(r);
}

static void DeleteRegTree(HKEY root, const wchar_t *subkey) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(root, subkey, 0, KEY_READ | KEY_WRITE, &k) != ERROR_SUCCESS) return;
    wchar_t name[512];
    DWORD idx = 0, len;
    while (true) {
        len = 512;
        if (RegEnumKeyExW(k, idx, name, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        std::wstring child = std::wstring(subkey) + L"\\" + name;
        RegCloseKey(k);
        DeleteRegTree(root, child.c_str());
        if (RegOpenKeyExW(root, subkey, 0, KEY_READ | KEY_WRITE, &k) != ERROR_SUCCESS) return;
        idx = 0;
    }
    RegCloseKey(k);
    RegDeleteKeyW(root, subkey);
}

extern "C" BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hinst = hinst;
        DisableThreadLibraryCalls(hinst);
    }
    return TRUE;
}

extern "C" __declspec(dllexport) HRESULT STDAPICALLTYPE DllGetClassObject(REFCLSID rclsid, REFIID riid, void **ppv) {
    if (!IsEqualCLSID(rclsid, kFilterClsid)) return CLASS_E_CLASSNOTAVAILABLE;
    CamFactory *f = new CamFactory();
    if (!f) return E_OUTOFMEMORY;
    HRESULT hr = f->QueryInterface(riid, ppv);
    f->Release();
    return hr;
}

extern "C" __declspec(dllexport) HRESULT STDAPICALLTYPE DllCanUnloadNow() {
    return (g_cDllRefs == 0) ? S_OK : S_FALSE;
}

extern "C" __declspec(dllexport) HRESULT STDAPICALLTYPE DllRegisterServer() {
    wchar_t dllPath[MAX_PATH];
    DWORD n = GetModuleFileNameW(g_hinst, dllPath, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return E_FAIL;

    HKEY root = HKEY_CURRENT_USER;
    wchar_t clsidKey[256], inprocKey[256], catKey[512];
    swprintf(clsidKey, 256, L"Software\\Classes\\CLSID\\%ls", kFilterClsidStr);
    swprintf(inprocKey, 256, L"Software\\Classes\\CLSID\\%ls\\InprocServer32", kFilterClsidStr);
    swprintf(catKey, 512, L"Software\\Classes\\CLSID\\{860BB310-5D01-11d0-BD3B-00A0C911CE86}\\Instance\\%ls", kFilterClsidStr);

    HRESULT hr = SetRegString(root, clsidKey, nullptr, kFriendlyName);
    if (FAILED(hr)) return hr;
    hr = SetRegString(root, inprocKey, nullptr, dllPath);
    if (FAILED(hr)) return hr;
    hr = SetRegString(root, inprocKey, L"ThreadingModel", L"Both");
    if (FAILED(hr)) return hr;
    hr = SetRegString(root, catKey, nullptr, kFriendlyName);
    if (FAILED(hr)) return hr;
    hr = SetRegString(root, catKey, L"FriendlyName", kFriendlyName);
    if (FAILED(hr)) return hr;
    hr = SetRegString(root, catKey, L"CLSID", kFilterClsidStr);
    return hr;
}

extern "C" __declspec(dllexport) HRESULT STDAPICALLTYPE DllUnregisterServer() {
    wchar_t clsidKey[256], catKey[512];
    swprintf(clsidKey, 256, L"Software\\Classes\\CLSID\\%ls", kFilterClsidStr);
    swprintf(catKey, 512, L"Software\\Classes\\CLSID\\{860BB310-5D01-11d0-BD3B-00A0C911CE86}\\Instance\\%ls", kFilterClsidStr);
    DeleteRegTree(HKEY_CURRENT_USER, catKey);
    DeleteRegTree(HKEY_CURRENT_USER, clsidKey);
    return S_OK;
}
