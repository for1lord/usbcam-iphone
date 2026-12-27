#pragma once
#include <stdint.h>

enum class Codec { Auto, H264, Mjpeg };

struct CodecPolicy {
    Codec mode = Codec::Auto;
    uint64_t retryAt = 0;
    unsigned delaySeconds = 15;

    void recovered() {
        retryAt = 0;
        delaySeconds = 15;
    }

    void select(Codec choice) {
        if (mode != choice) {
            mode = choice;
            recovered();
        }
    }

    bool useMjpeg(uint64_t now) const {
        return mode == Codec::Mjpeg || (mode == Codec::Auto && now < retryAt);
    }

    void failed(uint64_t now) {
        if (mode != Codec::Auto) return;
        retryAt = now + delaySeconds * 1000;
        delaySeconds = delaySeconds < 150 ? delaySeconds * 2 : 300;
    }
};
