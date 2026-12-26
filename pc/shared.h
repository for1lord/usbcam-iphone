#pragma once
#include <stdint.h>

#define USBCAM_SHARED_NAME L"Local\\USBCamFrameBuffer"
// Max dimension supports both landscape 4K (3840x2160) and portrait 4K (2160x3840).
#define USBCAM_MAX_DIM 4096
#define USBCAM_MAX_PIXELS (4096 * 2160)
#define USBCAM_FRAME_BYTES (USBCAM_MAX_PIXELS * 3)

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
