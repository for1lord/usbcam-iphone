#import <UIKit/UIKit.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreImage/CoreImage.h>
#import <CoreGraphics/CoreGraphics.h>
#import <QuartzCore/QuartzCore.h>
#import <VideoToolbox/VideoToolbox.h>
#import <sys/socket.h>
#import <netinet/in.h>
#import <netinet/tcp.h>
#import <arpa/inet.h>
#import <unistd.h>
#import <stdatomic.h>
#import <stdio.h>
#import <math.h>
#import <string.h>
#import <stdlib.h>

static const int kPort = 7777;

// Live parameters shared between UI, HTTP control and capture queue.
static _Atomic double gJpegQuality = 0.5;   // 0.1 .. 1.0
static _Atomic int gTargetFPS = 30;         // 1 .. 240, limited by current format
static _Atomic int gMaxFPS = 30;            // max fps supported by active format
static _Atomic int gCaptureRate = 0;        // fps currently configured on the capture device
static _Atomic int gActualFPS = 0;
static _Atomic int gOutW = 0, gOutH = 0;
static _Atomic double gZoom = 1.0;
static _Atomic int gCameraPos = 1;          // 1 = back, 2 = front
static _Atomic int gManualExposure = 0;
static _Atomic double gISO = 100.0;
static _Atomic double gShutterMs = 10.0;
static _Atomic double gISOMin = 24.0, gISOMax = 3200.0;
static _Atomic double gShutterMinMs = 0.1, gShutterMaxMs = 100.0;
static _Atomic double gZoomMax = 5.0;
static _Atomic int gKbps = 0;
static _Atomic int gH264Kbps = 8000;        // 500 .. 30000 kbps, independent from JPEG quality
static _Atomic int gForceKeyframe = 0;
static const double kPreviewFPS = 10.0;
static const CGFloat kPreviewMaxW = 640.0, kPreviewMaxH = 360.0;
static _Atomic int gResIndex = 0; // 0 Auto, 1..4 360p..1080p, 5 4K
static _Atomic int gAutoRotation = 0;   // orientation-derived raw buffer rotation, 0..3 = 0/90/180/270
static _Atomic int gRotationOffset = 0; // user rotation offset relative to upright, 0..3 = 0/90/180/270
static const char *kResNames[] = {"Auto", "360p", "480p", "720p", "1080p", "4K"};

static void resolutionBox(int idx, CGFloat *w, CGFloat *h) {
    switch (idx) {
        case 1: *w = 640; *h = 360; break;
        case 2: *w = 640; *h = 480; break;
        case 3: *w = 1280; *h = 720; break;
        case 4: *w = 1920; *h = 1080; break;
        case 5: *w = 3840; *h = 2160; break;
        default: *w = 1280; *h = 720; break;
    }
}

static double clampd(double v, double lo, double hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

// Legacy mapping: used when no explicit H.264 bitrate was saved yet.
// Keeps the pre-1.3 effective bitrate (1..30 Mbps) instead of dropping to 8 Mbps.
static int H264BitrateForQuality(double q) {
    if (q < 0.1) q = 0.1;
    if (q > 1.0) q = 1.0;
    return (int)(1000000.0 + (q - 0.1) / 0.9 * 29000000.0);
}

static const char *kControlHTML =
"<!doctype html><html><head><meta charset='utf-8'><title>USBCam</title>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<style>body{background:#111;color:#eee;font-family:sans-serif;margin:0;padding:12px;text-align:center}"
"img{max-width:100%;border:1px solid #333;background:#000}"
".row{display:flex;align-items:center;gap:8px;margin:6px auto;max-width:760px}"
".row label{width:130px;text-align:right;white-space:nowrap}"
".row input[type=range]{flex:1}"
"button,select{padding:6px 12px;border-radius:6px;border:0;background:#2a6df4;color:#fff;cursor:pointer}"
"select{background:#222;color:#eee}</style></head><body>"
"<img id='s' src='/preview'>"
"<div class='row'><label>Quality <span id='qv'></span></label><input id='q' type='range' min='10' max='100'></div>"
"<div class='row'><label>Bitrate <span id='brv'></span></label><input id='bitrate' type='range' min='500' max='30000' step='100'></div>"
"<div class='row'><label>FPS <span id='fpsv'></span></label><input id='fps' type='range' min='1' max='240'></div>"
"<div class='row'><label>Zoom <span id='zv'></span></label><input id='zoom' type='range' min='1' max='5' step='0.1'></div>"
"<div class='row'><label>Resolution</label><select id='res'></select></div>"
"<div class='row'><label>Rotation</label><select id='rot'><option value='0'>0°</option><option value='90'>90°</option><option value='180'>180°</option><option value='270'>270°</option></select></div>"
"<div class='row'><label>ISO <span id='isov'></span></label><input id='iso' type='range' step='1'></div>"
"<div class='row'><label>Shutter ms <span id='msv'></span></label><input id='ms' type='range' step='0.1'></div>"
"<div class='row'><button id='cam'>Camera</button><button id='focus'>Autofocus</button>"
"<label style='width:auto'><input id='manual' type='checkbox'> Manual exposure</label>"
"<span id='kbps'></span></div>"
"<script>"
"function $(id){return document.getElementById(id)}var P={},timers={};"
"var RES=['Auto','360p','480p','720p','1080p','4K'];"
"RES.forEach(function(n,i){var o=document.createElement('option');o.value=i;o.textContent=n;$('res').appendChild(o)});"
"function fpsText(p){return p.fps+(p.fpsActual?' ('+p.fpsActual+' real)':'')+' fps'}"
"function refresh(){return fetch('/params').then(function(r){return r.json()}).then(function(p){P=p;"
"$('q').value=p.q;$('qv').textContent=p.q+'%';"
"$('bitrate').value=p.bitrate;$('brv').textContent=p.bitrate+' kbps';"
"$('fps').max=p.maxFps;$('fps').value=p.fps;$('fpsv').textContent=fpsText(p);"
"$('zoom').max=p.maxZoom;$('zoom').value=p.zoom;$('zv').textContent=Number(p.zoom).toFixed(1)+'x';"
"$('res').value=p.res||0;$('rot').value=p.rot||0;"
"$('iso').min=p.isoMin;$('iso').max=p.isoMax;$('iso').value=p.iso;$('isov').textContent=Math.round(p.iso);"
"var m=Math.min(p.msMax,500);$('ms').min=Number(p.msMin).toFixed(2);$('ms').max=m;$('ms').value=Math.min(p.ms,m);"
"$('msv').textContent=Number(p.ms).toFixed(1);"
"$('manual').checked=!!p.manual;$('cam').textContent='Camera: '+(p.cam==2?'front':'back');"
"$('kbps').textContent=p.kbps+' kbps'+(p.outW?' | '+p.outW+'x'+p.outH:'');"
"$('iso').disabled=$('ms').disabled=!p.manual;});}"
"function sendSet(q){return fetch('/set?'+q).then(refresh)}"
"function debounced(k,v){clearTimeout(timers[k]);timers[k]=setTimeout(function(){timers[k]=null;sendSet(k+'='+v)},150)}"
"function flush(k,v){if(timers[k]){clearTimeout(timers[k]);timers[k]=null}sendSet(k+'='+v)}"
"$('q').oninput=function(){$('qv').textContent=this.value+'%';debounced('q',this.value)};"
"$('q').onchange=function(){flush('q',this.value)};"
"$('bitrate').oninput=function(){$('brv').textContent=this.value+' kbps';debounced('bitrate',this.value)};"
"$('bitrate').onchange=function(){flush('bitrate',this.value)};"
"$('fps').oninput=function(){$('fpsv').textContent=this.value+' fps';debounced('fps',this.value)};"
"$('fps').onchange=function(){flush('fps',this.value)};"
"$('zoom').oninput=function(){$('zv').textContent=Number(this.value).toFixed(1)+'x';debounced('zoom',this.value)};"
"$('zoom').onchange=function(){flush('zoom',this.value)};"
"$('iso').oninput=function(){$('isov').textContent=this.value;debounced('iso',this.value)};"
"$('iso').onchange=function(){flush('iso',this.value)};"
"$('ms').oninput=function(){$('msv').textContent=Number(this.value).toFixed(1);debounced('ms',this.value)};"
"$('ms').onchange=function(){flush('ms',this.value)};"
"$('manual').onchange=function(){sendSet('manual='+(this.checked?1:0))};"
"$('cam').onclick=function(){sendSet('cam='+(P.cam==2?'back':'front'))};"
"$('res').onchange=function(){sendSet('res='+this.value)};"
"$('rot').onchange=function(){sendSet('rot='+this.value)};"
"$('focus').onclick=function(){sendSet('focus=1')};"
"refresh();setInterval(function(){fetch('/params').then(function(r){return r.json()}).then(function(p){P.kbps=p.kbps;P.fpsActual=p.fpsActual;P.outW=p.outW;P.outH=p.outH;$('kbps').textContent=p.kbps+' kbps'+(p.outW?' | '+p.outW+'x'+p.outH:'');if(!timers.fps)$('fpsv').textContent=fpsText(p)})},1000);"
"</script></body></html>";

static int send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, 0);
        if (n <= 0) return -1;
        p += n; len -= (size_t)n;
    }
    return 0;
}

static void respond_raw(int c, const char *ctype, const char *status, const void *body, size_t len) {
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr), "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", status, ctype, len);
    send_all(c, hdr, (size_t)n);
    send_all(c, body, len);
}

static void respond_text(int c, const char *status, const char *body) {
    respond_raw(c, "text/plain", status, body, strlen(body));
}

static int query_get(const char *path, const char *key, char *out, size_t outsz) {
    const char *q = strchr(path, '?');
    if (!q) return 0;
    size_t klen = strlen(key);
    const char *p = q + 1;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t seglen = amp ? (size_t)(amp - p) : strlen(p);
        if (seglen > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            size_t vlen = seglen - klen - 1;
            if (vlen >= outsz) vlen = outsz - 1;
            memcpy(out, p + klen + 1, vlen);
            out[vlen] = 0;
            return 1;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return 0;
}

@class StreamClient;

@protocol StreamClientDelegate <NSObject>
- (void)clientDied:(StreamClient *)client;
@end

typedef NS_ENUM(NSInteger, StreamClientMode) {
    StreamClientModePreview = 0, // latest frame only, throttled preview
    StreamClientModeMjpeg = 1,   // latest frame only, full-rate fallback
    StreamClientModeH264 = 2     // ordered bounded queue, never drop P-frames
};

// Sends packets on its own GCD worker. Capture/encoder callbacks never block on a socket.
@interface StreamClient : NSObject
@property (nonatomic, assign, readonly) int fd;
@property (nonatomic, assign, readonly) StreamClientMode mode;
@property (nonatomic, weak) id<StreamClientDelegate> delegate;
- (instancetype)initWithFD:(int)fd mode:(StreamClientMode)mode delegate:(id<StreamClientDelegate>)delegate;
- (BOOL)isDead;
- (void)enqueue:(NSData *)packet;
@end

@implementation StreamClient {
    NSLock *_lock;
    NSMutableArray<NSData *> *_queue;
    BOOL _scheduled;
    BOOL _dead;
}

- (instancetype)initWithFD:(int)fd mode:(StreamClientMode)mode delegate:(id<StreamClientDelegate>)delegate {
    self = [super init];
    if (self) {
        _fd = fd;
        _mode = mode;
        _delegate = delegate;
        _lock = [[NSLock alloc] init];
        _queue = [NSMutableArray array];
    }
    return self;
}

- (BOOL)isDead {
    [_lock lock];
    BOOL dead = _dead;
    [_lock unlock];
    return dead;
}

- (void)enqueue:(NSData *)packet {
    BOOL schedule = NO;
    [_lock lock];
    if (!_dead) {
        if (_mode != StreamClientModeH264) {
            [_queue removeAllObjects];
            [_queue addObject:packet];
        } else if (_queue.count >= 12) {
            // More than ~0.2 s of H.264 backlog: drop the client so PC reconnects and resyncs on IDR.
            // Bounds worst-case latency; normal operation keeps only 1-3 packets queued.
            _dead = YES;
            [_queue removeAllObjects];
        } else {
            [_queue addObject:packet];
        }
    }
    if (!_scheduled) {
        _scheduled = YES;
        schedule = YES;
    }
    [_lock unlock];
    if (schedule) {
        __weak StreamClient *weakSelf = self;
        dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_HIGH, 0), ^{
            [weakSelf drain];
        });
    }
}

- (void)drain {
    for (;;) {
        NSData *pkt = nil;
        int closeFd = -1;
        [_lock lock];
        if (_dead) {
            [_queue removeAllObjects];
            _scheduled = NO;
            closeFd = _fd;
            _fd = -1;
            [_lock unlock];
            if (closeFd >= 0) {
                close(closeFd);
                id<StreamClientDelegate> d = self.delegate;
                if (d) [d clientDied:self];
            }
            return;
        }
        if (_queue.count == 0) {
            _scheduled = NO;
            [_lock unlock];
            return;
        }
        pkt = _queue[0];
        [_queue removeObjectAtIndex:0];
        int fd = _fd;
        [_lock unlock];
        if (send_all(fd, pkt.bytes, pkt.length) < 0) {
            [_lock lock];
            _dead = YES;
            [_queue removeAllObjects];
            [_lock unlock];
        }
    }
}

@end

@interface CamViewController : UIViewController <AVCaptureVideoDataOutputSampleBufferDelegate, StreamClientDelegate>
@property (nonatomic, strong) AVCaptureSession *session;
@property (nonatomic, strong) AVCaptureVideoPreviewLayer *preview;
@property (nonatomic, strong) UIButton *previewButton;
@property (nonatomic, strong) AVCaptureVideoDataOutput *output;
@property (nonatomic, strong) AVCaptureDeviceInput *videoInput;
@property (nonatomic, strong) AVCaptureDevice *videoDevice;
@property (nonatomic, strong) CIContext *ciContext;
@property (nonatomic, strong) dispatch_queue_t capQueue;
@property (nonatomic, strong) dispatch_queue_t sessionQueue;
@property (nonatomic, strong) NSLock *clientsLock;
@property (nonatomic, strong) NSMutableArray<StreamClient *> *h264Clients;
@property (nonatomic, strong) NSMutableArray<StreamClient *> *jpegClients;
@property (nonatomic, strong) NSMutableArray<StreamClient *> *previewClients;
@property (nonatomic, assign) double lastPreviewTime;
@property (nonatomic, assign) int listenFD;
@property (nonatomic, assign) double nextSendPts;
@property (nonatomic, assign) double lastPts;
@property (nonatomic, assign) int pacingFps;
@property (nonatomic, assign) VTCompressionSessionRef h264Session;
@property (nonatomic, assign) int h264W;
@property (nonatomic, assign) int h264H;
@property (nonatomic, assign) int h264Bitrate;
@property (nonatomic, strong) NSLock *statsLock;
@property (nonatomic, assign) double statsStart;
@property (nonatomic, assign) long long statsBytes;
@property (nonatomic, assign) int statsFrames;
@property (nonatomic, assign) CGColorSpaceRef colorSpace;
@property (nonatomic, strong) UILabel *statusLabel;
@property (nonatomic, strong) UIView *panel;
@property (nonatomic, strong) UISlider *qualitySlider;
@property (nonatomic, strong) UISlider *bitrateSlider;
@property (nonatomic, strong) UISlider *fpsSlider;
@property (nonatomic, strong) UISlider *zoomSlider;
@property (nonatomic, strong) UISlider *isoSlider;
@property (nonatomic, strong) UISlider *shutterSlider;
@property (nonatomic, strong) UIButton *resolutionButton;
@property (nonatomic, strong) UIButton *settingsButton;
@property (nonatomic, strong) UILabel *resolutionLabel;
@property (nonatomic, strong) UILabel *qualityLabel;
@property (nonatomic, strong) UILabel *bitrateLabel;
@property (nonatomic, strong) UILabel *fpsLabel;
@property (nonatomic, strong) UILabel *zoomLabel;
@property (nonatomic, strong) UILabel *isoLabel;
@property (nonatomic, strong) UILabel *shutterLabel;
@property (nonatomic, strong) UIButton *cameraButton;
@property (nonatomic, strong) UIButton *focusButton;
@property (nonatomic, strong) UIButton *rotateButton;
@property (nonatomic, strong) UISwitch *manualSwitch;
@end

@interface CamViewController ()
- (void)handleEncodedSampleBuffer:(CMSampleBufferRef)sb;
- (void)addStatsBytes:(long long)n;
- (void)addStatsFrame;
@end

@implementation CamViewController

- (void)loadSettings {
    NSUserDefaults *d = [NSUserDefaults standardUserDefaults];
    double q = [d objectForKey:@"q"] ? [d doubleForKey:@"q"] : 0.5;
    int bitrate = [d objectForKey:@"h264Bitrate"] ? [d integerForKey:@"h264Bitrate"] : (int)(lround(H264BitrateForQuality(q) / 100.0) * 100);
    int fps = [d objectForKey:@"fps"] ? [d integerForKey:@"fps"] : 30;
    double zoom = [d objectForKey:@"zoom"] ? [d doubleForKey:@"zoom"] : 1.0;
    int cam = [d objectForKey:@"cam"] ? [d integerForKey:@"cam"] : 1;
    int manual = [d objectForKey:@"manual"] ? [d integerForKey:@"manual"] : 0;
    double iso = [d objectForKey:@"iso"] ? [d doubleForKey:@"iso"] : 100.0;
    double ms = [d objectForKey:@"ms"] ? [d doubleForKey:@"ms"] : 10.0;
    int res = [d objectForKey:@"res"] ? [d integerForKey:@"res"] : 0;
    BOOL hasRotOffset = [d objectForKey:@"rotOffset"] != nil;
    BOOL hasNewRot = hasRotOffset || [d objectForKey:@"autoRot"] != nil;
    int autoRot = [d objectForKey:@"autoRot"] ? [d integerForKey:@"autoRot"] : ([d objectForKey:@"rot"] ? [d integerForKey:@"rot"] : 0);
    int rotOffset = hasRotOffset ? [d integerForKey:@"rotOffset"] : (hasNewRot ? 0 : 1);
    atomic_store(&gResIndex, (int)clampd(res, 0, 5));
    atomic_store(&gAutoRotation, ((autoRot % 4) + 4) % 4);
    atomic_store(&gRotationOffset, ((rotOffset % 4) + 4) % 4);
    atomic_store(&gJpegQuality, clampd(q, 0.1, 1.0));
    atomic_store(&gH264Kbps, (int)clampd(bitrate, 500, 30000));
    atomic_store(&gTargetFPS, (int)clampd(fps, 1, 240));
    atomic_store(&gZoom, zoom < 1.0 ? 1.0 : zoom);
    atomic_store(&gCameraPos, cam == 2 ? 2 : 1);
    atomic_store(&gManualExposure, manual ? 1 : 0);
    atomic_store(&gISO, iso < 1.0 ? 100.0 : iso);
    atomic_store(&gShutterMs, ms < 0.01 ? 10.0 : ms);
}

- (void)persistSettings {
    NSUserDefaults *d = [NSUserDefaults standardUserDefaults];
    [d setDouble:atomic_load(&gJpegQuality) forKey:@"q"];
    [d setInteger:atomic_load(&gH264Kbps) forKey:@"h264Bitrate"];
    [d setInteger:atomic_load(&gTargetFPS) forKey:@"fps"];
    [d setDouble:atomic_load(&gZoom) forKey:@"zoom"];
    [d setInteger:atomic_load(&gCameraPos) forKey:@"cam"];
    [d setInteger:atomic_load(&gManualExposure) forKey:@"manual"];
    [d setDouble:atomic_load(&gISO) forKey:@"iso"];
    [d setDouble:atomic_load(&gShutterMs) forKey:@"ms"];
    [d setInteger:atomic_load(&gResIndex) forKey:@"res"];
    [d setInteger:atomic_load(&gAutoRotation) forKey:@"autoRot"];
    [d setInteger:atomic_load(&gRotationOffset) forKey:@"rotOffset"];
}

- (UILabel *)makeLabel {
    UILabel *l = [[UILabel alloc] init];
    l.textColor = [UIColor whiteColor];
    l.font = [UIFont systemFontOfSize:13];
    return l;
}

- (UISlider *)makeSliderWithAction:(SEL)sel {
    UISlider *s = [[UISlider alloc] init];
    s.tintColor = [UIColor whiteColor];
    [s addTarget:self action:sel forControlEvents:UIControlEventValueChanged];
    return s;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = [UIColor blackColor];
    [self loadSettings];
    [[UIDevice currentDevice] beginGeneratingDeviceOrientationNotifications];
    [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(deviceOrientationChanged:) name:UIDeviceOrientationDidChangeNotification object:nil];
    [self updateDeviceOrientation];

    self.clientsLock = [[NSLock alloc] init];
    self.h264Clients = [NSMutableArray array];
    self.jpegClients = [NSMutableArray array];
    self.previewClients = [NSMutableArray array];
    self.lastPreviewTime = 0;
    self.statsLock = [[NSLock alloc] init];
    self.colorSpace = CGColorSpaceCreateDeviceRGB();
    self.listenFD = -1;
    self.capQueue = dispatch_queue_create("usbcam.capture", DISPATCH_QUEUE_SERIAL);
    self.sessionQueue = dispatch_queue_create("usbcam.session", DISPATCH_QUEUE_SERIAL);
    self.ciContext = [CIContext contextWithOptions:nil];

    self.session = [[AVCaptureSession alloc] init];
    self.session.sessionPreset = AVCaptureSessionPreset640x480;

    self.statusLabel = [[UILabel alloc] initWithFrame:CGRectMake(12, 60, self.view.bounds.size.width - 24, 40)];
    self.statusLabel.numberOfLines = 0;
    self.statusLabel.textColor = [UIColor whiteColor];
    self.statusLabel.font = [UIFont systemFontOfSize:13];
    self.statusLabel.text = @"Starting camera...";
    [self.view addSubview:self.statusLabel];

    self.previewButton = [UIButton buttonWithType:UIButtonTypeSystem];
    [self.previewButton setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    self.previewButton.backgroundColor = [UIColor colorWithWhite:0.25 alpha:1.0];
    self.previewButton.layer.cornerRadius = 8;
    [self.previewButton setTitle:@"Preview" forState:UIControlStateNormal];
    [self.previewButton addTarget:self action:@selector(togglePreview) forControlEvents:UIControlEventTouchUpInside];
    [self.view addSubview:self.previewButton];

    self.panel = [[UIView alloc] init];
    self.panel.backgroundColor = [UIColor colorWithWhite:0.07 alpha:1.0];
    self.panel.hidden = YES;
    [self.view addSubview:self.panel];

    self.qualityLabel = [self makeLabel];
    self.bitrateLabel = [self makeLabel];
    self.fpsLabel = [self makeLabel];
    self.zoomLabel = [self makeLabel];
    self.resolutionLabel = [self makeLabel];
    self.resolutionLabel.text = @"Resolution";
    self.isoLabel = [self makeLabel];
    self.shutterLabel = [self makeLabel];
    self.qualitySlider = [self makeSliderWithAction:@selector(qualityChanged:)];
    self.bitrateSlider = [self makeSliderWithAction:@selector(bitrateChanged:)];
    self.fpsSlider = [self makeSliderWithAction:@selector(fpsChanged:)];
    self.zoomSlider = [self makeSliderWithAction:@selector(zoomChanged:)];
    self.isoSlider = [self makeSliderWithAction:@selector(isoChanged:)];
    self.shutterSlider = [self makeSliderWithAction:@selector(shutterChanged:)];

    self.resolutionButton = [UIButton buttonWithType:UIButtonTypeSystem];
    [self.resolutionButton setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    self.resolutionButton.backgroundColor = [UIColor colorWithWhite:0.25 alpha:1.0];
    self.resolutionButton.layer.cornerRadius = 8;
    self.resolutionButton.showsMenuAsPrimaryAction = YES;

    self.qualitySlider.minimumValue = 10; self.qualitySlider.maximumValue = 100; self.qualitySlider.value = (float)(atomic_load(&gJpegQuality) * 100.0);
    self.bitrateSlider.minimumValue = 500; self.bitrateSlider.maximumValue = 30000; self.bitrateSlider.value = (float)atomic_load(&gH264Kbps);
    self.fpsSlider.minimumValue = 1; self.fpsSlider.maximumValue = 240; self.fpsSlider.value = (float)atomic_load(&gTargetFPS);
    self.zoomSlider.minimumValue = 1; self.zoomSlider.maximumValue = 5; self.zoomSlider.value = (float)atomic_load(&gZoom);
    self.isoSlider.minimumValue = 24; self.isoSlider.maximumValue = 3200; self.isoSlider.value = (float)atomic_load(&gISO);
    self.shutterSlider.minimumValue = 0.1; self.shutterSlider.maximumValue = 500; self.shutterSlider.value = (float)atomic_load(&gShutterMs);

    self.cameraButton = [UIButton buttonWithType:UIButtonTypeSystem];
    [self.cameraButton setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    self.cameraButton.backgroundColor = [UIColor colorWithWhite:0.25 alpha:1.0];
    self.cameraButton.layer.cornerRadius = 8;
    [self.cameraButton addTarget:self action:@selector(cameraTapped) forControlEvents:UIControlEventTouchUpInside];

    self.focusButton = [UIButton buttonWithType:UIButtonTypeSystem];
    [self.focusButton setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    self.focusButton.backgroundColor = [UIColor colorWithWhite:0.25 alpha:1.0];
    self.focusButton.layer.cornerRadius = 8;
    [self.focusButton setTitle:@"Autofocus" forState:UIControlStateNormal];
    [self.focusButton addTarget:self action:@selector(focusTapped) forControlEvents:UIControlEventTouchUpInside];

    self.rotateButton = [UIButton buttonWithType:UIButtonTypeSystem];
    [self.rotateButton setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    self.rotateButton.backgroundColor = [UIColor colorWithWhite:0.25 alpha:1.0];
    self.rotateButton.layer.cornerRadius = 8;
    [self.rotateButton setTitle:@"Rotate: 0°" forState:UIControlStateNormal];
    [self.rotateButton addTarget:self action:@selector(rotateTapped) forControlEvents:UIControlEventTouchUpInside];

    self.manualSwitch = [[UISwitch alloc] init];
    self.manualSwitch.on = atomic_load(&gManualExposure) != 0;
    [self.manualSwitch addTarget:self action:@selector(manualChanged:) forControlEvents:UIControlEventValueChanged];

    for (UIView *v in @[self.qualityLabel, self.qualitySlider, self.bitrateLabel, self.bitrateSlider, self.fpsLabel, self.fpsSlider, self.zoomLabel, self.zoomSlider, self.resolutionLabel, self.resolutionButton, self.isoLabel, self.isoSlider, self.shutterLabel, self.shutterSlider, self.cameraButton, self.focusButton, self.rotateButton, self.manualSwitch]) {
        [self.panel addSubview:v];
    }

    self.settingsButton = [UIButton buttonWithType:UIButtonTypeSystem];
    [self.settingsButton setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    self.settingsButton.backgroundColor = [UIColor colorWithWhite:0.25 alpha:1.0];
    self.settingsButton.layer.cornerRadius = 8;
    [self.settingsButton setTitle:@"Settings" forState:UIControlStateNormal];
    [self.settingsButton addTarget:self action:@selector(settingsTapped) forControlEvents:UIControlEventTouchUpInside];
    [self.view addSubview:self.settingsButton];

    [self updateLabels];
    [NSTimer scheduledTimerWithTimeInterval:1.0 target:self selector:@selector(tickUI) userInfo:nil repeats:YES];
    [self requestAndStart];
}

- (void)tickUI {
    dispatch_async(dispatch_get_main_queue(), ^{
        [self updateLabels];
    });
}

- (void)updateDeviceOrientation {
    UIDeviceOrientation o = [UIDevice currentDevice].orientation;
    int rot = -1;
    if (o == UIDeviceOrientationLandscapeLeft) rot = 0;
    else if (o == UIDeviceOrientationPortrait) rot = 1;
    else if (o == UIDeviceOrientationLandscapeRight) rot = 2;
    else if (o == UIDeviceOrientationPortraitUpsideDown) rot = 3;
    if (rot >= 0 && rot != atomic_load(&gAutoRotation)) {
        atomic_store(&gAutoRotation, rot);
        [self persistSettings];
    }
}

- (void)deviceOrientationChanged:(NSNotification *)note {
    [self updateDeviceOrientation];
}

- (void)togglePreview {
    if (self.preview) {
        [self.preview removeFromSuperlayer];
        self.preview.session = nil;
        self.preview = nil;
    } else {
        self.preview = [AVCaptureVideoPreviewLayer layerWithSession:self.session];
        self.preview.videoGravity = AVLayerVideoGravityResizeAspectFill;
        self.preview.frame = self.view.bounds;
        [self.view.layer insertSublayer:self.preview atIndex:0];
    }
    [self.previewButton setTitle:(self.preview ? @"Hide" : @"Preview") forState:UIControlStateNormal];
}

- (void)settingsTapped {
    self.panel.hidden = !self.panel.hidden;
    self.statusLabel.hidden = !self.panel.hidden;
    [self.settingsButton setTitle:(self.panel.hidden ? @"Settings" : @"Done") forState:UIControlStateNormal];
}

- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    CGFloat w = self.view.bounds.size.width;
    self.preview.frame = self.view.bounds;
    self.statusLabel.frame = CGRectMake(12, 60, w - 132, 40);
    self.settingsButton.frame = CGRectMake(w - 112, 56, 100, 36);
    self.previewButton.frame = CGRectOffset(self.settingsButton.frame, 0, 44);

    self.panel.frame = self.view.bounds;
    const CGFloat rowH = 40;
    const CGFloat top = 112;
    const CGFloat labelW = 118;
    NSArray *labels = @[self.qualityLabel, self.bitrateLabel, self.fpsLabel, self.zoomLabel, self.resolutionLabel, self.isoLabel, self.shutterLabel];
    NSArray *sliders = @[self.qualitySlider, self.bitrateSlider, self.fpsSlider, self.zoomSlider, self.resolutionButton, self.isoSlider, self.shutterSlider];
    for (NSUInteger i = 0; i < labels.count; i++) {
        UILabel *l = labels[i];
        UIView *s = sliders[i];
        l.frame = CGRectMake(10, top + i * rowH + 7, labelW, 24);
        s.frame = CGRectMake(labelW + 18, top + i * rowH, w - labelW - 30, 34);
    }
    CGFloat by = top + 7 * rowH + 10;
    self.cameraButton.frame = CGRectMake(12, by, 118, 36);
    self.focusButton.frame = CGRectMake(136, by, 100, 36);
    self.manualSwitch.frame = CGRectMake(w - 64, by + 2, 51, 31);
    self.rotateButton.frame = CGRectMake(12, by + 44, 140, 36);
}

- (void)updateLabels {
    self.qualityLabel.text = [NSString stringWithFormat:@"Quality %d%%", (int)lroundf(self.qualitySlider.value)];
    self.bitrateLabel.text = [NSString stringWithFormat:@"Bitrate %d kbps", (int)lroundf(self.bitrateSlider.value / 100.0f) * 100];
    int actual = atomic_load(&gActualFPS);
    self.fpsLabel.text = actual > 0 ? [NSString stringWithFormat:@"FPS %d (%d real)", (int)lroundf(self.fpsSlider.value), actual] : [NSString stringWithFormat:@"FPS %d", (int)lroundf(self.fpsSlider.value)];
    self.zoomLabel.text = [NSString stringWithFormat:@"Zoom %.1fx", self.zoomSlider.value];
    int ri = atomic_load(&gResIndex);
    if (ri < 0 || ri > 5) ri = 0;
    NSMutableArray *items = [NSMutableArray array];
    for (int i = 0; i <= 5; i++) {
        int idx = i;
        UIAction *a = [UIAction actionWithTitle:[NSString stringWithUTF8String:kResNames[i]] image:nil identifier:nil handler:^(__kindof UIAction *action) {
            [self setResolutionIndex:idx];
        }];
        a.state = (i == ri) ? UIMenuElementStateOn : UIMenuElementStateOff;
        [items addObject:a];
    }
    self.resolutionButton.menu = [UIMenu menuWithTitle:@"" children:items];
    [self.resolutionButton setTitle:[NSString stringWithUTF8String:kResNames[ri]] forState:UIControlStateNormal];
    self.isoLabel.text = [NSString stringWithFormat:@"ISO %d", (int)lroundf(self.isoSlider.value)];
    self.shutterLabel.text = [NSString stringWithFormat:@"Shutter %.1f ms", self.shutterSlider.value];
    [self.cameraButton setTitle:(atomic_load(&gCameraPos) == 2 ? @"Camera: front" : @"Camera: back") forState:UIControlStateNormal];
    [self.rotateButton setTitle:[NSString stringWithFormat:@"Rotate: %d°", (atomic_load(&gRotationOffset) & 3) * 90] forState:UIControlStateNormal];
    BOOL manual = atomic_load(&gManualExposure) != 0;
    self.manualSwitch.on = manual;
    self.isoSlider.enabled = manual;
    self.shutterSlider.enabled = manual;
    self.isoLabel.alpha = manual ? 1.0 : 0.45;
    self.shutterLabel.alpha = manual ? 1.0 : 0.45;
}

- (void)pushUIFromState {
    dispatch_async(dispatch_get_main_queue(), ^{
        self.qualitySlider.value = (float)(atomic_load(&gJpegQuality) * 100.0);
        self.bitrateSlider.value = (float)atomic_load(&gH264Kbps);
        self.fpsSlider.value = (float)atomic_load(&gTargetFPS);
        self.zoomSlider.value = (float)atomic_load(&gZoom);
        self.isoSlider.value = (float)atomic_load(&gISO);
        self.shutterSlider.value = (float)atomic_load(&gShutterMs);
        [self updateLabels];
    });
}

- (void)applyCapsToUI {
    double isoMin = atomic_load(&gISOMin), isoMax = atomic_load(&gISOMax);
    double msMin = atomic_load(&gShutterMinMs), msMax = fmin(atomic_load(&gShutterMaxMs), 500.0);
    double zMax = fmax(1.0, atomic_load(&gZoomMax));
    if (msMax <= msMin) msMax = msMin + 1.0;
    if (isoMax <= isoMin) isoMax = isoMin + 1.0;
    self.fpsSlider.maximumValue = (float)fmax(1, atomic_load(&gMaxFPS));
    self.zoomSlider.maximumValue = (float)zMax;
    self.isoSlider.minimumValue = (float)isoMin;
    self.isoSlider.maximumValue = (float)isoMax;
    self.shutterSlider.minimumValue = (float)msMin;
    self.shutterSlider.maximumValue = (float)msMax;
    [self pushUIFromState];
}

// ---- Setting entry points (safe from any thread) ----

- (void)setQualityPct:(int)pct {
    pct = (int)clampd(pct, 10, 100);
    atomic_store(&gJpegQuality, pct / 100.0);
    [self persistSettings];
    dispatch_async(dispatch_get_main_queue(), ^{
        self.qualitySlider.value = (float)pct;
        [self updateLabels];
    });
}

- (void)setBitrateKbps:(int)kbps {
    kbps = (int)clampd(kbps, 500, 30000);
    atomic_store(&gH264Kbps, kbps);
    [self persistSettings];
    dispatch_async(dispatch_get_main_queue(), ^{
        self.bitrateSlider.value = (float)kbps;
        [self updateLabels];
    });
}

- (void)setResolutionIndex:(int)idx {
    idx = (int)clampd(idx, 0, 5);
    atomic_store(&gResIndex, idx);
    [self persistSettings];
    dispatch_async(self.sessionQueue, ^{
        [self applyFormatForFPS];
    });
    dispatch_async(dispatch_get_main_queue(), ^{
        [self updateLabels];
    });
}

- (void)setFPSValue:(int)fps {
    int maxF = atomic_load(&gMaxFPS);
    if (maxF < 1) maxF = 30;
    if (maxF > 240) maxF = 240;
    fps = (int)clampd(fps, 1, maxF);
    atomic_store(&gTargetFPS, fps);
    [self persistSettings];
    dispatch_async(self.sessionQueue, ^{
        [self applyFormatForFPS];
    });
    dispatch_async(dispatch_get_main_queue(), ^{
        self.fpsSlider.value = (float)fps;
        [self updateLabels];
    });
}

- (void)setZoomValue:(double)z {
    z = clampd(z, 1.0, fmax(1.0, atomic_load(&gZoomMax)));
    atomic_store(&gZoom, z);
    [self persistSettings];
    dispatch_async(self.sessionQueue, ^{
        [self applyZoomToDevice];
    });
    dispatch_async(dispatch_get_main_queue(), ^{
        self.zoomSlider.value = (float)z;
        [self updateLabels];
    });
}

- (void)setRotationQuarter:(int)r {
    r = ((r % 4) + 4) % 4;
    atomic_store(&gRotationOffset, r);
    [self persistSettings];
    dispatch_async(dispatch_get_main_queue(), ^{
        [self updateLabels];
    });
}

- (void)setCameraPosition:(int)pos {
    if (pos != 1 && pos != 2) return;
    if (pos == atomic_load(&gCameraPos)) return;
    atomic_store(&gCameraPos, pos);
    [self persistSettings];
    dispatch_async(self.sessionQueue, ^{
        [self switchInputToPosition:pos];
    });
    dispatch_async(dispatch_get_main_queue(), ^{
        [self updateLabels];
    });
}

- (void)setManualExposure:(BOOL)manual iso:(double)iso ms:(double)ms {
    atomic_store(&gManualExposure, manual ? 1 : 0);
    if (iso > 0) {
        iso = clampd(iso, atomic_load(&gISOMin), atomic_load(&gISOMax));
        atomic_store(&gISO, iso);
    }
    if (ms > 0) {
        double lo = atomic_load(&gShutterMinMs), hi = fmin(atomic_load(&gShutterMaxMs), 500.0);
        if (hi < lo) hi = lo;
        ms = clampd(ms, lo, hi);
        atomic_store(&gShutterMs, ms);
    }
    [self persistSettings];
    dispatch_async(self.sessionQueue, ^{
        [self applyExposureToDevice];
    });
    dispatch_async(dispatch_get_main_queue(), ^{
        [self pushUIFromState];
    });
}

- (void)qualityChanged:(UISlider *)s { [self setQualityPct:(int)lroundf(s.value)]; }
- (void)bitrateChanged:(UISlider *)s { [self setBitrateKbps:(int)lroundf(s.value / 100.0f) * 100]; }
- (void)fpsChanged:(UISlider *)s { [self setFPSValue:(int)lroundf(s.value)]; }
- (void)zoomChanged:(UISlider *)s { [self setZoomValue:s.value]; }
- (void)isoChanged:(UISlider *)s { [self setManualExposure:YES iso:s.value ms:atomic_load(&gShutterMs)]; }
- (void)shutterChanged:(UISlider *)s { [self setManualExposure:YES iso:atomic_load(&gISO) ms:s.value]; }
- (void)manualChanged:(UISwitch *)sw { [self setManualExposure:sw.isOn iso:atomic_load(&gISO) ms:atomic_load(&gShutterMs)]; }
- (void)cameraTapped {
    int pos = (atomic_load(&gCameraPos) == 2) ? 1 : 2;
    [self setCameraPosition:pos];
}

- (void)rotateTapped {
    [self setRotationQuarter:atomic_load(&gRotationOffset) + 1];
}

- (void)focusTapped {
    dispatch_async(self.sessionQueue, ^{
        [self triggerAutofocus];
    });
}

- (void)triggerAutofocus {
    AVCaptureDevice *dev = self.videoDevice;
    if (!dev) return;
    if (![dev lockForConfiguration:nil]) return;
    if ([dev isFocusModeSupported:AVCaptureFocusModeContinuousAutoFocus]) {
        dev.focusMode = AVCaptureFocusModeContinuousAutoFocus;
    }
    if ([dev isFocusPointOfInterestSupported]) {
        dev.focusPointOfInterest = CGPointMake(0.5, 0.5);
    }
    [dev unlockForConfiguration];
}

// ---- H.264 hardware encoder (VideoToolbox) ----

static void H264OutputCallback(void *refCon, void *sourceFrameRefCon, OSStatus status, VTEncodeInfoFlags infoFlags, CMSampleBufferRef sampleBuffer) {
    if (status != noErr || !sampleBuffer) return;
    CamViewController *vc = (__bridge CamViewController *)refCon;
    [vc handleEncodedSampleBuffer:sampleBuffer];
}

- (void)applyH264Bitrate:(int)bitrate toSession:(VTCompressionSessionRef)session {
    VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)@(bitrate));
    NSArray *limits = @[@((double)bitrate / 8.0 * 2.0), @1.0];
    VTSessionSetProperty(session, kVTCompressionPropertyKey_DataRateLimits, (__bridge CFArrayRef)limits);
}

- (BOOL)ensureH264SessionForWidth:(int)w height:(int)h fps:(int)fps bitrate:(int)bitrate {
    if (self.h264Session && self.h264W == w && self.h264H == h) {
        if (bitrate != self.h264Bitrate) {
            [self applyH264Bitrate:bitrate toSession:self.h264Session];
            self.h264Bitrate = bitrate;
        }
        return YES;
    }
    if (self.h264Session) {
        VTCompressionSessionCompleteFrames(self.h264Session, kCMTimeInvalid);
        VTCompressionSessionInvalidate(self.h264Session);
        CFRelease(self.h264Session);
        self.h264Session = NULL;
    }
    int fpsClamped = fps < 1 ? 30 : (fps > 240 ? 240 : fps);
    NSDictionary *attrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (id)kCVPixelBufferWidthKey: @(w),
        (id)kCVPixelBufferHeightKey: @(h),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{}
    };
    VTCompressionSessionRef session = NULL;
    OSStatus st = VTCompressionSessionCreate(kCFAllocatorDefault, w, h, kCMVideoCodecType_H264,
        NULL, (__bridge CFDictionaryRef)attrs, NULL,
        H264OutputCallback, (__bridge void *)self, &session);
    if (st != noErr || !session) {
        NSLog(@"VideoToolbox H.264 session failed: %d", (int)st);
        return NO;
    }
    self.h264Session = session;
    self.h264W = w;
    self.h264H = h;
    VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    VTSessionSetProperty(session, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_High_AutoLevel);
    VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFNumberRef)@(fpsClamped * 2));
    VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, (__bridge CFNumberRef)@2);
    VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFNumberRef)@(fpsClamped));
    [self applyH264Bitrate:bitrate toSession:session];
    self.h264Bitrate = bitrate;
    VTCompressionSessionPrepareToEncodeFrames(session);
    atomic_store(&gForceKeyframe, 1);
    return YES;
}

- (void)addStatsBytes:(long long)n {
    double now = CACurrentMediaTime();
    [self.statsLock lock];
    if (self.statsStart == 0) self.statsStart = now;
    self.statsBytes += n;
    double dt = now - self.statsStart;
    if (dt >= 0.5) {
        atomic_store(&gKbps, (int)(self.statsBytes * 8.0 / 1000.0 / dt));
        atomic_store(&gActualFPS, (int)lround(self.statsFrames / dt));
        self.statsStart = now;
        self.statsBytes = 0;
        self.statsFrames = 0;
    }
    [self.statsLock unlock];
}

- (void)addStatsFrame {
    double now = CACurrentMediaTime();
    [self.statsLock lock];
    if (self.statsStart == 0) self.statsStart = now;
    self.statsFrames += 1;
    double dt = now - self.statsStart;
    if (dt >= 0.5) {
        atomic_store(&gKbps, (int)(self.statsBytes * 8.0 / 1000.0 / dt));
        atomic_store(&gActualFPS, (int)lround(self.statsFrames / dt));
        self.statsStart = now;
        self.statsBytes = 0;
        self.statsFrames = 0;
    }
    [self.statsLock unlock];
}

- (void)handleEncodedSampleBuffer:(CMSampleBufferRef)sb {
    [self.clientsLock lock];
    NSArray<StreamClient *> *clients = [self.h264Clients copy];
    [self.clientsLock unlock];
    if (clients.count == 0) return;
    CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sb);
    if (!fmt) return;
    BOOL key = YES;
    CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    if (atts && CFArrayGetCount(atts) > 0) {
        CFDictionaryRef d = (CFDictionaryRef)CFArrayGetValueAtIndex(atts, 0);
        CFBooleanRef notSync = (CFBooleanRef)CFDictionaryGetValue(d, kCMSampleAttachmentKey_NotSync);
        if (notSync && CFBooleanGetValue(notSync)) key = NO;
    }
    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
    if (!bb) return;
    size_t lengthAtOffset = 0, totalLength = 0;
    char *dataPtr = NULL;
    if (CMBlockBufferGetDataPointer(bb, 0, &lengthAtOffset, &totalLength, &dataPtr) != noErr) return;
    if (totalLength == 0 || totalLength > 16 * 1024 * 1024) return;
    NSData *avcc = nil;
    if (dataPtr && lengthAtOffset >= totalLength) {
        avcc = [NSData dataWithBytesNoCopy:dataPtr length:totalLength freeWhenDone:NO];
    } else {
        NSMutableData *tmp = [NSMutableData dataWithLength:totalLength];
        if (CMBlockBufferCopyDataBytes(bb, 0, totalLength, tmp.mutableBytes) != noErr) return;
        avcc = tmp;
    }
    const uint8_t *b = (const uint8_t *)avcc.bytes;
    NSMutableData *annexb = [NSMutableData dataWithCapacity:totalLength + 64];
    static const uint8_t sc[4] = {0, 0, 0, 1};
    if (key) {
        int nalHdrLen = 0;
        size_t paramCount = 0;
        CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, 0, NULL, NULL, &paramCount, &nalHdrLen);
        for (size_t i = 0; i < paramCount; i++) {
            const uint8_t *ps = NULL;
            size_t psLen = 0;
            if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, i, &ps, &psLen, NULL, NULL) == noErr && ps && psLen > 0 && psLen < 65536) {
                [annexb appendBytes:sc length:4];
                [annexb appendBytes:ps length:psLen];
            }
        }
    }
    size_t off = 0;
    while (off + 4 <= totalLength) {
        uint32_t nalLen = ((uint32_t)b[off] << 24) | ((uint32_t)b[off + 1] << 16) | ((uint32_t)b[off + 2] << 8) | b[off + 3];
        off += 4;
        if (nalLen == 0 || off + nalLen > totalLength) break;
        [annexb appendBytes:sc length:4];
        [annexb appendBytes:b + off length:nalLen];
        off += nalLen;
    }
    if (annexb.length == 0) return;
    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(fmt);
    typedef struct __attribute__((packed)) {
        uint32_t magic;
        uint32_t length;
        uint32_t width;
        uint32_t height;
        uint32_t flags;
    } H264PacketHeader;
    H264PacketHeader hdr = {0x31485355u, (uint32_t)annexb.length, (uint32_t)dims.width, (uint32_t)dims.height, key ? 1u : 0u};
    NSMutableData *packet = [NSMutableData dataWithCapacity:sizeof(hdr) + annexb.length];
    [packet appendBytes:&hdr length:sizeof(hdr)];
    [packet appendData:annexb];
    [self addStatsBytes:(long long)annexb.length];
    for (StreamClient *client in clients) {
        [client enqueue:packet];
    }
}

// ---- Camera session ----

- (AVCaptureDevice *)deviceForPosition:(int)pos {
    AVCaptureDevicePosition p = (pos == 2) ? AVCaptureDevicePositionFront : AVCaptureDevicePositionBack;
    AVCaptureDeviceDiscoverySession *ds = [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:@[AVCaptureDeviceTypeBuiltInWideAngleCamera] mediaType:AVMediaTypeVideo position:p];
    if (ds.devices.count > 0) return ds.devices.firstObject;
    return [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
}

- (void)updateCapsForDevice:(AVCaptureDevice *)dev {
    if (!dev) return;
    atomic_store(&gISOMin, (double)dev.activeFormat.minISO);
    atomic_store(&gISOMax, (double)dev.activeFormat.maxISO);
    double minMs = CMTimeGetSeconds(dev.activeFormat.minExposureDuration) * 1000.0;
    double maxMs = CMTimeGetSeconds(dev.activeFormat.maxExposureDuration) * 1000.0;
    if (minMs <= 0) minMs = 0.1;
    if (maxMs < minMs) maxMs = minMs;
    atomic_store(&gShutterMinMs, minMs);
    atomic_store(&gShutterMaxMs, maxMs);
    double zm = dev.maxAvailableVideoZoomFactor;
    if (zm < 1.0) zm = 1.0;
    atomic_store(&gZoomMax, fmin(zm, 10.0));

    double iso = clampd(atomic_load(&gISO), atomic_load(&gISOMin), atomic_load(&gISOMax));
    double ms = clampd(atomic_load(&gShutterMs), atomic_load(&gShutterMinMs), fmin(atomic_load(&gShutterMaxMs), 500.0));
    double z = clampd(atomic_load(&gZoom), 1.0, atomic_load(&gZoomMax));
    int maxFps = atomic_load(&gMaxFPS);
    if (maxFps < 1) maxFps = 30;
    int targetFps = atomic_load(&gTargetFPS);
    if (targetFps > maxFps) targetFps = maxFps;
    if (targetFps < 1) targetFps = 1;
    atomic_store(&gTargetFPS, targetFps);
    atomic_store(&gISO, iso);
    atomic_store(&gShutterMs, ms);
    atomic_store(&gZoom, z);
    [self persistSettings];
    dispatch_async(dispatch_get_main_queue(), ^{
        [self applyCapsToUI];
    });
}

- (void)applyZoomToDevice {
    AVCaptureDevice *dev = self.videoDevice;
    if (!dev) return;
    if ([dev lockForConfiguration:nil]) {
        double z = clampd(atomic_load(&gZoom), dev.minAvailableVideoZoomFactor, dev.maxAvailableVideoZoomFactor);
        dev.videoZoomFactor = (CGFloat)z;
        [dev unlockForConfiguration];
    }
}

- (void)applyExposureToDevice {
    AVCaptureDevice *dev = self.videoDevice;
    if (!dev) return;
    if (![dev lockForConfiguration:nil]) return;
    if (atomic_load(&gManualExposure)) {
        if ([dev isExposureModeSupported:AVCaptureExposureModeCustom]) {
            double minMs = CMTimeGetSeconds(dev.activeFormat.minExposureDuration) * 1000.0;
            double maxMs = CMTimeGetSeconds(dev.activeFormat.maxExposureDuration) * 1000.0;
            double ms = clampd(atomic_load(&gShutterMs), minMs, fmax(minMs, fmin(maxMs, 500.0)));
            float iso = (float)clampd(atomic_load(&gISO), dev.activeFormat.minISO, dev.activeFormat.maxISO);
            CMTime dur = CMTimeMakeWithSeconds(ms / 1000.0, 1000000);
            [dev setExposureModeCustomWithDuration:dur ISO:iso completionHandler:nil];
        }
    } else {
        if ([dev isExposureModeSupported:AVCaptureExposureModeContinuousAutoExposure]) {
            dev.exposureMode = AVCaptureExposureModeContinuousAutoExposure;
        }
    }
    [dev unlockForConfiguration];
}

- (int)maxIntFPSForFormat:(AVCaptureDeviceFormat *)f {
    int mf = 0;
    for (AVFrameRateRange *r in f.videoSupportedFrameRateRanges) {
        int lo = (int)ceil(r.minFrameRate - 0.01);
        int hi = (int)floor(fmin(r.maxFrameRate, 240.0) + 0.01);
        if (hi >= lo && hi > mf) mf = hi;
    }
    return mf;
}

- (BOOL)format:(AVCaptureDeviceFormat *)f supportsFPS:(int)target {
    for (AVFrameRateRange *r in f.videoSupportedFrameRateRanges) {
        int lo = (int)ceil(r.minFrameRate - 0.01);
        int hi = (int)floor(fmin(r.maxFrameRate, 240.0) + 0.01);
        if (target >= lo && target <= hi) return YES;
    }
    return NO;
}

- (int)captureRateForFormat:(AVCaptureDeviceFormat *)f fps:(int)target {
    int best = 0;
    for (AVFrameRateRange *r in f.videoSupportedFrameRateRanges) {
        int lo = (int)ceil(r.minFrameRate - 0.01);
        int hi = (int)floor(fmin(r.maxFrameRate, 240.0) + 0.01);
        if (hi < lo) continue;
        if (target >= lo && target <= hi) return target;
        if (target < lo) {
            if (best == 0 || lo < best) best = lo;
        } else if (hi > best) {
            best = hi;
        }
    }
    if (best < 1) best = [self maxIntFPSForFormat:f];
    if (best < 1) best = 30;
    return best;
}

// shortcut: format chosen for requested resolution + target FPS; if target is below format minimum, capture at minimum and drop frames.
- (AVCaptureDeviceFormat *)chooseFormatForDevice:(AVCaptureDevice *)dev fps:(int)target res:(int)res outMaxFPS:(int *)outMax {
    CGFloat dw = 640, dh = 480;
    resolutionBox(res, &dw, &dh);
    AVCaptureDeviceFormat *best = nil;
    long long bestPx = 0;
    int bestRate = 0;
    long long maxPx = 3840LL * 2168LL;

    for (AVCaptureDeviceFormat *f in dev.formats) {
        CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(f.formatDescription);
        if (d.width < 320 || d.height < 240) continue;
        long long px = (long long)d.width * (long long)d.height;
        if (px > maxPx) continue;
        if (d.width < (int)dw || d.height < (int)dh) continue;
        if (![self format:f supportsFPS:target]) continue;
        int mf = [self maxIntFPSForFormat:f];
        if (!best || px < bestPx || (px == bestPx && mf > bestRate)) {
            best = f; bestPx = px; bestRate = mf;
        }
    }

    if (!best) {
        for (AVCaptureDeviceFormat *f in dev.formats) {
            CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(f.formatDescription);
            if (d.width < 320 || d.height < 240) continue;
            long long px = (long long)d.width * (long long)d.height;
            if (px > maxPx) continue;
            if (d.width < (int)dw || d.height < (int)dh) continue;
            int mf = [self maxIntFPSForFormat:f];
            if (!best || mf > bestRate || (mf == bestRate && px < bestPx)) {
                best = f; bestPx = px; bestRate = mf;
            }
        }
    }

    if (!best) {
        for (AVCaptureDeviceFormat *f in dev.formats) {
            CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(f.formatDescription);
            if (d.width < 320 || d.height < 240) continue;
            long long px = (long long)d.width * (long long)d.height;
            if (px > maxPx) continue;
            int mf = [self maxIntFPSForFormat:f];
            if (!best || mf > bestRate || (mf == bestRate && px < bestPx)) {
                best = f; bestPx = px; bestRate = mf;
            }
        }
    }
    if (outMax) *outMax = bestRate > 0 ? bestRate : 30;
    return best;
}

- (BOOL)applyFormatForDevice:(AVCaptureDevice *)dev fps:(int)target res:(int)res {
    int maxRate = 30;
    AVCaptureDeviceFormat *fmt = [self chooseFormatForDevice:dev fps:target res:res outMaxFPS:&maxRate];
    if (!fmt) return NO;
    if (maxRate < 1) maxRate = 30;
    atomic_store(&gMaxFPS, maxRate);
    int t = atomic_load(&gTargetFPS);
    if (t > maxRate) { t = maxRate; atomic_store(&gTargetFPS, t); }
    if (t < 1) { t = 1; atomic_store(&gTargetFPS, t); }
    int rate = [self captureRateForFormat:fmt fps:t];
    BOOL changed = (dev.activeFormat != fmt);
    if (![dev lockForConfiguration:nil]) return NO;
    if (changed) dev.activeFormat = fmt;
    CMTime dur = CMTimeMake(1, rate);
    dev.activeVideoMinFrameDuration = dur;
    dev.activeVideoMaxFrameDuration = dur;
    [dev unlockForConfiguration];
    atomic_store(&gCaptureRate, rate);
    return changed;
}

- (void)applyFormatForFPS {
    AVCaptureDevice *dev = self.videoDevice;
    if (!dev) return;
    int target = atomic_load(&gTargetFPS);
    int res = atomic_load(&gResIndex);
    BOOL changed = [self applyFormatForDevice:dev fps:target res:res];
    [self updateCapsForDevice:dev];
    if (changed) {
        [self applyZoomToDevice];
        [self applyExposureToDevice];
        [self triggerAutofocus];
    }
}

- (void)configureSessionForDevice:(AVCaptureDevice *)dev {
    if (!dev) return;
    NSError *err = nil;
    AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:dev error:&err];
    if (!input) {
        dispatch_async(dispatch_get_main_queue(), ^{
            self.statusLabel.text = [@"Input error: " stringByAppendingString:err.localizedDescription];
        });
        return;
    }
    [self.session beginConfiguration];
    if ([self.session canSetSessionPreset:AVCaptureSessionPresetInputPriority]) self.session.sessionPreset = AVCaptureSessionPresetInputPriority;
    if (self.videoInput) [self.session removeInput:self.videoInput];
    if ([self.session canAddInput:input]) [self.session addInput:input];
    self.videoInput = input;
    self.videoDevice = dev;
    [self.session commitConfiguration];

    int target = atomic_load(&gTargetFPS);
    if (target < 1) target = 1;
    [self applyFormatForDevice:dev fps:target res:atomic_load(&gResIndex)];
    [self updateCapsForDevice:dev];
    [self applyZoomToDevice];
    [self applyExposureToDevice];
    [self triggerAutofocus];
}

- (void)switchInputToPosition:(int)pos {
    AVCaptureDevice *dev = [self deviceForPosition:pos];
    if (!dev || dev == self.videoDevice) return;
    [self configureSessionForDevice:dev];
}

- (void)requestAndStart {
    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL granted) {
        if (!granted) {
            dispatch_async(dispatch_get_main_queue(), ^{ self.statusLabel.text = @"Camera access denied"; });
            return;
        }
        dispatch_async(self.sessionQueue, ^{
            AVCaptureDevice *dev = [self deviceForPosition:atomic_load(&gCameraPos)];

            AVCaptureVideoDataOutput *out = [[AVCaptureVideoDataOutput alloc] init];
            out.alwaysDiscardsLateVideoFrames = YES;
            out.videoSettings = @{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA)};
            [out setSampleBufferDelegate:self queue:self.capQueue];
            [self.session beginConfiguration];
            if ([self.session canAddOutput:out]) [self.session addOutput:out];
            [self.session commitConfiguration];
            self.output = out;

            [self configureSessionForDevice:dev];
            [self.session startRunning];
            BOOL ok = [self startServer];
            dispatch_async(dispatch_get_main_queue(), ^{
                self.statusLabel.text = ok ? [NSString stringWithFormat:@"USB Cam: http://127.0.0.1:%d/stream", kPort] : @"Server error";
            });
        });
    }];
}

// ---- HTTP server ----

- (BOOL)startServer {
    if (self.listenFD >= 0) return YES;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return NO;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kPort);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { close(fd); return NO; }
    if (listen(fd, 8) < 0) { close(fd); return NO; }
    self.listenFD = fd;
    dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
        while (1) {
            int c = accept(fd, NULL, NULL);
            if (c < 0) { usleep(100000); continue; }
            int yes = 1;
            setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
            setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
            struct timeval tv = {0, 300000};
            setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
                [self handleConnection:c];
            });
        }
    });
    return YES;
}

- (void)respondParams:(int)c {
    NSDictionary *d = @{
        @"q": @((int)lround(atomic_load(&gJpegQuality) * 100.0)),
        @"bitrate": @(atomic_load(&gH264Kbps)),
        @"fps": @(atomic_load(&gTargetFPS)),
        @"maxFps": @(atomic_load(&gMaxFPS)),
        @"zoom": @(atomic_load(&gZoom)),
        @"maxZoom": @(atomic_load(&gZoomMax)),
        @"cam": @(atomic_load(&gCameraPos)),
        @"manual": @(atomic_load(&gManualExposure)),
        @"iso": @(atomic_load(&gISO)),
        @"ms": @(atomic_load(&gShutterMs)),
        @"isoMin": @(atomic_load(&gISOMin)),
        @"isoMax": @(atomic_load(&gISOMax)),
        @"msMin": @(atomic_load(&gShutterMinMs)),
        @"msMax": @(atomic_load(&gShutterMaxMs)),
        @"kbps": @(atomic_load(&gKbps)),
        @"fpsActual": @(atomic_load(&gActualFPS)),
        @"outW": @(atomic_load(&gOutW)),
        @"outH": @(atomic_load(&gOutH)),
        @"res": @(atomic_load(&gResIndex)),
        @"rot": @((atomic_load(&gRotationOffset) & 3) * 90)
    };
    NSError *err = nil;
    NSData *json = [NSJSONSerialization dataWithJSONObject:d options:0 error:&err];
    if (!json) { respond_text(c, "500 Internal Server Error", "json error"); return; }
    respond_raw(c, "application/json", "200 OK", json.bytes, json.length);
}

- (void)registerClient:(int)c mode:(StreamClientMode)mode {
    StreamClient *client = [[StreamClient alloc] initWithFD:c mode:mode delegate:self];
    [self.clientsLock lock];
    if (mode == StreamClientModeH264) [self.h264Clients addObject:client];
    else if (mode == StreamClientModePreview) [self.previewClients addObject:client];
    else [self.jpegClients addObject:client];
    [self.clientsLock unlock];
}

- (void)clientDied:(StreamClient *)client {
    [self.clientsLock lock];
    [self.h264Clients removeObjectIdenticalTo:client];
    [self.jpegClients removeObjectIdenticalTo:client];
    [self.previewClients removeObjectIdenticalTo:client];
    [self.clientsLock unlock];
}

- (NSData *)mjpegPacketForImage:(CIImage *)image quality:(double)q {
    CGImageRef cg = [self.ciContext createCGImage:image fromRect:image.extent];
    if (!cg) return nil;
    UIImage *img = [UIImage imageWithCGImage:cg scale:1.0 orientation:UIImageOrientationUp];
    CGImageRelease(cg);
    NSData *jpeg = [[NSData alloc] initWithData:UIImageJPEGRepresentation(img, q)];
    if (jpeg.length == 0) return nil;
    NSString *part = [NSString stringWithFormat:@"--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %lu\r\n\r\n", (unsigned long)jpeg.length];
    NSMutableData *pkt = [[part dataUsingEncoding:NSASCIIStringEncoding] mutableCopy];
    [pkt appendData:jpeg];
    [pkt appendBytes:"\r\n" length:2];
    return pkt;
}

- (void)handleConnection:(int)c {
    struct timeval rtv = {2, 0};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    char buf[2048];
    size_t used = 0;
    while (used < sizeof(buf) - 1) {
        ssize_t n = recv(c, buf + used, sizeof(buf) - 1 - used, 0);
        if (n <= 0) break;
        used += (size_t)n;
        buf[used] = 0;
        if (strstr(buf, "\r\n\r\n")) break;
    }
    if (used == 0) { close(c); return; }
    buf[used] = 0;

    char method[16] = {0}, path[512] = {0};
    sscanf(buf, "%15s %511s", method, path);

    if (strcmp(path, "/params") == 0) {
        [self respondParams:c];
        close(c);
        return;
    }

    if (strncmp(path, "/set", 4) == 0) {
        char val[64];
        if (query_get(path, "cam", val, sizeof(val))) {
            int pos = (strcmp(val, "front") == 0 || strcmp(val, "2") == 0) ? 2 : 1;
            [self setCameraPosition:pos];
        }
        if (query_get(path, "q", val, sizeof(val))) [self setQualityPct:atoi(val)];
        if (query_get(path, "bitrate", val, sizeof(val))) [self setBitrateKbps:atoi(val)];
        if (query_get(path, "fps", val, sizeof(val))) [self setFPSValue:atoi(val)];
        if (query_get(path, "zoom", val, sizeof(val))) [self setZoomValue:atof(val)];
        if (query_get(path, "res", val, sizeof(val))) [self setResolutionIndex:atoi(val)];
        if (query_get(path, "rot", val, sizeof(val))) [self setRotationQuarter:(atoi(val) + 45) / 90];
        BOOL haveIso = query_get(path, "iso", val, sizeof(val));
        double iso = haveIso ? atof(val) : 0;
        BOOL haveMs = query_get(path, "ms", val, sizeof(val));
        double ms = haveMs ? atof(val) : 0;
        if (query_get(path, "manual", val, sizeof(val))) {
            [self setManualExposure:(atoi(val) != 0) iso:iso ms:ms];
        } else if (haveIso || haveMs) {
            [self setManualExposure:YES iso:iso ms:ms];
        }
        if (query_get(path, "focus", val, sizeof(val))) {
            dispatch_async(self.sessionQueue, ^{ [self triggerAutofocus]; });
        }
        [self respondParams:c];
        close(c);
        return;
    }

    if (strncmp(path, "/control", 8) == 0) {
        respond_raw(c, "text/html; charset=utf-8", "200 OK", kControlHTML, strlen(kControlHTML));
        close(c);
        return;
    }

    if (strncmp(path, "/h264", 5) == 0) {
        const char *hdr = "HTTP/1.1 200 OK\r\nContent-Type: application/x-usbcam-h264\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
        if (send_all(c, hdr, strlen(hdr)) < 0) { close(c); return; }
        [self registerClient:c mode:StreamClientModeH264];
        atomic_store(&gForceKeyframe, 1);
        return;
    }

    if (strncmp(path, "/preview", 8) == 0 || strncmp(path, "/stream", 7) == 0) {
        const char *hdr = "HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=frame\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
        if (send_all(c, hdr, strlen(hdr)) < 0) { close(c); return; }
        BOOL preview = (strncmp(path, "/preview", 8) == 0);
        [self registerClient:c mode:(preview ? StreamClientModePreview : StreamClientModeMjpeg)];
        return;
    }

    if (strcmp(path, "/favicon.ico") == 0) {
        respond_raw(c, "image/x-icon", "204 No Content", "", 0);
        close(c);
        return;
    }

    respond_text(c, "404 Not Found", "not found");
    close(c);
}

- (void)captureOutput:(AVCaptureOutput *)output didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer fromConnection:(AVCaptureConnection *)connection {
    [self.clientsLock lock];
    NSArray<StreamClient *> *h264Clients = [self.h264Clients copy];
    NSArray<StreamClient *> *jpegClients = [self.jpegClients copy];
    NSArray<StreamClient *> *previewClients = [self.previewClients copy];
    [self.clientsLock unlock];
    if (h264Clients.count == 0 && jpegClients.count == 0 && previewClients.count == 0) {
        atomic_store(&gActualFPS, 0);
        atomic_store(&gKbps, 0);
        return;
    }
    int fps = atomic_load(&gTargetFPS);
    int maxF = atomic_load(&gMaxFPS);
    if (maxF > 0 && fps > maxF) fps = maxF;
    if (fps < 1) fps = 1;
    // The capture device already runs at the requested rate when the format supports it.
    // Only pace by dropping frames when capture runs faster than the target (e.g. 60 -> 45).
    // Bypassing pacing when rates match avoids dropping frames on PTS jitter (~58 instead of 60 fps).
    int captureRate = atomic_load(&gCaptureRate);
    if (captureRate > fps) {
        CMTime samplePts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer);
        double pts = CMTIME_IS_VALID(samplePts) ? CMTimeGetSeconds(samplePts) : CACurrentMediaTime();
        double period = 1.0 / fps;
        if (self.pacingFps != fps || self.lastPts <= 0 || pts < self.lastPts || pts - self.lastPts > 1.0) {
            self.pacingFps = fps;
            self.nextSendPts = pts;
        }
        self.lastPts = pts;
        if (pts + 0.0005 < self.nextSendPts) return;
        self.nextSendPts += period;
        if (self.nextSendPts < pts - period) self.nextSendPts = pts + period;
    } else {
        self.pacingFps = 0;
    }

    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!pb) return;
    CIImage *ci = [CIImage imageWithCVPixelBuffer:pb];
    CGFloat sw = ci.extent.size.width, sh = ci.extent.size.height;
    if (sw > 0 && sh > 0) {
        int rot = (atomic_load(&gAutoRotation) + atomic_load(&gRotationOffset)) & 3;
        CGAffineTransform t = CGAffineTransformIdentity;
        if (rot == 1) t = CGAffineTransformMake(0, 1, -1, 0, sh, 0);
        else if (rot == 2) t = CGAffineTransformMake(-1, 0, 0, -1, sw, sh);
        else if (rot == 3) t = CGAffineTransformMake(0, -1, 1, 0, 0, sw);
        if (!CGAffineTransformIsIdentity(t)) {
            ci = [ci imageByApplyingTransform:t];
        }
    }
    CGFloat tw = 1280, th = 720;
    resolutionBox(atomic_load(&gResIndex), &tw, &th);
    sw = ci.extent.size.width; sh = ci.extent.size.height;
    // Portrait frames use a portrait target box: 720p -> 720x1280, 1080p -> 1080x1920, etc.
    // Without the swap a portrait 720p frame is squeezed to 405x720 and then upscaled by the PC.
    if (sh > sw) {
        CGFloat tmp = tw;
        tw = th;
        th = tmp;
    }
    if (sw > 0 && sh > 0) {
        CGFloat s = fmin(tw / sw, th / sh);
        if (s < 0.999) {
            ci = [ci imageByApplyingTransform:CGAffineTransformMakeScale(s, s)];
        }
    }
    int outW = (int)lround(ci.extent.size.width);
    int outH = (int)lround(ci.extent.size.height);
    if (outW <= 0 || outH <= 0) return;
    atomic_store(&gOutW, outW);
    atomic_store(&gOutH, outH);
    bool produced = false;

    if (h264Clients.count > 0) {
        // gH264Kbps is in kbps; VideoToolbox expects bits per second.
        int bitrate = atomic_load(&gH264Kbps) * 1000;
        if ([self ensureH264SessionForWidth:outW height:outH fps:fps bitrate:bitrate]) {
            CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(self.h264Session);
            CVPixelBufferRef pix = NULL;
            if (pool && CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pix) == kCVReturnSuccess && pix) {
                [self.ciContext render:ci toCVPixelBuffer:pix bounds:ci.extent colorSpace:self.colorSpace];
                CMTime pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer);
                if (!CMTIME_IS_VALID(pts)) pts = CMClockGetTime(CMClockGetHostTimeClock());
                CMTime dur = CMTimeMake(1, fps);
                BOOL force = atomic_exchange(&gForceKeyframe, 0) != 0;
                NSDictionary *props = force ? @{(id)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES} : nil;
                OSStatus est = VTCompressionSessionEncodeFrame(self.h264Session, pix, pts, dur, (__bridge CFDictionaryRef)props, NULL, NULL);
                CVPixelBufferRelease(pix);
                if (est == noErr) produced = true;
                if (est != noErr) {
                    VTCompressionSessionInvalidate(self.h264Session);
                    CFRelease(self.h264Session);
                    self.h264Session = NULL;
                    self.h264W = 0;
                    self.h264H = 0;
                }
            }
        }
    }

    if (jpegClients.count > 0) {
        NSData *pkt = [self mjpegPacketForImage:ci quality:atomic_load(&gJpegQuality)];
        if (pkt) {
            for (StreamClient *client in jpegClients) [client enqueue:pkt];
            if (h264Clients.count == 0) [self addStatsBytes:(long long)pkt.length];
            produced = true;
        }
    }

    if (previewClients.count > 0) {
        double now = CACurrentMediaTime();
        if (now - self.lastPreviewTime >= 1.0 / kPreviewFPS) {
            self.lastPreviewTime = now;
            CIImage *pci = ci;
            CGFloat pw = ci.extent.size.width, ph = ci.extent.size.height;
            if (pw > 0 && ph > 0) {
                CGFloat ps = fmin(1.0, fmin(kPreviewMaxW / pw, kPreviewMaxH / ph));
                if (ps < 0.999) pci = [ci imageByApplyingTransform:CGAffineTransformMakeScale(ps, ps)];
            }
            NSData *pkt = [self mjpegPacketForImage:pci quality:0.45];
            if (pkt) {
                for (StreamClient *client in previewClients) [client enqueue:pkt];
                if (h264Clients.count == 0 && jpegClients.count == 0) [self addStatsBytes:(long long)pkt.length];
                produced = true;
            }
        }
    }
    if (produced) [self addStatsFrame];
}

@end

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@property (nonatomic, strong) UIWindow *window;
@property (nonatomic) CGFloat savedBrightness;
@property (nonatomic) BOOL savedIdleTimerDisabled;
@property (nonatomic) BOOL displayOverrideActive;
@end

@implementation AppDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions {
    self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
    self.window.rootViewController = [[CamViewController alloc] init];
    [self.window makeKeyAndVisible];
    return YES;
}

- (void)applicationDidBecomeActive:(UIApplication *)application {
    if (self.displayOverrideActive) return;
    UIScreen *screen = self.window.screen;
    self.savedBrightness = screen.brightness;
    self.savedIdleTimerDisabled = application.idleTimerDisabled;
    self.displayOverrideActive = YES;
    application.idleTimerDisabled = YES;
    screen.brightness = 0.0;
}

- (void)restoreDisplay:(UIApplication *)application {
    if (!self.displayOverrideActive) return;
    self.displayOverrideActive = NO;
    self.window.screen.brightness = self.savedBrightness;
    application.idleTimerDisabled = self.savedIdleTimerDisabled;
}

- (void)applicationWillResignActive:(UIApplication *)application {
    [self restoreDisplay:application];
}

- (void)applicationDidEnterBackground:(UIApplication *)application {
    [self restoreDisplay:application];
    CamViewController *camera = (CamViewController *)self.window.rootViewController;
    if (camera.preview) [camera togglePreview];
}

- (void)applicationWillTerminate:(UIApplication *)application {
    [self restoreDisplay:application];
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([AppDelegate class]));
    }
}
