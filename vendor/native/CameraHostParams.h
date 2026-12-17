#pragma once
#include <cstdint>
#include <cstdio>
#include <string>

// Pure helpers for the Camera1 parameter string exposed by the host camera bridge.
namespace camerahost {

inline std::string parameterValue(const std::string& parameters, const char* name) {
    const std::string key = std::string(name) + "=";
    size_t start = 0;
    while (start < parameters.size()) {
        size_t end = parameters.find(';', start);
        if (end == std::string::npos) end = parameters.size();
        if (parameters.compare(start, key.size(), key) == 0)
            return parameters.substr(start + key.size(), end - start - key.size());
        start = end + 1;
    }
    return {};
}

inline bool hasToken(const std::string& list, const char* token) {
    size_t start = 0;
    while (start < list.size()) {
        size_t end = list.find(',', start);
        if (end == std::string::npos) end = list.size();
        size_t left = start, right = end;
        while (left < right && (list[left] == ' ' || list[left] == '\t')) ++left;
        while (right > left && (list[right - 1] == ' ' || list[right - 1] == '\t')) --right;
        if (right - left == std::string(token).size() &&
                list.compare(left, right - left, token) == 0)
            return true;
        start = end + 1;
    }
    return false;
}

inline std::string setParameter(const std::string& parameters, const std::string& name,
                                 const std::string& value) {
    std::string result;
    const std::string key = name + "=";
    size_t start = 0;
    while (start < parameters.size()) {
        size_t end = parameters.find(';', start);
        if (end == std::string::npos) end = parameters.size();
        const std::string entry = parameters.substr(start, end - start);
        if (entry.compare(0, key.size(), key) != 0) {
            if (!result.empty()) result += ';';
            result += entry;
        }
        start = end + 1;
    }
    if (!result.empty()) result += ';';
    result += key + value;
    return result;
}

inline bool choosePictureSize(const std::string& values, int32_t maxWidth, int32_t maxHeight,
                              int32_t* width, int32_t* height) {
    int32_t bestWidth = 0, bestHeight = 0;
    int32_t fallbackWidth = 0, fallbackHeight = 0;
    int64_t bestArea = 0, fallbackArea = 0;
    size_t start = 0;
    while (start < values.size()) {
        size_t end = values.find(',', start);
        if (end == std::string::npos) end = values.size();
        int widthValue = 0, heightValue = 0;
        if (std::sscanf(values.substr(start, end - start).c_str(), "%dx%d",
                        &widthValue, &heightValue) == 2 &&
                widthValue > 0 && heightValue > 0 && widthValue >= heightValue &&
                widthValue <= maxWidth && heightValue <= maxHeight) {
            const int64_t area = static_cast<int64_t>(widthValue) * heightValue;
            if (static_cast<int64_t>(widthValue) * 3 == static_cast<int64_t>(heightValue) * 4) {
                if (area > bestArea) { bestArea = area; bestWidth = widthValue; bestHeight = heightValue; }
            } else if (area > fallbackArea) {
                fallbackArea = area; fallbackWidth = widthValue; fallbackHeight = heightValue;
            }
        }
        start = end + 1;
    }
    if (bestWidth != 0) { *width = bestWidth; *height = bestHeight; return true; }
    if (fallbackWidth != 0) { *width = fallbackWidth; *height = fallbackHeight; return true; }
    return false;
}

inline std::string chooseFocusMode(const std::string& focusModes) {
    if (hasToken(focusModes, "continuous-picture")) return "continuous-picture";
    if (hasToken(focusModes, "continuous-video")) return "continuous-video";
    if (hasToken(focusModes, "auto")) return "auto";
    if (hasToken(focusModes, "macro")) return "macro";
    return {};
}

}  // namespace camerahost
