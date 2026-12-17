// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 VerseBox contributors

// Host fixture for the API 35 camera provider's NV21 conversion.
#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>

#include "CameraPixels.h"

int main() {
    {
        std::vector<uint8_t> nv21{81, 81, 81, 81, 128, 128};
        std::vector<uint8_t> rgba(2 * 2 * 4, 0);
        camerapixels::nv21ToRgba(nv21.data(), 2, 2, rgba.data(), 2 * 4);
        for (int pixel = 0; pixel < 4; ++pixel) {
            assert(rgba[pixel * 4 + 0] == 76);
            assert(rgba[pixel * 4 + 1] == 76);
            assert(rgba[pixel * 4 + 2] == 76);
            assert(rgba[pixel * 4 + 3] == 255);
        }
    }
    {
        // NV21 V then U; Y=81, V=255, U=128 gives a clipped red.
        std::vector<uint8_t> nv21{81, 81, 81, 81, 255, 128};
        std::vector<uint8_t> rgba(2 * 2 * 4, 0);
        camerapixels::nv21ToRgba(nv21.data(), 2, 2, rgba.data(), 2 * 4);
        assert(rgba[0] == 255 && rgba[1] == 0 && rgba[2] == 76 && rgba[3] == 255);
    }
    {
        const int width = 4, height = 2;
        std::vector<uint8_t> nv21(width * height * 3 / 2, 0);
        for (int i = 0; i < width * height; ++i) nv21[i] = static_cast<uint8_t>(i + 1);
        nv21[width * height + 0] = 17;
        nv21[width * height + 1] = 34;
        nv21[width * height + 2] = 51;
        nv21[width * height + 3] = 68;
        std::vector<uint8_t> y(2 * 6, 0xee);
        std::vector<uint8_t> cb(1 * 4, 0xee);
        std::vector<uint8_t> cr(1 * 4, 0xee);
        camerapixels::nv21ToYuvPlanes(nv21.data(), width, height,
            y.data(), 6, 1, cb.data(), 4, 1, cr.data(), 4, 1);
        assert(y[0] == 1 && y[1] == 2 && y[2] == 3 && y[3] == 4);
        assert(y[4] == 0xee && y[5] == 0xee);
        assert(y[6] == 5 && y[7] == 6 && y[8] == 7 && y[9] == 8);
        assert(cb[0] == 34 && cb[1] == 68 && cb[2] == 0xee && cb[3] == 0xee);
        assert(cr[0] == 17 && cr[1] == 51 && cr[2] == 0xee && cr[3] == 0xee);
    }
    return 0;
}
