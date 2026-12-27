#pragma once
#include <vector>
#include <stdint.h>
#include <utility>

// Clockwise quarter turns in the top-down RGB24 output coordinate system.
inline void RotateRgb(std::vector<uint8_t> &pixels, int &width, int &height, int turn,
                      std::vector<uint8_t> &scratch) {
    if (!turn) return;
    scratch.resize(pixels.size());
    const int stride = (turn & 1) ? height : width;
    for (int by = 0; by < height; by += 32)
        for (int bx = 0; bx < width; bx += 32)
            for (int y = by; y < by+32 && y < height; ++y)
                for (int x = bx; x < bx+32 && x < width; ++x) {
                    int dx = turn == 1 ? height-1-y : turn == 2 ? width-1-x : y;
                    int dy = turn == 1 ? x : turn == 2 ? height-1-y : width-1-x;
                    for (int j = 0; j < 3; ++j)
                        scratch[(dy*stride+dx)*3+j] = pixels[(y*width+x)*3+j];
                }
    if (turn & 1) std::swap(width,height);
    pixels.swap(scratch);
}
