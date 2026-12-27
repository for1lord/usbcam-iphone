#include <cassert>
#include <cstdio>
#include "codec_policy.h"
#include "frame_pacer.h"
#include "frame_reader.h"
#include "rotation.h"

static std::atomic<int> g_probeCalls{0}, g_probeLast{-1};

static bool ProbeWriter(const uint8_t *pixels, int w, int h) {
    (void)w;
    (void)h;
    g_probeLast = pixels[0];
    g_probeCalls++;
    return true;
}

static void TestRotation() {
    std::vector<uint8_t> src(2 * 3 * 3);
    for (int i = 0; i < 6; i++) src[i * 3] = (uint8_t)(10 + i);
    std::vector<uint8_t> scratch;
    const int expect[4][3][3] = {
        {{10, 11}, {12, 13}, {14, 15}},
        {{14, 12, 10}, {15, 13, 11}},
        {{15, 14}, {13, 12}, {11, 10}},
        {{11, 13, 15}, {10, 12, 14}},
    };
    const int widths[4] = {2, 3, 2, 3};
    const int heights[4] = {3, 2, 3, 2};
    for (int turn = 0; turn < 4; turn++) {
        std::vector<uint8_t> pixels = src;
        int w = 2, h = 3;
        RotateRgb(pixels, w, h, turn, scratch);
        assert(w == widths[turn] && h == heights[turn]);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                assert(pixels[(y * w + x) * 3] == expect[turn][y][x]);
    }
}

static void TestPacer() {
    {
        FramePacer pacer(ProbeWriter);
        std::vector<uint8_t> a(4 * 4 * 3, 0), b(4 * 4 * 3, 0), c(4 * 4 * 3, 0);
        a[0] = 7;
        b[0] = 8;
        c[0] = 9;
        pacer.submit(a, 4, 4);
        pacer.submit(b, 4, 4);
        pacer.submit(c, 4, 4);
        for (int i = 0; i < 100 && g_probeLast.load() != 9; i++) Sleep(5);
        assert(g_probeLast.load() == 9);
        int calls = g_probeCalls.load();
        assert(calls >= 1);
        Sleep(60);
        assert(g_probeCalls.load() == calls);
        std::vector<uint8_t> d(4 * 4 * 3, 0);
        d[0] = 10;
        pacer.submit(d, 4, 4);
        for (int i = 0; i < 100 && g_probeLast.load() != 10; i++) Sleep(5);
        assert(g_probeLast.load() == 10 && g_probeCalls.load() == calls + 1);
    }
    assert(g_probeCalls.load() >= 1);
    puts("Frame pacer and rotation OK");
}

int main() {
    CodecPolicy policy;
    assert(!policy.useMjpeg(0));
    uint64_t now = 100;
    for (unsigned delay : {15, 30, 60, 120, 240, 300, 300}) {
        policy.failed(now);
        now += 1000 * delay;
        assert(policy.useMjpeg(now - 1));
        assert(!policy.useMjpeg(now));
    }
    policy.recovered();
    policy.failed(now);
    assert(policy.retryAt == now + 15000);
    policy.select(Codec::H264);
    policy.failed(now);
    assert(!policy.useMjpeg(now));
    policy.select(Codec::Mjpeg);
    assert(policy.useMjpeg(now + 1000000));
    policy.select(Codec::Auto);
    assert(!policy.useMjpeg(now));

    struct { USBCamSharedHeader header; uint8_t bytes[12]; } frame{};
    auto &h = frame.header;
    FrameReader reader;
    assert(reader.poll(nullptr, 0) == FrameState::Offline);
    h.seq = 2;
    h.width = h.height = 2;
    h.format = 1;
    h.timestampMs = 100;
    frame.bytes[0] = 77;
    assert(reader.poll(&h, 100) == FrameState::Fresh);
    frame.bytes[0] = 88;
    assert(reader.poll(&h, 600) == FrameState::Repeat && reader.rgb[0] == 77);
    h.seq = 3;
    assert(reader.poll(&h, 1099) == FrameState::Repeat);
    h.seq = 4;
    assert(reader.poll(&h, 1100) == FrameState::Offline);
    assert(reader.poll(&h, 1200) == FrameState::Repeat);
    h.seq = 2; // Producer restarted with the same sequence number.
    h.timestampMs = 1300;
    assert(reader.poll(&h, 1300) == FrameState::Fresh && reader.rgb[0] == 88);
    h.width = 0;
    h.seq += 2;
    assert(reader.poll(&h, 1400) == FrameState::Repeat);
    assert(reader.poll(nullptr, 2300) == FrameState::Offline);
    h.width = h.height = 4096;
    h.timestampMs = 2400;
    assert(reader.poll(&h, 2400) == FrameState::Repeat);
    TestRotation();
    TestPacer();
    puts("Codec retry, frame reuse, outage and restart OK");
}
