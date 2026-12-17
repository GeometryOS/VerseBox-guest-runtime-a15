// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 VerseBox contributors

// CPU pixel conversions used by the API 35 camera provider.
// Kept free of Android headers so the CI host fixture can compile and run it.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace camerapixels {

inline void nv21ToRgba(const uint8_t* source, int width, int height,
                       uint8_t* target, int rowStride) {
    const int chromaBase = width * height;
    for (int row = 0; row < height; ++row) {
        uint8_t* output = target + row * rowStride;
        const int chromaRow = chromaBase + (row >> 1) * width;
        for (int column = 0; column < width; ++column) {
            const int luma = std::max(0, source[row * width + column] - 16);
            const int v = source[chromaRow + (column & ~1)] - 128;
            const int u = source[chromaRow + (column | 1)] - 128;
            const int l = 298 * luma;
            output[column * 4 + 0] = static_cast<uint8_t>(
                std::min(255, std::max(0, (l + 409 * v + 128) >> 8)));
            output[column * 4 + 1] = static_cast<uint8_t>(
                std::min(255, std::max(0, (l - 100 * u - 208 * v + 128) >> 8)));
            output[column * 4 + 2] = static_cast<uint8_t>(
                std::min(255, std::max(0, (l + 516 * u + 128) >> 8)));
            output[column * 4 + 3] = 255;
        }
    }
}

// YCbCr_420_888 three-plane layout: Y, Cb (U), Cr (V).
inline void nv21ToYuvPlanes(const uint8_t* source, int width, int height,
                            uint8_t* y, int yStride, int yPixelStride,
                            uint8_t* cb, int cbStride, int cbPixelStride,
                            uint8_t* cr, int crStride, int crPixelStride) {
    for (int row = 0; row < height; ++row) {
        const uint8_t* line = source + row * width;
        uint8_t* output = y + row * yStride;
        for (int column = 0; column < width; ++column)
            output[column * yPixelStride] = line[column];
    }
    const int chromaBase = width * height;
    for (int row = 0; row < height / 2; ++row) {
        const uint8_t* line = source + chromaBase + row * width;
        uint8_t* outCb = cb + row * cbStride;
        uint8_t* outCr = cr + row * crStride;
        for (int column = 0; column < width / 2; ++column) {
            outCr[column * crPixelStride] = line[column * 2];
            outCb[column * cbPixelStride] = line[column * 2 + 1];
        }
    }
}

}  // namespace camerapixels
