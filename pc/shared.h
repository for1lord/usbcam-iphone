#pragma once
#include <stdint.h>

#define USBCAM_SHARED_NAME L"Local\\USBCamFrameBuffer"
#define USBCAM_MAX_W 4096
#define USBCAM_MAX_H 2160
#define USBCAM_FRAME_BYTES (USBCAM_MAX_W * USBCAM_MAX_H * 3)

#pragma pack(push, 1)
struct USBCamSharedHeader {
    volatile LONG64 seq;
    LONG width;
    LONG height;
    LONG format; // 1 = RGB24 top-down
    LONG reserved;
    LONGLONG timestampMs;
};
#pragma pack(pop)

static inline uint64_t usbcam_map_size(void) {
    return sizeof(USBCamSharedHeader) + USBCAM_FRAME_BYTES;
}
