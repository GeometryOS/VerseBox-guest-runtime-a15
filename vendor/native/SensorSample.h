// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 VerseBox contributors
#pragma once

#include <math.h>
#include <cstdint>

namespace a15sensors {

// Type numbers are Android Sensor.TYPE_* from the host wire format.
enum class Format { Invalid, Flush, Scalar, Vec3, Vec4, Rotation, Uncalibrated, Steps };

constexpr Format format(int32_t type) {
    switch (type) {
        case 0: return Format::Flush;
        case 1: case 2: case 3: case 4: case 9: case 10: return Format::Vec3;
        case 5: case 6: case 7: case 8: case 12: case 13: case 18: case 27: return Format::Scalar;
        case 11: case 20: return Format::Rotation;
        case 14: case 16: case 35: return Format::Uncalibrated;
        case 15: return Format::Vec4;
        case 19: return Format::Steps;
        default: return Format::Invalid;
    }
}

struct Sample {
    int64_t timestamp = 0;
    int32_t handle = 0, type = 0, accuracy = 0, count = 0;
    float values[16] = {};

    template<class Stream>
    bool read(Stream& stream) {
        if (!stream.get64(&timestamp) || !stream.get(&handle) || !stream.get(&type) ||
            !stream.get(&accuracy) || !stream.get(&count) || count < 0 || count > 16) return false;
        for (int i = 0; i < count; ++i)
            if (!stream.getFloat(&values[i])) return false;
        return true;
    }

    bool valid() const {
        if (handle <= 0 || timestamp < 0 || count < 0 || count > 16) return false;
        for (int i = 0; i < count; ++i) if (!isfinite(values[i])) return false;
        switch (format(type)) {
            case Format::Flush: return count == 0;
            case Format::Scalar:
                return count >= 1 && (type != 27 || (values[0] >= 0 && values[0] <= 3 &&
                        values[0] == static_cast<int>(values[0])));
            case Format::Steps:
                return count >= 1 && values[0] >= 0 && values[0] < 0x1p63f &&
                        values[0] == static_cast<int64_t>(values[0]);
            case Format::Vec3: return count >= 3;
            case Format::Vec4: return count >= 4;
            case Format::Rotation: return count >= 5;
            case Format::Uncalibrated: return count >= 6;
            default: return false;
        }
    }
};

}  // namespace a15sensors
