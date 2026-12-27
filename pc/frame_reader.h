#pragma once
#include <windows.h>
#include <vector>
#include "shared.h"

enum class FrameState { Fresh, Repeat, Offline };

struct FrameReader {
    std::vector<uint8_t> rgb;
    int width = 0, height = 0;
    LONG64 sequence = 0;
    uint64_t stamp = 0;
    bool offline = false;

    FrameState poll(const USBCamSharedHeader *header, uint64_t now) {
        constexpr uint64_t timeout = 1000;
        for (int attempt = 0; header && attempt < 4; ++attempt) {
            LONG64 seq = header->seq;
            MemoryBarrier();
            if (!seq) break;
            if (seq & 1) { SwitchToThread(); continue; }
            uint64_t time = header->timestampMs;
            if (seq == sequence && time == stamp) break;
            int w = header->width, h = header->height;
            // A write can finish between sampling the clock and reading the header.
            if ((now >= time && now - time >= timeout) || header->format != 1 ||
                w <= 0 || h <= 0 || w > USBCAM_MAX_DIM || h > USBCAM_MAX_DIM ||
                (size_t)w * h > USBCAM_MAX_PIXELS) break;
            rgb.resize((size_t)w * h * 3);
            memcpy(rgb.data(), header + 1, rgb.size());
            MemoryBarrier();
            if (seq != header->seq) continue;
            sequence = seq;
            stamp = time;
            width = w;
            height = h;
            offline = false;
            return FrameState::Fresh;
        }
        if (!offline && (!sequence || (now >= stamp && now - stamp >= timeout))) {
            offline = true;
            return FrameState::Offline;
        }
        return FrameState::Repeat;
    }
};
