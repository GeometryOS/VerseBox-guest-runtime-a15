// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 VerseBox contributors

// API 35 AIDL camera provider for the instance's host camera socket.
// It registers provider virtual/0, exposes one device per host lens and fills
// preview, YUV and JPEG streams on the CPU. The stream buffers come from the
// camera framework; no guest EGL context is involved.

#include <aidl/android/hardware/camera/common/CameraDeviceStatus.h>
#include <aidl/android/hardware/camera/common/CameraResourceCost.h>
#include <aidl/android/hardware/camera/common/Status.h>
#include <aidl/android/hardware/camera/common/VendorTagSection.h>
#include <aidl/android/hardware/camera/device/BnCameraDevice.h>
#include <aidl/android/hardware/camera/device/BnCameraDeviceSession.h>
#include <aidl/android/hardware/camera/device/BufferCache.h>
#include <aidl/android/hardware/camera/device/BufferStatus.h>
#include <aidl/android/hardware/camera/device/CameraBlob.h>
#include <aidl/android/hardware/camera/device/CameraBlobId.h>
#include <aidl/android/hardware/camera/device/CameraMetadata.h>
#include <aidl/android/hardware/camera/device/CameraOfflineSessionInfo.h>
#include <aidl/android/hardware/camera/device/CaptureRequest.h>
#include <aidl/android/hardware/camera/device/CaptureResult.h>
#include <aidl/android/hardware/camera/device/ConfigureStreamsRet.h>
#include <aidl/android/hardware/camera/device/ErrorCode.h>
#include <aidl/android/hardware/camera/device/ErrorMsg.h>
#include <aidl/android/hardware/camera/device/HalStream.h>
#include <aidl/android/hardware/camera/device/ICameraDeviceCallback.h>
#include <aidl/android/hardware/camera/device/ICameraOfflineSession.h>
#include <aidl/android/hardware/camera/device/NotifyMsg.h>
#include <aidl/android/hardware/camera/device/RequestTemplate.h>
#include <aidl/android/hardware/camera/device/ShutterMsg.h>
#include <aidl/android/hardware/camera/device/Stream.h>
#include <aidl/android/hardware/camera/device/StreamBuffer.h>
#include <aidl/android/hardware/camera/device/StreamConfiguration.h>
#include <aidl/android/hardware/camera/device/StreamType.h>
#include <aidl/android/hardware/camera/provider/BnCameraProvider.h>
#include <aidl/android/hardware/camera/provider/ICameraProviderCallback.h>
#include <aidl/android/hardware/common/NativeHandle.h>
#include <aidl/android/hardware/common/fmq/MQDescriptor.h>
#include <aidl/android/hardware/common/fmq/SynchronizedReadWrite.h>
#include <aidl/android/hardware/graphics/common/BufferUsage.h>
#include <aidl/android/hardware/graphics/common/Dataspace.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/binder_stability.h>
#include <android/hardware_buffer.h>
#include <cutils/native_handle.h>
#include <fmq/AidlMessageQueue.h>
#include <system/camera_metadata.h>

#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "CameraHostParams.h"
#include "CameraPixels.h"
#include "HostDeviceTransport.h"

// Platform libnativewindow exports this AIDL-era import API; the NDK header
// does not declare it. Method 3 is GraphicBuffer::CLONE_HANDLE.
extern "C" int AHardwareBuffer_createFromHandle(
        const AHardwareBuffer_Desc* desc, const native_handle_t* handle,
        int32_t method, AHardwareBuffer** outBuffer);

namespace {

using aidl::android::hardware::camera::common::CameraDeviceStatus;
using aidl::android::hardware::camera::common::CameraResourceCost;
using aidl::android::hardware::camera::common::Status;
using aidl::android::hardware::camera::common::VendorTagSection;
using aidl::android::hardware::camera::device::BufferCache;
using aidl::android::hardware::camera::device::BufferStatus;
using aidl::android::hardware::camera::device::CameraBlob;
using aidl::android::hardware::camera::device::CameraBlobId;
using aidl::android::hardware::camera::device::CameraMetadata;
using aidl::android::hardware::camera::device::CaptureRequest;
using aidl::android::hardware::camera::device::CaptureResult;
using aidl::android::hardware::camera::device::ErrorCode;
using aidl::android::hardware::camera::device::ErrorMsg;
using aidl::android::hardware::camera::device::HalStream;
using aidl::android::hardware::camera::device::ICameraDeviceCallback;
using aidl::android::hardware::camera::device::NotifyMsg;
using aidl::android::hardware::camera::device::RequestTemplate;
using aidl::android::hardware::camera::device::ShutterMsg;
using aidl::android::hardware::camera::device::Stream;
using aidl::android::hardware::camera::device::StreamBuffer;
using aidl::android::hardware::camera::device::StreamConfiguration;
using aidl::android::hardware::camera::device::StreamType;
using aidl::android::hardware::camera::provider::ICameraProviderCallback;
using aidl::android::hardware::common::NativeHandle;
using aidl::android::hardware::graphics::common::BufferUsage;
using aidl::android::hardware::graphics::common::Dataspace;
using aidl::android::hardware::graphics::common::PixelFormat;

constexpr int32_t kPreviewWidth = 640;
constexpr int32_t kPreviewHeight = 480;
constexpr int32_t kMaxPictureWidth = 1920;
constexpr int32_t kMaxPictureHeight = 1440;
constexpr int32_t kMaxBuffers = 4;
constexpr int32_t kMaxJpegSize = 8 * 1024 * 1024;
constexpr int32_t kFps = 30;
constexpr int64_t kFrameDurationNs = 1000000000LL / kFps;
constexpr int32_t kQueueSize = 64 * 1024;
constexpr uint32_t kCameraMagic = 0x41313043;

struct HostCameraCaps {
    int32_t pictureWidth = kPreviewWidth;
    int32_t pictureHeight = kPreviewHeight;
    int32_t jpegMaxSize = kMaxJpegSize;
    std::string focusMode;
};

ndk::ScopedAStatus cameraStatus(Status status) {
    return ndk::ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(status));
}

void logLine(const char* format, ...) {
    va_list arguments;
    va_start(arguments, format);
    std::vfprintf(stderr, format, arguments);
    va_end(arguments);
    std::fputc('\n', stderr);
    std::fflush(stderr);
}

class MetadataBuilder {
  public:
    MetadataBuilder() : metadata_(allocate_camera_metadata(128, 8192)) {}
    ~MetadataBuilder() {
        if (metadata_ != nullptr) free_camera_metadata(metadata_);
    }
    MetadataBuilder(const MetadataBuilder&) = delete;
    MetadataBuilder& operator=(const MetadataBuilder&) = delete;

    template <typename T>
    bool set(uint32_t tag, const T& value) {
        return add(tag, &value, 1);
    }
    template <typename T>
    bool setList(uint32_t tag, std::initializer_list<T> values) {
        return add(tag, values.begin(), values.size());
    }
    template <typename T>
    bool setVector(uint32_t tag, const std::vector<T>& values) {
        return add(tag, values.data(), values.size());
    }
    bool add(uint32_t tag, const void* data, size_t count) {
        if (metadata_ == nullptr) return false;
        if (add_camera_metadata_entry(metadata_, tag, data, count) != 0) {
            logLine("a15_camera_metadata_failed tag=%u count=%zu", tag, count);
            return false;
        }
        if (tag != ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS) {
            bool seen = false;
            for (uint32_t existing : tags_) if (existing == tag) seen = true;
            if (!seen) tags_.push_back(tag);
        }
        return true;
    }
    const std::vector<uint32_t>& tags() const { return tags_; }
    std::vector<uint8_t> bytes() const {
        if (metadata_ == nullptr) return {};
        const uint8_t* begin = reinterpret_cast<const uint8_t*>(metadata_);
        return std::vector<uint8_t>(begin, begin + get_camera_metadata_size(metadata_));
    }

  private:
    camera_metadata_t* metadata_;
    std::vector<uint32_t> tags_;
};

std::vector<int32_t> requestKeys() {
    return {
        ANDROID_COLOR_CORRECTION_ABERRATION_MODE,
        ANDROID_CONTROL_CAPTURE_INTENT,
        ANDROID_CONTROL_AE_MODE,
        ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION,
        ANDROID_CONTROL_AE_TARGET_FPS_RANGE,
        ANDROID_CONTROL_AE_ANTIBANDING_MODE,
        ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER,
        ANDROID_CONTROL_AF_TRIGGER,
        ANDROID_CONTROL_AF_MODE,
        ANDROID_CONTROL_AWB_MODE,
        ANDROID_SCALER_CROP_REGION,
        ANDROID_CONTROL_EFFECT_MODE,
        ANDROID_CONTROL_MODE,
        ANDROID_CONTROL_SCENE_MODE,
        ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
        ANDROID_CONTROL_ZOOM_RATIO,
        ANDROID_FLASH_MODE,
        ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES,
        ANDROID_JPEG_ORIENTATION,
        ANDROID_JPEG_QUALITY,
        ANDROID_JPEG_THUMBNAIL_QUALITY,
        ANDROID_JPEG_THUMBNAIL_SIZE,
        ANDROID_NOISE_REDUCTION_MODE,
        ANDROID_STATISTICS_FACE_DETECT_MODE,
    };
}

std::vector<int32_t> resultKeys() {
    return {
        ANDROID_COLOR_CORRECTION_ABERRATION_MODE,
        ANDROID_CONTROL_AE_ANTIBANDING_MODE,
        ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION,
        ANDROID_CONTROL_AE_LOCK,
        ANDROID_CONTROL_AE_MODE,
        ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER,
        ANDROID_CONTROL_AE_STATE,
        ANDROID_CONTROL_AE_TARGET_FPS_RANGE,
        ANDROID_CONTROL_AF_MODE,
        ANDROID_CONTROL_AF_STATE,
        ANDROID_CONTROL_AF_TRIGGER,
        ANDROID_CONTROL_AWB_LOCK,
        ANDROID_CONTROL_AWB_MODE,
        ANDROID_CONTROL_AWB_STATE,
        ANDROID_CONTROL_CAPTURE_INTENT,
        ANDROID_CONTROL_EFFECT_MODE,
        ANDROID_CONTROL_MODE,
        ANDROID_CONTROL_SCENE_MODE,
        ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
        ANDROID_STATISTICS_FACE_DETECT_MODE,
        ANDROID_FLASH_MODE,
        ANDROID_FLASH_STATE,
        ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES,
        ANDROID_JPEG_QUALITY,
        ANDROID_JPEG_THUMBNAIL_QUALITY,
        ANDROID_LENS_FOCAL_LENGTH,
        ANDROID_LENS_OPTICAL_STABILIZATION_MODE,
        ANDROID_NOISE_REDUCTION_MODE,
        ANDROID_REQUEST_PIPELINE_DEPTH,
        ANDROID_SENSOR_TIMESTAMP,
        ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE,
        ANDROID_STATISTICS_LENS_SHADING_MAP_MODE,
        ANDROID_STATISTICS_SCENE_FLICKER,
    };
}

std::vector<uint8_t> buildCharacteristics(int hostId, int facing, int orientation,
                                          const HostCameraCaps& caps) {
    MetadataBuilder builder;
    const int32_t activeWidth = caps.pictureWidth;
    const int32_t activeHeight = caps.pictureHeight;
    builder.set<uint8_t>(ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL,
                         ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LEGACY);
    builder.set<int32_t>(ANDROID_INFO_DEVICE_ID, hostId);
    builder.set<uint8_t>(ANDROID_FLASH_INFO_AVAILABLE,
                         ANDROID_FLASH_INFO_AVAILABLE_FALSE);
    builder.set<uint8_t>(ANDROID_LENS_FACING,
                         facing == 1 ? ANDROID_LENS_FACING_FRONT : ANDROID_LENS_FACING_BACK);
    builder.setList<float>(ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, {4.0f});
    builder.setList<float>(ANDROID_LENS_INFO_AVAILABLE_APERTURES, {2.0f});
    builder.set<float>(ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE, 0.0f);
    builder.set<uint8_t>(ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION,
                         ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED);
    builder.set<uint8_t>(ANDROID_SENSOR_READOUT_TIMESTAMP,
                         ANDROID_SENSOR_READOUT_TIMESTAMP_NOT_SUPPORTED);
    builder.set<uint8_t>(ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE,
                         ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME);
    builder.set<int32_t>(ANDROID_SENSOR_ORIENTATION, orientation);
    builder.setList<int32_t>(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE,
                             {0, 0, activeWidth, activeHeight});
    builder.setList<int32_t>(ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE, {activeWidth, activeHeight});
    builder.setList<float>(ANDROID_SENSOR_INFO_PHYSICAL_SIZE, {3.84f, 2.88f});
    builder.setList<int64_t>(ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE,
                             {1000000LL, 100000000LL});
    builder.setList<int32_t>(ANDROID_SENSOR_INFO_SENSITIVITY_RANGE, {100, 800});
    builder.set<int64_t>(ANDROID_SENSOR_INFO_MAX_FRAME_DURATION, 1000000000LL / 15);
    builder.set<int32_t>(ANDROID_SENSOR_MAX_ANALOG_SENSITIVITY, 800);
    builder.set<uint8_t>(ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT,
                         ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_RGGB);
    builder.setList<int32_t>(ANDROID_SENSOR_AVAILABLE_TEST_PATTERN_MODES,
                             {ANDROID_SENSOR_TEST_PATTERN_MODE_OFF});
    builder.setList<uint8_t>(ANDROID_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES,
                             {ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF});
    builder.setList<uint8_t>(ANDROID_CONTROL_AVAILABLE_MODES,
                             {ANDROID_CONTROL_MODE_AUTO});
    builder.setList<uint8_t>(ANDROID_CONTROL_AF_AVAILABLE_MODES,
                             {ANDROID_CONTROL_AF_MODE_OFF});
    builder.setList<uint8_t>(ANDROID_CONTROL_AVAILABLE_SCENE_MODES,
                             {ANDROID_CONTROL_SCENE_MODE_DISABLED});
    builder.setList<uint8_t>(ANDROID_CONTROL_AVAILABLE_EFFECTS,
                             {ANDROID_CONTROL_EFFECT_MODE_OFF});
    builder.setList<uint8_t>(ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES,
                             {ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF});
    builder.setList<uint8_t>(ANDROID_CONTROL_AWB_AVAILABLE_MODES,
                             {ANDROID_CONTROL_AWB_MODE_AUTO});
    builder.setList<uint8_t>(ANDROID_CONTROL_AE_AVAILABLE_MODES,
                             {ANDROID_CONTROL_AE_MODE_ON});
    builder.setList<uint8_t>(ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES,
                             {ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO});
    builder.setList<int32_t>(ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES,
                             {15, kFps});
    builder.setList<int32_t>(ANDROID_CONTROL_AE_COMPENSATION_RANGE, {0, 0});
    camera_metadata_rational_t compensation{0, 1};
    builder.set<camera_metadata_rational_t>(ANDROID_CONTROL_AE_COMPENSATION_STEP,
                                            compensation);
    builder.set<uint8_t>(ANDROID_CONTROL_AE_LOCK_AVAILABLE,
                         ANDROID_CONTROL_AE_LOCK_AVAILABLE_FALSE);
    builder.set<uint8_t>(ANDROID_CONTROL_AWB_LOCK_AVAILABLE,
                         ANDROID_CONTROL_AWB_LOCK_AVAILABLE_FALSE);
    builder.setList<int32_t>(ANDROID_CONTROL_MAX_REGIONS, {0, 0, 0});
    builder.setList<float>(ANDROID_CONTROL_ZOOM_RATIO_RANGE, {1.0f, 1.0f});
    builder.set<uint8_t>(ANDROID_SCALER_CROPPING_TYPE,
                         ANDROID_SCALER_CROPPING_TYPE_CENTER_ONLY);
    builder.set<float>(ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, 1.0f);

    const PixelFormat previewFormats[] = {
        PixelFormat::IMPLEMENTATION_DEFINED,
        PixelFormat::YCBCR_420_888,
    };
    std::vector<int32_t> configurations;
    std::vector<int64_t> durations;
    for (PixelFormat format : previewFormats) {
        configurations.insert(configurations.end(), {
            static_cast<int32_t>(format), kPreviewWidth, kPreviewHeight, 0});
        durations.insert(durations.end(), {
            static_cast<int64_t>(format), kPreviewWidth, kPreviewHeight, kFrameDurationNs});
    }
    configurations.insert(configurations.end(), {
        static_cast<int32_t>(PixelFormat::BLOB), activeWidth, activeHeight, 0});
    durations.insert(durations.end(), {
        static_cast<int64_t>(PixelFormat::BLOB), activeWidth, activeHeight, kFrameDurationNs});
    builder.setVector<int32_t>(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS,
                               configurations);
    builder.setVector<int64_t>(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS,
                               durations);
    builder.setVector<int64_t>(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS,
                               durations);
    builder.setList<int64_t>(ANDROID_SCALER_AVAILABLE_STREAM_USE_CASES,
                             {ANDROID_SCALER_AVAILABLE_STREAM_USE_CASES_DEFAULT,
                              ANDROID_SCALER_AVAILABLE_STREAM_USE_CASES_PREVIEW,
                              ANDROID_SCALER_AVAILABLE_STREAM_USE_CASES_STILL_CAPTURE,
                              ANDROID_SCALER_AVAILABLE_STREAM_USE_CASES_VIDEO_RECORD});
    builder.setList<int32_t>(ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, {0, 0});
    builder.set<int32_t>(ANDROID_JPEG_MAX_SIZE, caps.jpegMaxSize);
    builder.setList<uint8_t>(ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES,
                             {ANDROID_STATISTICS_FACE_DETECT_MODE_OFF});
    builder.set<int32_t>(ANDROID_STATISTICS_INFO_MAX_FACE_COUNT, 0);
    builder.setList<uint8_t>(ANDROID_STATISTICS_INFO_AVAILABLE_HOT_PIXEL_MAP_MODES,
                             {ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE_OFF});
    builder.setList<uint8_t>(ANDROID_STATISTICS_INFO_AVAILABLE_LENS_SHADING_MAP_MODES,
                             {ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF});
    builder.setList<uint8_t>(ANDROID_STATISTICS_INFO_AVAILABLE_OIS_DATA_MODES,
                             {ANDROID_STATISTICS_OIS_DATA_MODE_OFF});
    builder.setList<uint8_t>(ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES,
                             {ANDROID_NOISE_REDUCTION_MODE_OFF});
    builder.setList<uint8_t>(ANDROID_REQUEST_AVAILABLE_CAPABILITIES,
                             {ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE});
    builder.setVector<int32_t>(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS, requestKeys());
    builder.setVector<int32_t>(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, resultKeys());
    builder.set<uint8_t>(ANDROID_REQUEST_PIPELINE_DEPTH, 2);
    builder.set<int32_t>(ANDROID_REQUEST_PARTIAL_RESULT_COUNT, 1);
    builder.setList<int32_t>(ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS, {0, 3, 1});
    builder.set<int32_t>(ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS, 0);
    builder.set<int32_t>(ANDROID_SYNC_MAX_LATENCY, ANDROID_SYNC_MAX_LATENCY_UNKNOWN);
    builder.setVector<int32_t>(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS,
                               std::vector<int32_t>(builder.tags().begin(), builder.tags().end()));
    return builder.bytes();
}

struct Settings {
    uint8_t captureIntent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
    uint8_t aePrecaptureTrigger = ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE;
    int32_t jpegQuality = 90;
    int32_t jpegOrientation = 0;
    int32_t fpsRange[2] = {15, kFps};
};

const camera_metadata_t* metadataOf(const CameraMetadata& metadata) {
    if (metadata.metadata.empty()) return nullptr;
    return reinterpret_cast<const camera_metadata_t*>(metadata.metadata.data());
}

bool getByte(const camera_metadata_t* metadata, uint32_t tag, uint8_t* value) {
    camera_metadata_ro_entry_t entry{};
    if (metadata == nullptr || find_camera_metadata_ro_entry(metadata, tag, &entry) != 0 ||
            entry.count == 0) return false;
    *value = entry.data.u8[0];
    return true;
}

bool getInt(const camera_metadata_t* metadata, uint32_t tag, int32_t* value) {
    camera_metadata_ro_entry_t entry{};
    if (metadata == nullptr || find_camera_metadata_ro_entry(metadata, tag, &entry) != 0 ||
            entry.count == 0) return false;
    *value = entry.data.i32[0];
    return true;
}

bool getInts(const camera_metadata_t* metadata, uint32_t tag, int32_t* values, size_t count) {
    camera_metadata_ro_entry_t entry{};
    if (metadata == nullptr || find_camera_metadata_ro_entry(metadata, tag, &entry) != 0 ||
            entry.count != count) return false;
    std::memcpy(values, entry.data.i32, count * sizeof(int32_t));
    return true;
}

Settings parseSettings(const CameraMetadata& metadata, const Settings& previous) {
    Settings settings = previous;
    const camera_metadata_t* raw = metadataOf(metadata);
    if (raw == nullptr) return settings;
    getByte(raw, ANDROID_CONTROL_CAPTURE_INTENT, &settings.captureIntent);
    getByte(raw, ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, &settings.aePrecaptureTrigger);
    getInt(raw, ANDROID_JPEG_QUALITY, &settings.jpegQuality);
    getInt(raw, ANDROID_JPEG_ORIENTATION, &settings.jpegOrientation);
    getInts(raw, ANDROID_CONTROL_AE_TARGET_FPS_RANGE, settings.fpsRange, 2);
    if (settings.jpegQuality < 1 || settings.jpegQuality > 100) settings.jpegQuality = 90;
    if (settings.fpsRange[0] <= 0 || settings.fpsRange[1] < settings.fpsRange[0]) {
        settings.fpsRange[0] = 15;
        settings.fpsRange[1] = kFps;
    }
    return settings;
}

std::vector<uint8_t> buildRequestTemplate(RequestTemplate type, const HostCameraCaps& caps) {
    uint8_t intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
    switch (type) {
        case RequestTemplate::PREVIEW: intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW; break;
        case RequestTemplate::STILL_CAPTURE: intent = ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE; break;
        case RequestTemplate::VIDEO_RECORD: intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD; break;
        case RequestTemplate::VIDEO_SNAPSHOT: intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT; break;
        case RequestTemplate::ZERO_SHUTTER_LAG: intent = ANDROID_CONTROL_CAPTURE_INTENT_ZERO_SHUTTER_LAG; break;
        case RequestTemplate::MANUAL: intent = ANDROID_CONTROL_CAPTURE_INTENT_MANUAL; break;
        default: return {};
    }
    MetadataBuilder builder;
    builder.set<uint8_t>(ANDROID_COLOR_CORRECTION_ABERRATION_MODE,
                         ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF);
    builder.set<uint8_t>(ANDROID_CONTROL_CAPTURE_INTENT, intent);
    builder.set<uint8_t>(ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_AUTO);
    builder.set<uint8_t>(ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_ON);
    builder.set<int32_t>(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, 0);
    builder.setList<int32_t>(ANDROID_CONTROL_AE_TARGET_FPS_RANGE, {15, kFps});
    builder.set<uint8_t>(ANDROID_CONTROL_AE_ANTIBANDING_MODE,
                         ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO);
    builder.set<uint8_t>(ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER,
                         ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE);
    builder.set<uint8_t>(ANDROID_CONTROL_AF_MODE, ANDROID_CONTROL_AF_MODE_OFF);
    builder.set<uint8_t>(ANDROID_CONTROL_AF_TRIGGER, ANDROID_CONTROL_AF_TRIGGER_IDLE);
    builder.set<uint8_t>(ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AWB_MODE_AUTO);
    builder.set<uint8_t>(ANDROID_CONTROL_EFFECT_MODE, ANDROID_CONTROL_EFFECT_MODE_OFF);
    builder.set<uint8_t>(ANDROID_CONTROL_SCENE_MODE, ANDROID_CONTROL_SCENE_MODE_DISABLED);
    builder.set<uint8_t>(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
                         ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF);
    builder.set<float>(ANDROID_CONTROL_ZOOM_RATIO, 1.0f);
    builder.set<uint8_t>(ANDROID_FLASH_MODE, ANDROID_FLASH_MODE_OFF);
    builder.setList<int32_t>(ANDROID_SCALER_CROP_REGION,
                             {0, 0, caps.pictureWidth, caps.pictureHeight});
    builder.set<int32_t>(ANDROID_JPEG_QUALITY, 90);
    builder.set<int32_t>(ANDROID_JPEG_ORIENTATION, 0);
    builder.setList<int32_t>(ANDROID_JPEG_THUMBNAIL_SIZE, {0, 0});
    builder.set<int32_t>(ANDROID_JPEG_THUMBNAIL_QUALITY, 90);
    builder.setList<int32_t>(ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, {0, 0});
    builder.set<uint8_t>(ANDROID_NOISE_REDUCTION_MODE, ANDROID_NOISE_REDUCTION_MODE_OFF);
    builder.set<uint8_t>(ANDROID_STATISTICS_FACE_DETECT_MODE,
                         ANDROID_STATISTICS_FACE_DETECT_MODE_OFF);
    return builder.bytes();
}

std::vector<uint8_t> buildResultMetadata(int64_t timestamp, const Settings& settings,
                                        const HostCameraCaps& caps) {
    MetadataBuilder builder;
    builder.set<uint8_t>(ANDROID_COLOR_CORRECTION_ABERRATION_MODE,
                         ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF);
    builder.set<uint8_t>(ANDROID_CONTROL_AE_ANTIBANDING_MODE,
                         ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF);
    builder.set<int32_t>(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, 0);
    builder.set<uint8_t>(ANDROID_CONTROL_AE_LOCK, ANDROID_CONTROL_AE_LOCK_OFF);
    builder.set<uint8_t>(ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_ON);
    builder.set<uint8_t>(ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER,
                         settings.aePrecaptureTrigger == ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_CANCEL
                             ? ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_CANCEL
                             : ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE);
    builder.set<uint8_t>(ANDROID_CONTROL_AE_STATE, ANDROID_CONTROL_AE_STATE_INACTIVE);
    builder.setList<int32_t>(ANDROID_CONTROL_AE_TARGET_FPS_RANGE,
                             {settings.fpsRange[0], settings.fpsRange[1]});
    builder.set<uint8_t>(ANDROID_CONTROL_AF_MODE, ANDROID_CONTROL_AF_MODE_OFF);
    builder.set<uint8_t>(ANDROID_CONTROL_AF_STATE, ANDROID_CONTROL_AF_STATE_INACTIVE);
    builder.set<uint8_t>(ANDROID_CONTROL_AF_TRIGGER, ANDROID_CONTROL_AF_TRIGGER_IDLE);
    builder.set<uint8_t>(ANDROID_CONTROL_AWB_LOCK, ANDROID_CONTROL_AWB_LOCK_OFF);
    builder.set<uint8_t>(ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AWB_MODE_AUTO);
    builder.set<uint8_t>(ANDROID_CONTROL_AWB_STATE, ANDROID_CONTROL_AWB_STATE_INACTIVE);
    builder.set<uint8_t>(ANDROID_CONTROL_CAPTURE_INTENT, settings.captureIntent);
    builder.set<uint8_t>(ANDROID_CONTROL_EFFECT_MODE, ANDROID_CONTROL_EFFECT_MODE_OFF);
    builder.set<uint8_t>(ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_AUTO);
    builder.set<uint8_t>(ANDROID_CONTROL_SCENE_MODE, ANDROID_CONTROL_SCENE_MODE_DISABLED);
    builder.set<uint8_t>(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
                         ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF);
    builder.set<uint8_t>(ANDROID_STATISTICS_FACE_DETECT_MODE,
                         ANDROID_STATISTICS_FACE_DETECT_MODE_OFF);
    builder.set<uint8_t>(ANDROID_FLASH_MODE, ANDROID_FLASH_MODE_OFF);
    builder.set<uint8_t>(ANDROID_FLASH_STATE, ANDROID_FLASH_STATE_UNAVAILABLE);
    builder.setList<int32_t>(ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, {0, 0});
    builder.set<int32_t>(ANDROID_JPEG_QUALITY, settings.jpegQuality);
    builder.set<int32_t>(ANDROID_JPEG_THUMBNAIL_QUALITY, 90);
    builder.set<float>(ANDROID_LENS_FOCAL_LENGTH, 4.0f);
    builder.set<uint8_t>(ANDROID_LENS_OPTICAL_STABILIZATION_MODE,
                         ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF);
    builder.set<uint8_t>(ANDROID_NOISE_REDUCTION_MODE, ANDROID_NOISE_REDUCTION_MODE_OFF);
    builder.set<uint8_t>(ANDROID_REQUEST_PIPELINE_DEPTH, 2);
    builder.set<int64_t>(ANDROID_SENSOR_TIMESTAMP, timestamp);
    builder.setList<int32_t>(ANDROID_SCALER_CROP_REGION,
                             {0, 0, caps.pictureWidth, caps.pictureHeight});
    builder.set<uint8_t>(ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE,
                         ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE_OFF);
    builder.set<uint8_t>(ANDROID_STATISTICS_LENS_SHADING_MAP_MODE,
                         ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF);
    builder.set<uint8_t>(ANDROID_STATISTICS_SCENE_FLICKER,
                         ANDROID_STATISTICS_SCENE_FLICKER_NONE);
    return builder.bytes();
}

uint32_t ahbFormat(PixelFormat format) {
    switch (format) {
        case PixelFormat::RGBA_8888: return AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        case PixelFormat::YCBCR_420_888: return AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420;
        case PixelFormat::BLOB: return AHARDWAREBUFFER_FORMAT_BLOB;
        default: return 0;
    }
}

bool supportedStream(const Stream& stream, const HostCameraCaps& caps) {
    if (stream.streamType != StreamType::OUTPUT) return false;
    if (stream.format == PixelFormat::BLOB)
        return stream.width == caps.pictureWidth && stream.height == caps.pictureHeight;
    if (stream.width != kPreviewWidth || stream.height != kPreviewHeight) return false;
    return stream.format == PixelFormat::IMPLEMENTATION_DEFINED ||
           stream.format == PixelFormat::YCBCR_420_888 ||
           stream.format == PixelFormat::RGBA_8888;
}

bool supportedConfiguration(const StreamConfiguration& configuration, const HostCameraCaps& caps) {
    if (configuration.streams.empty() || configuration.streams.size() > 4) return false;
    for (const Stream& stream : configuration.streams) {
        if (!supportedStream(stream, caps)) return false;
    }
    return true;
}

struct StreamState {
    Stream config;
    PixelFormat format = PixelFormat::IMPLEMENTATION_DEFINED;
    std::mutex lock;
    std::map<int64_t, AHardwareBuffer*> buffers;

    ~StreamState() { release(); }
    void release() {
        std::lock_guard<std::mutex> guard(lock);
        for (auto& item : buffers) {
            if (item.second != nullptr) AHardwareBuffer_release(item.second);
        }
        buffers.clear();
    }
    AHardwareBuffer* import(const StreamBuffer& buffer) {
        std::lock_guard<std::mutex> guard(lock);
        auto found = buffers.find(buffer.bufferId);
        if (found != buffers.end()) return found->second;
        if (buffer.buffer.fds.empty()) return nullptr;
        native_handle_t* handle = native_handle_create(
            static_cast<int>(buffer.buffer.fds.size()),
            static_cast<int>(buffer.buffer.ints.size()));
        if (handle == nullptr) return nullptr;
        for (size_t i = 0; i < buffer.buffer.fds.size(); ++i)
            handle->data[i] = dup(buffer.buffer.fds[i].get());
        for (size_t i = 0; i < buffer.buffer.ints.size(); ++i)
            handle->data[handle->numFds + i] = buffer.buffer.ints[i];

        AHardwareBuffer_Desc desc{};
        desc.layers = 1;
        desc.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                     AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
        if (format == PixelFormat::BLOB) {
            desc.width = static_cast<uint32_t>(config.bufferSize);
            desc.height = 1;
            desc.stride = static_cast<uint32_t>(config.bufferSize);
        } else {
            desc.width = static_cast<uint32_t>(config.width);
            desc.height = static_cast<uint32_t>(config.height);
            desc.stride = static_cast<uint32_t>(config.width);
        }
        desc.format = ahbFormat(format);
        AHardwareBuffer* imported = nullptr;
        int status = AHardwareBuffer_createFromHandle(
            &desc, handle, 3 /* CLONE_HANDLE */, &imported);
        native_handle_close(handle);
        native_handle_delete(handle);
        if (status != 0 || imported == nullptr) {
            logLine("a15_camera_buffer_import_failed stream=%d buffer=%lld status=%d format=%u",
                    config.id, static_cast<long long>(buffer.bufferId), status,
                    static_cast<unsigned>(format));
            return nullptr;
        }
        buffers.emplace(buffer.bufferId, imported);
        return imported;
    }
    void remove(int64_t bufferId) {
        std::lock_guard<std::mutex> guard(lock);
        auto found = buffers.find(bufferId);
        if (found != buffers.end()) {
            AHardwareBuffer_release(found->second);
            buffers.erase(found);
        }
    }
};

bool waitFence(const NativeHandle& fence, int timeoutMs) {
    if (fence.fds.empty()) return true;
    int fd = fence.fds[0].get();
    if (fd < 0) return true;
    pollfd item{fd, POLLIN, 0};
    int result = 0;
    do {
        result = poll(&item, 1, timeoutMs);
    } while (result < 0 && errno == EINTR);
    return result > 0;
}

struct LockResult {
    int firstStatus = 0;
    int lastStatus = 0;
    uint32_t planeCount = 0;
    bool usedFallback = false;
};

bool lockPlanesForWrite(AHardwareBuffer* buffer, AHardwareBuffer_Planes* planes,
                        LockResult* result) {
    result->firstStatus = AHardwareBuffer_lockPlanes(
        buffer, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, planes);
    result->lastStatus = result->firstStatus;
    if (result->firstStatus == 0) {
        result->planeCount = planes->planeCount;
        return true;
    }
    result->usedFallback = true;
    result->lastStatus = AHardwareBuffer_lockPlanes(
        buffer, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,
        -1, nullptr, planes);
    if (result->lastStatus == 0) {
        result->planeCount = planes->planeCount;
        return true;
    }
    result->planeCount = 0;
    return false;
}

bool writeYuv(AHardwareBuffer* buffer, const std::vector<uint8_t>& nv21,
              int width, int height, LockResult* result) {
    AHardwareBuffer_Planes planes{};
    if (!lockPlanesForWrite(buffer, &planes, result)) return false;
    if (planes.planeCount < 1) {
        AHardwareBuffer_unlock(buffer, nullptr);
        return false;
    }
    if (planes.planeCount >= 3) {
        camerapixels::nv21ToYuvPlanes(nv21.data(), width, height,
            static_cast<uint8_t*>(planes.planes[0].data),
            static_cast<int>(planes.planes[0].rowStride),
            static_cast<int>(planes.planes[0].pixelStride),
            static_cast<uint8_t*>(planes.planes[1].data),
            static_cast<int>(planes.planes[1].rowStride),
            static_cast<int>(planes.planes[1].pixelStride),
            static_cast<uint8_t*>(planes.planes[2].data),
            static_cast<int>(planes.planes[2].rowStride),
            static_cast<int>(planes.planes[2].pixelStride));
    } else {
        uint8_t* y = static_cast<uint8_t*>(planes.planes[0].data);
        for (int row = 0; row < height; ++row) {
            const uint8_t* line = nv21.data() + row * width;
            uint8_t* out = y + row * planes.planes[0].rowStride;
            for (int column = 0; column < width; ++column)
                out[column * planes.planes[0].pixelStride] = line[column];
        }
        if (planes.planeCount == 2) {
            const int chromaBase = width * height;
            uint8_t* chroma = static_cast<uint8_t*>(planes.planes[1].data);
            for (int row = 0; row < height / 2; ++row) {
                const uint8_t* source = nv21.data() + chromaBase + row * width;
                uint8_t* out = chroma + row * planes.planes[1].rowStride;
                if (planes.planes[1].pixelStride == 2) {
                    for (int column = 0; column < width / 2; ++column) {
                        out[column * 2] = source[column * 2 + 1];
                        out[column * 2 + 1] = source[column * 2];
                    }
                } else {
                    for (int column = 0; column < width / 2; ++column) {
                        out[column] = source[column * 2 + 1];
                        out[width / 2 + column] = source[column * 2];
                    }
                }
            }
        }
    }
    AHardwareBuffer_unlock(buffer, nullptr);
    return true;
}

bool writeRgba(AHardwareBuffer* buffer, const std::vector<uint8_t>& nv21,
               int width, int height, LockResult* result) {
    AHardwareBuffer_Planes planes{};
    if (!lockPlanesForWrite(buffer, &planes, result)) return false;
    if (planes.planeCount < 1) {
        AHardwareBuffer_unlock(buffer, nullptr);
        return false;
    }
    camerapixels::nv21ToRgba(nv21.data(), width, height,
                             static_cast<uint8_t*>(planes.planes[0].data),
                             static_cast<int>(planes.planes[0].rowStride));
    AHardwareBuffer_unlock(buffer, nullptr);
    return true;
}

bool writeJpeg(AHardwareBuffer* buffer, const std::vector<uint8_t>& jpeg,
               int32_t bufferSize, LockResult* result) {
    if (static_cast<int32_t>(jpeg.size()) + static_cast<int32_t>(sizeof(CameraBlob)) > bufferSize)
        return false;
    AHardwareBuffer_Planes planes{};
    if (!lockPlanesForWrite(buffer, &planes, result)) return false;
    if (planes.planeCount < 1) {
        AHardwareBuffer_unlock(buffer, nullptr);
        return false;
    }
    uint8_t* target = static_cast<uint8_t*>(planes.planes[0].data);
    std::memcpy(target, jpeg.data(), jpeg.size());
    CameraBlob blob{};
    blob.blobId = CameraBlobId::JPEG;
    blob.blobSizeBytes = static_cast<int32_t>(jpeg.size());
    std::memcpy(target + bufferSize - sizeof(CameraBlob), &blob, sizeof(CameraBlob));
    AHardwareBuffer_unlock(buffer, nullptr);
    return true;
}

class HostCamera {
  public:
    HostCamera() : control_("camera", kCameraMagic, 2),
                   events_("camera", kCameraMagic, 3, true) {}
    ~HostCamera() { close(); }
    HostCamera(const HostCamera&) = delete;
    HostCamera& operator=(const HostCamera&) = delete;

    bool open(int cameraId, const HostCameraCaps& caps) {
        cameraId_ = cameraId;
        hasFocusMode_ = !caps.focusMode.empty();
        rotation_ = -1;
        int32_t status = 0;
        if (!control_.valid() || !control_.put(cameraId) || !control_.get(&status) || status != 0)
            return false;
        if (!control_.get(&session_) || !control_.getString(&parameters_, 65536)) return false;
        if (!events_.valid() || !events_.put(session_)) return false;
        int32_t subscribed = 0;
        if (!events_.get(&subscribed) || subscribed != 0) return false;
        updateSize();
        const std::string picture =
            std::to_string(caps.pictureWidth) + "x" + std::to_string(caps.pictureHeight);
        // HostCameraSession.command(2) calls Camera.Parameters.unflatten(), which
        // clears all parameters first. Send the complete host parameter block.
        std::string fullParameters =
            camerahost::setParameter(parameters_, "picture-size", picture);
        if (!caps.focusMode.empty())
            fullParameters = camerahost::setParameter(fullParameters, "focus-mode", caps.focusMode);
        if (!command(2, &fullParameters)) {
            logLine("a15_camera_host_parameter_failed id=%d key=picture-size+focus-mode", cameraId);
        } else {
            if (camerahost::parameterValue(parameters_, "picture-size") != picture)
                logLine("a15_camera_picture_size_mismatch id=%d want=%s got=%s", cameraId,
                        picture.c_str(),
                        camerahost::parameterValue(parameters_, "picture-size").c_str());
        }
        reader_ = std::thread([this] { readEvents(); });
        return true;
    }

    bool startPreview() {
        if (previewing_) return true;
        if (!command(3)) return false;
        previewing_ = true;
        if (hasFocusMode_) command(5);
        return true;
    }

    bool latest(std::vector<uint8_t>* frame, int64_t* timestamp) {
        std::unique_lock<std::mutex> lock(stateLock_);
        if (!frameReady_) {
            frameCondition_.wait_for(lock, std::chrono::seconds(3),
                                     [this] { return frameReady_ || closed_; });
        }
        if (!frameReady_ || closed_) return false;
        *frame = latestFrame_;
        *timestamp = latestTimestamp_;
        frameReady_ = false;
        return true;
    }

    bool setRotation(int degrees) {
        degrees = ((degrees + 45) / 90 * 90) % 360;
        if (degrees < 0) degrees += 360;
        if (degrees == rotation_) return true;
        std::string parameters =
            camerahost::setParameter(parameters_, "rotation", std::to_string(degrees));
        if (!command(2, &parameters)) {
            logLine("a15_camera_host_parameter_failed id=%d key=rotation", cameraId_);
            previewing_ = false;
            startPreview();
            return false;
        }
        rotation_ = degrees;
        logLine("a15_camera_host_rotation id=%d degrees=%d", cameraId_, degrees);
        return true;
    }

    bool capture(std::vector<uint8_t>* jpeg, int64_t* timestamp, int orientation) {
        setRotation(orientation);
        {
            std::lock_guard<std::mutex> lock(stateLock_);
            jpeg_.clear();
            jpegReady_ = false;
            frameReady_ = false;
        }
        if (!command(7)) return false;
        std::unique_lock<std::mutex> lock(stateLock_);
        if (!jpegCondition_.wait_for(lock, std::chrono::seconds(5),
                                     [this] { return jpegReady_ || closed_; })) {
            lock.unlock();
            previewing_ = false;
            startPreview();
            return false;
        }
        if (!jpegReady_ || closed_) {
            lock.unlock();
            previewing_ = false;
            startPreview();
            return false;
        }
        *jpeg = jpeg_;
        *timestamp = jpegTimestamp_;
        lock.unlock();
        previewing_ = false;
        startPreview();
        return true;
    }

    int width() const { return width_; }
    int height() const { return height_; }

    void close() {
        {
            std::lock_guard<std::mutex> lock(stateLock_);
            if (closed_) return;
            closed_ = true;
            frameCondition_.notify_all();
            jpegCondition_.notify_all();
        }
        control_.cancel();
        events_.cancel();
        if (reader_.joinable()) reader_.join();
        previewing_ = false;
    }

  private:
    bool command(int code, const std::string* text = nullptr, int value = 0) {
        std::lock_guard<std::mutex> lock(commandLock_);
        int32_t status = 0;
        if (!control_.put(code)) return false;
        if (text != nullptr && !control_.putString(*text)) return false;
        if ((code == 8 || code == 10) && !control_.put(value)) return false;
        if (!control_.get(&status) || status != 0) return false;
        if (code == 1 || code == 2) {
            std::string result;
            if (!control_.getString(&result, 65536)) return false;
            parameters_ = std::move(result);
            updateSize();
        }
        return true;
    }

    void updateSize() {
        size_t offset = parameters_.find("preview-size=");
        if (offset != std::string::npos) {
            int valueWidth = 0, valueHeight = 0;
            if (std::sscanf(parameters_.c_str() + offset + 13, "%dx%d",
                            &valueWidth, &valueHeight) == 2 &&
                    valueWidth > 0 && valueHeight > 0) {
                width_ = valueWidth;
                height_ = valueHeight;
            }
        }
    }

    void readEvents() {
        while (true) {
            int32_t type = 0, value = 0, length = 0;
            int64_t timestamp = 0;
            if (!events_.get(&type) || !events_.get(&value) || !events_.get64(&timestamp) ||
                    !events_.get(&length) || length < 0 || length > 32 * 1024 * 1024)
                break;
            std::vector<uint8_t> bytes(static_cast<size_t>(length));
            if (length > 0 && !events_.getBytes(bytes.data(), bytes.size())) break;
            if (type == 2) {
                // Shutter notification; the JPEG event follows.
            } else if (type == 1) {
                std::lock_guard<std::mutex> lock(stateLock_);
                if (closed_) break;
                latestFrame_ = std::move(bytes);
                latestTimestamp_ = timestamp;
                frameReady_ = true;
                frameCondition_.notify_all();
            } else if (type == 3) {
                std::lock_guard<std::mutex> lock(stateLock_);
                if (closed_) break;
                jpeg_ = std::move(bytes);
                jpegTimestamp_ = timestamp;
                jpegReady_ = true;
                jpegCondition_.notify_all();
            } else if (type == 5) {
                logLine("a15_camera_host_error=%d", value);
            }
        }
    }

    HostDeviceSocket control_;
    HostDeviceSocket events_;
    std::thread reader_;
    std::mutex commandLock_;
    std::mutex stateLock_;
    std::condition_variable frameCondition_;
    std::condition_variable jpegCondition_;
    std::atomic<bool> closed_{false};
    bool frameReady_ = false;
    bool jpegReady_ = false;
    bool previewing_ = false;
    int32_t session_ = 0;
    int cameraId_ = -1;
    int rotation_ = -1;
    bool hasFocusMode_ = false;
    int width_ = kPreviewWidth;
    int height_ = kPreviewHeight;
    std::string parameters_;
    std::vector<uint8_t> latestFrame_;
    std::vector<uint8_t> jpeg_;
    int64_t latestTimestamp_ = 0;
    int64_t jpegTimestamp_ = 0;
};

class CameraDevice;

class CameraSession final
    : public aidl::android::hardware::camera::device::BnCameraDeviceSession {
  public:
    CameraSession(CameraDevice* device, const std::string& name, int hostId,
                  std::shared_ptr<ICameraDeviceCallback> callback);
    ~CameraSession() override { close(); }

    const std::string& name() const { return name_; }
    ndk::ScopedAStatus configureStreams(const StreamConfiguration& requested,
                                        std::vector<HalStream>* halStreams) override;
    ndk::ScopedAStatus constructDefaultRequestSettings(RequestTemplate type,
                                                       CameraMetadata* metadata) override;
    ndk::ScopedAStatus processCaptureRequest(const std::vector<CaptureRequest>& requests,
                                             const std::vector<BufferCache>& caches,
                                             int32_t* count) override;
    ndk::ScopedAStatus getCaptureRequestMetadataQueue(
        aidl::android::hardware::common::fmq::MQDescriptor<int8_t,
            aidl::android::hardware::common::fmq::SynchronizedReadWrite>* descriptor) override;
    ndk::ScopedAStatus getCaptureResultMetadataQueue(
        aidl::android::hardware::common::fmq::MQDescriptor<int8_t,
            aidl::android::hardware::common::fmq::SynchronizedReadWrite>* descriptor) override;
    ndk::ScopedAStatus isReconfigurationRequired(const CameraMetadata&, const CameraMetadata&,
                                                 bool* required) override;
    ndk::ScopedAStatus flush() override;
    ndk::ScopedAStatus signalStreamFlush(const std::vector<int32_t>&, int32_t) override;
    ndk::ScopedAStatus switchToOffline(
        const std::vector<int32_t>& streamsToKeep,
        aidl::android::hardware::camera::device::CameraOfflineSessionInfo* info,
        std::shared_ptr<aidl::android::hardware::camera::device::ICameraOfflineSession>* session) override;
    ndk::ScopedAStatus repeatingRequestEnd(int32_t, const std::vector<int32_t>&) override;
    ndk::ScopedAStatus configureStreamsV2(
        const StreamConfiguration& requested,
        aidl::android::hardware::camera::device::ConfigureStreamsRet* result) override;
    ndk::ScopedAStatus close() override;

  private:
    using Queue = android::AidlMessageQueue<
        int8_t, aidl::android::hardware::common::fmq::SynchronizedReadWrite>;
    bool processOne(const CaptureRequest& request, Settings& current);
    bool readRequestSettings(const CaptureRequest& request, CameraMetadata* settings);
    void notifyError(int frameNumber, int32_t streamId = -1,
                     ErrorCode code = ErrorCode::ERROR_REQUEST);

    CameraDevice* device_;
    std::string name_;
    int hostId_;
    std::shared_ptr<ICameraDeviceCallback> callback_;
    std::mutex lock_;
    std::mutex processLock_;
    std::map<int32_t, std::shared_ptr<StreamState>> streams_;
    std::unique_ptr<HostCamera> host_;
    Settings currentSettings_;
    std::unique_ptr<Queue> requestQueue_;
    std::shared_ptr<Queue> resultQueue_;
    bool loggedFmqSettings_ = false;
    bool loggedLockFallback_ = false;
    bool closed_ = false;
};

class CameraDevice final
    : public aidl::android::hardware::camera::device::BnCameraDevice {
  public:
    CameraDevice(std::string name, int hostId, int facing, int orientation,
                 HostCameraCaps caps)
        : name_(std::move(name)), hostId_(hostId), facing_(facing),
          orientation_(orientation), caps_(std::move(caps)),
          characteristics_(buildCharacteristics(hostId, facing, orientation, caps_)) {}
    ~CameraDevice() override = default;

    const std::string& name() const { return name_; }
    int hostId() const { return hostId_; }
    const HostCameraCaps& caps() const { return caps_; }
    ndk::ScopedAStatus getCameraCharacteristics(CameraMetadata* metadata) override;
    ndk::ScopedAStatus getPhysicalCameraCharacteristics(const std::string&,
                                                        CameraMetadata*) override;
    ndk::ScopedAStatus getResourceCost(CameraResourceCost* cost) override;
    ndk::ScopedAStatus isStreamCombinationSupported(const StreamConfiguration& configuration,
                                                    bool* supported) override;
    ndk::ScopedAStatus open(const std::shared_ptr<ICameraDeviceCallback>& callback,
                            std::shared_ptr<
                                aidl::android::hardware::camera::device::ICameraDeviceSession>*
                                session) override;
    ndk::ScopedAStatus openInjectionSession(
        const std::shared_ptr<ICameraDeviceCallback>&,
        std::shared_ptr<aidl::android::hardware::camera::device::ICameraInjectionSession>*) override;
    ndk::ScopedAStatus setTorchMode(bool) override;
    ndk::ScopedAStatus turnOnTorchWithStrengthLevel(int32_t) override;
    ndk::ScopedAStatus getTorchStrengthLevel(int32_t*) override;
    ndk::ScopedAStatus constructDefaultRequestSettings(RequestTemplate type,
                                                       CameraMetadata* metadata) override;
    ndk::ScopedAStatus isStreamCombinationWithSettingsSupported(
        const StreamConfiguration& configuration, bool* supported) override;
    ndk::ScopedAStatus getSessionCharacteristics(
        const StreamConfiguration& configuration, CameraMetadata* metadata) override;

    void onSessionClosed(CameraSession* session) {
        std::lock_guard<std::mutex> guard(lock_);
        if (session_ == session) session_ = nullptr;
    }

  private:
    std::string name_;
    int hostId_;
    int facing_;
    int orientation_;
    HostCameraCaps caps_;
    std::vector<uint8_t> characteristics_;
    std::mutex lock_;
    CameraSession* session_ = nullptr;
};

CameraSession::CameraSession(CameraDevice* device, const std::string& name, int hostId,
                             std::shared_ptr<ICameraDeviceCallback> callback)
    : device_(device), name_(name), hostId_(hostId), callback_(std::move(callback)) {
    requestQueue_ = std::make_unique<Queue>(kQueueSize, false);
    resultQueue_ = std::make_shared<Queue>(kQueueSize, false);
    if (!requestQueue_->isValid() || !resultQueue_->isValid())
        logLine("a15_camera_queue_invalid");
}

ndk::ScopedAStatus CameraSession::configureStreams(
        const StreamConfiguration& requested, std::vector<HalStream>* halStreams) {
    if (halStreams == nullptr || !supportedConfiguration(requested, device_->caps()))
        return cameraStatus(Status::ILLEGAL_ARGUMENT);
    std::lock_guard<std::mutex> guard(lock_);
    auto host = std::make_unique<HostCamera>();
    if (!host->open(hostId_, device_->caps()) || !host->startPreview()) {
        logLine("a15_camera_host_open_failed id=%d", hostId_);
        return cameraStatus(Status::INTERNAL_ERROR);
    }
    streams_.clear();
    halStreams->clear();
    for (const Stream& stream : requested.streams) {
        if (stream.format == PixelFormat::BLOB &&
                (stream.bufferSize <= static_cast<int32_t>(sizeof(CameraBlob)) ||
                 stream.bufferSize > 32 * 1024 * 1024)) {
            return cameraStatus(Status::ILLEGAL_ARGUMENT);
        }
        auto state = std::make_shared<StreamState>();
        state->config = stream;
        state->format = stream.format == PixelFormat::IMPLEMENTATION_DEFINED
            ? PixelFormat::YCBCR_420_888 : stream.format;
        streams_[stream.id] = state;
        HalStream result{};
        result.id = stream.id;
        result.overrideFormat = state->format;
        result.producerUsage = static_cast<BufferUsage>(
            static_cast<int64_t>(BufferUsage::CPU_READ_OFTEN) |
            static_cast<int64_t>(BufferUsage::CPU_WRITE_OFTEN));
        result.consumerUsage = static_cast<BufferUsage>(0);
        result.maxBuffers = kMaxBuffers;
        result.overrideDataSpace = stream.dataSpace;
        result.supportOffline = false;
        result.enableHalBufferManager = false;
        halStreams->push_back(std::move(result));
        logLine("a15_camera_stream id=%d format=%u override=%u width=%d height=%d "
                "buffer_size=%d usage=%lld data_space=%lld",
                stream.id, static_cast<unsigned>(stream.format),
                static_cast<unsigned>(state->format), stream.width, stream.height,
                stream.bufferSize, static_cast<long long>(stream.usage),
                static_cast<long long>(stream.dataSpace));
    }
    host_ = std::move(host);
    currentSettings_ = Settings{};
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraSession::constructDefaultRequestSettings(
        RequestTemplate type, CameraMetadata* metadata) {
    if (metadata == nullptr) return cameraStatus(Status::ILLEGAL_ARGUMENT);
    auto bytes = buildRequestTemplate(type, device_->caps());
    if (bytes.empty()) return cameraStatus(Status::ILLEGAL_ARGUMENT);
    metadata->metadata = std::move(bytes);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraSession::getCaptureRequestMetadataQueue(
        aidl::android::hardware::common::fmq::MQDescriptor<int8_t,
            aidl::android::hardware::common::fmq::SynchronizedReadWrite>* descriptor) {
    if (descriptor == nullptr) return cameraStatus(Status::ILLEGAL_ARGUMENT);
    *descriptor = requestQueue_->dupeDesc();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraSession::getCaptureResultMetadataQueue(
        aidl::android::hardware::common::fmq::MQDescriptor<int8_t,
            aidl::android::hardware::common::fmq::SynchronizedReadWrite>* descriptor) {
    if (descriptor == nullptr) return cameraStatus(Status::ILLEGAL_ARGUMENT);
    *descriptor = resultQueue_->dupeDesc();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraSession::isReconfigurationRequired(
        const CameraMetadata&, const CameraMetadata&, bool* required) {
    if (required == nullptr) return cameraStatus(Status::ILLEGAL_ARGUMENT);
    *required = false;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraSession::signalStreamFlush(const std::vector<int32_t>&, int32_t) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraSession::switchToOffline(
        const std::vector<int32_t>&,
        aidl::android::hardware::camera::device::CameraOfflineSessionInfo*,
        std::shared_ptr<aidl::android::hardware::camera::device::ICameraOfflineSession>*) {
    return cameraStatus(Status::OPERATION_NOT_SUPPORTED);
}

ndk::ScopedAStatus CameraSession::repeatingRequestEnd(int32_t, const std::vector<int32_t>&) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraSession::configureStreamsV2(
        const StreamConfiguration&,
        aidl::android::hardware::camera::device::ConfigureStreamsRet*) {
    return cameraStatus(Status::OPERATION_NOT_SUPPORTED);
}

ndk::ScopedAStatus CameraSession::flush() {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraSession::close() {
    {
        std::lock_guard<std::mutex> guard(lock_);
        if (closed_) return ndk::ScopedAStatus::ok();
        closed_ = true;
        streams_.clear();
        host_.reset();
    }
    device_->onSessionClosed(this);
    return ndk::ScopedAStatus::ok();
}

void CameraSession::notifyError(int frameNumber, int32_t streamId, ErrorCode code) {
    if (callback_ == nullptr) return;
    NotifyMsg message{};
    message.set<NotifyMsg::Tag::error>(ErrorMsg{frameNumber, streamId, code});
    callback_->notify({message});
}

bool CameraSession::readRequestSettings(const CaptureRequest& request,
                                        CameraMetadata* settings) {
    if (request.fmqSettingsSize <= 0) {
        *settings = request.settings;
        return true;
    }
    settings->metadata.resize(static_cast<size_t>(request.fmqSettingsSize));
    if (requestQueue_ == nullptr ||
            !requestQueue_->read(reinterpret_cast<int8_t*>(settings->metadata.data()),
                                 settings->metadata.size())) {
        logLine("a15_camera_settings_read_failed frame=%d size=%lld available=%zu",
                request.frameNumber, static_cast<long long>(request.fmqSettingsSize),
                requestQueue_ == nullptr ? 0 : requestQueue_->availableToRead());
        settings->metadata.clear();
        return false;
    }
    if (!loggedFmqSettings_) {
        logLine("a15_camera_settings_fmq frame=%d size=%lld", request.frameNumber,
                static_cast<long long>(request.fmqSettingsSize));
        loggedFmqSettings_ = true;
    }
    return true;
}

bool CameraSession::processOne(const CaptureRequest& request, Settings& current) {
    if (callback_ == nullptr || host_ == nullptr) return false;
    CameraMetadata settings{};
    if (!readRequestSettings(request, &settings)) {
        notifyError(request.frameNumber);
        return false;
    }
    if (!settings.metadata.empty()) current = parseSettings(settings, current);

    std::vector<uint8_t> preview;
    int64_t previewTimestamp = 0;
    bool needPreview = false;
    bool needJpeg = false;
    for (const StreamBuffer& buffer : request.outputBuffers) {
        auto stream = streams_.find(buffer.streamId);
        if (stream == streams_.end()) {
            notifyError(request.frameNumber, buffer.streamId, ErrorCode::ERROR_BUFFER);
            return false;
        }
        if (stream->second->format == PixelFormat::BLOB) needJpeg = true;
        else needPreview = true;
    }
    if (needPreview && !host_->latest(&preview, &previewTimestamp)) {
        notifyError(request.frameNumber);
        return false;
    }

    std::vector<uint8_t> jpeg;
    int64_t jpegTimestamp = previewTimestamp;
    if (needJpeg && !host_->capture(&jpeg, &jpegTimestamp, current.jpegOrientation)) {
        notifyError(request.frameNumber);
        return false;
    }

    std::vector<StreamBuffer> returned;
    for (const StreamBuffer& buffer : request.outputBuffers) {
        auto stream = streams_.find(buffer.streamId);
        if (stream == streams_.end()) continue;
        if (!waitFence(buffer.acquireFence, 500)) {
            logLine("a15_camera_acquire_fence_timeout stream=%d buffer=%lld",
                    buffer.streamId, static_cast<long long>(buffer.bufferId));
            notifyError(request.frameNumber, buffer.streamId, ErrorCode::ERROR_BUFFER);
            return false;
        }
        AHardwareBuffer* imported = stream->second->import(buffer);
        bool written = false;
        LockResult lockResult;
        if (imported != nullptr) {
            if (stream->second->format == PixelFormat::BLOB)
                written = writeJpeg(imported, jpeg, stream->second->config.bufferSize,
                                    &lockResult);
            else if (stream->second->format == PixelFormat::RGBA_8888)
                written = writeRgba(imported, preview, kPreviewWidth, kPreviewHeight,
                                    &lockResult);
            else
                written = writeYuv(imported, preview, kPreviewWidth, kPreviewHeight,
                                   &lockResult);
        }
        if (written && lockResult.usedFallback && !loggedLockFallback_) {
            logLine("a15_camera_buffer_lock_fallback stream=%d requested=%u buffer=%lld",
                    buffer.streamId, static_cast<unsigned>(stream->second->format),
                    static_cast<long long>(buffer.bufferId));
            loggedLockFallback_ = true;
        }
        if (!written) {
            logLine("a15_camera_buffer_write_failed stream=%d format=%u buffer=%lld "
                    "lock_first=%d lock_last=%d planes=%u fences=%zu",
                    buffer.streamId, static_cast<unsigned>(stream->second->format),
                    static_cast<long long>(buffer.bufferId), lockResult.firstStatus,
                    lockResult.lastStatus, lockResult.planeCount,
                    buffer.acquireFence.fds.size());
        }
        StreamBuffer result{};
        result.streamId = buffer.streamId;
        result.bufferId = buffer.bufferId;
        result.status = written ? BufferStatus::OK : BufferStatus::ERROR;
        returned.push_back(std::move(result));
    }

    const int64_t timestamp = needJpeg ? jpegTimestamp : previewTimestamp;
    CameraMetadata metadata{};
    metadata.metadata = buildResultMetadata(timestamp, current, device_->caps());
    NotifyMsg shutter{};
    shutter.set<NotifyMsg::Tag::shutter>(ShutterMsg{
        .frameNumber = request.frameNumber,
        .timestamp = timestamp,
    });
    callback_->notify({shutter});
    CaptureResult capture{};
    capture.frameNumber = request.frameNumber;
    capture.fmqResultSize = 0;
    // The provider advertises PARTIAL_RESULT_COUNT=1, so every result must be the final partial.
    capture.partialResult = 1;
    // AIDL defaults StreamBuffer.streamId to 0; CameraService requires -1 for no input buffer.
    capture.inputBuffer.streamId = -1;
    capture.result = std::move(metadata);
    capture.outputBuffers = std::move(returned);
    std::vector<CaptureResult> results;
    results.reserve(1);
    results.push_back(std::move(capture));
    callback_->processCaptureResult(results);
    return true;
}

ndk::ScopedAStatus CameraSession::processCaptureRequest(
        const std::vector<CaptureRequest>& requests,
        const std::vector<BufferCache>& caches, int32_t* count) {
    if (count == nullptr) return cameraStatus(Status::ILLEGAL_ARGUMENT);
    *count = 0;
    for (const BufferCache& cache : caches) {
        std::lock_guard<std::mutex> guard(lock_);
        auto stream = streams_.find(cache.streamId);
        if (stream != streams_.end()) stream->second->remove(cache.bufferId);
    }
    std::lock_guard<std::mutex> processGuard(processLock_);
    for (const CaptureRequest& request : requests) {
        if (!processOne(request, currentSettings_)) {
            notifyError(request.frameNumber);
        }
        ++*count;
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDevice::getCameraCharacteristics(CameraMetadata* metadata) {
    if (metadata == nullptr) return cameraStatus(Status::ILLEGAL_ARGUMENT);
    metadata->metadata = characteristics_;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDevice::getPhysicalCameraCharacteristics(const std::string&,
                                                                  CameraMetadata*) {
    return cameraStatus(Status::ILLEGAL_ARGUMENT);
}

ndk::ScopedAStatus CameraDevice::getResourceCost(CameraResourceCost* cost) {
    if (cost == nullptr) return cameraStatus(Status::ILLEGAL_ARGUMENT);
    cost->resourceCost = 100;
    cost->conflictingDevices.clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDevice::isStreamCombinationSupported(
        const StreamConfiguration& configuration, bool* supported) {
    if (supported == nullptr) return cameraStatus(Status::ILLEGAL_ARGUMENT);
    *supported = supportedConfiguration(configuration, caps_);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDevice::constructDefaultRequestSettings(
        RequestTemplate type, CameraMetadata* metadata) {
    if (metadata == nullptr) return cameraStatus(Status::ILLEGAL_ARGUMENT);
    auto bytes = buildRequestTemplate(type, caps_);
    if (bytes.empty()) return cameraStatus(Status::ILLEGAL_ARGUMENT);
    metadata->metadata = std::move(bytes);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDevice::isStreamCombinationWithSettingsSupported(
        const StreamConfiguration& configuration, bool* supported) {
    return isStreamCombinationSupported(configuration, supported);
}

ndk::ScopedAStatus CameraDevice::getSessionCharacteristics(
        const StreamConfiguration&, CameraMetadata* metadata) {
    if (metadata == nullptr) return cameraStatus(Status::ILLEGAL_ARGUMENT);
    metadata->metadata = characteristics_;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDevice::open(
        const std::shared_ptr<ICameraDeviceCallback>& callback,
        std::shared_ptr<aidl::android::hardware::camera::device::ICameraDeviceSession>*
            session) {
    if (callback == nullptr || session == nullptr) return cameraStatus(Status::ILLEGAL_ARGUMENT);
    std::lock_guard<std::mutex> guard(lock_);
    if (session_ != nullptr) return cameraStatus(Status::CAMERA_IN_USE);
    auto created = ndk::SharedRefBase::make<CameraSession>(this, name_, hostId_, callback);
    session_ = created.get();
    *session = created;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDevice::openInjectionSession(
        const std::shared_ptr<ICameraDeviceCallback>&,
        std::shared_ptr<aidl::android::hardware::camera::device::ICameraInjectionSession>*) {
    return cameraStatus(Status::OPERATION_NOT_SUPPORTED);
}

ndk::ScopedAStatus CameraDevice::setTorchMode(bool) {
    return cameraStatus(Status::OPERATION_NOT_SUPPORTED);
}

ndk::ScopedAStatus CameraDevice::turnOnTorchWithStrengthLevel(int32_t) {
    return cameraStatus(Status::OPERATION_NOT_SUPPORTED);
}

ndk::ScopedAStatus CameraDevice::getTorchStrengthLevel(int32_t* level) {
    if (level == nullptr) return cameraStatus(Status::ILLEGAL_ARGUMENT);
    *level = 0;
    return ndk::ScopedAStatus::ok();
}

class CameraProvider final
    : public aidl::android::hardware::camera::provider::BnCameraProvider {
  public:
    void add(const std::string& name, int hostId, int facing, int orientation,
             HostCameraCaps caps) {
        devices_.push_back(ndk::SharedRefBase::make<CameraDevice>(
            name, hostId, facing, orientation, std::move(caps)));
    }
    size_t count() const { return devices_.size(); }
    ndk::ScopedAStatus setCallback(const std::shared_ptr<ICameraProviderCallback>& callback) override {
        if (callback == nullptr) return cameraStatus(Status::ILLEGAL_ARGUMENT);
        std::lock_guard<std::mutex> guard(lock_);
        callback_ = callback;
        for (const auto& device : devices_) {
            auto result = callback_->cameraDeviceStatusChange(
                device->name(), CameraDeviceStatus::PRESENT);
            if (!result.isOk()) logLine("a15_camera_status_failed %s", device->name().c_str());
        }
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getVendorTags(std::vector<VendorTagSection>* tags) override {
        if (tags == nullptr) return cameraStatus(Status::ILLEGAL_ARGUMENT);
        tags->clear();
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getCameraIdList(std::vector<std::string>* ids) override {
        if (ids == nullptr) return cameraStatus(Status::ILLEGAL_ARGUMENT);
        ids->clear();
        for (const auto& device : devices_) ids->push_back(device->name());
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getCameraDeviceInterface(
            const std::string& name,
            std::shared_ptr<aidl::android::hardware::camera::device::ICameraDevice>* device) override {
        if (device == nullptr) return cameraStatus(Status::ILLEGAL_ARGUMENT);
        for (const auto& item : devices_) {
            if (item->name() == name) {
                *device = item;
                return ndk::ScopedAStatus::ok();
            }
        }
        return cameraStatus(Status::ILLEGAL_ARGUMENT);
    }
    ndk::ScopedAStatus notifyDeviceStateChange(int64_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getConcurrentCameraIds(
            std::vector<aidl::android::hardware::camera::provider::ConcurrentCameraIdCombination>*
                combinations) override {
        if (combinations == nullptr) return cameraStatus(Status::ILLEGAL_ARGUMENT);
        combinations->clear();
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus isConcurrentStreamCombinationSupported(
            const std::vector<aidl::android::hardware::camera::provider::CameraIdAndStreamCombination>&,
            bool* supported) override {
        if (supported == nullptr) return cameraStatus(Status::ILLEGAL_ARGUMENT);
        *supported = false;
        return ndk::ScopedAStatus::ok();
    }

  private:
    std::mutex lock_;
    std::vector<std::shared_ptr<CameraDevice>> devices_;
    std::shared_ptr<ICameraProviderCallback> callback_;
};

std::vector<int32_t> cameraList() {
    HostDeviceSocket socket("camera", kCameraMagic, 1);
    if (!socket.valid()) return {};
    int32_t count = 0;
    if (!socket.get(&count) || count < 0 || count > 64) return {};
    std::vector<int32_t> result;
    result.reserve(static_cast<size_t>(count) * 3);
    for (int index = 0; index < count; ++index) {
        int32_t facing = 0, orientation = 0;
        if (!socket.get(&facing) || !socket.get(&orientation)) return {};
        result.push_back(index);
        result.push_back(facing);
        result.push_back(orientation);
    }
    return result;
}

HostCameraCaps probeHostCamera(int hostId) {
    HostCameraCaps caps;
    HostDeviceSocket control("camera", kCameraMagic, 2);
    int32_t status = 0, session = 0;
    std::string parameters;
    if (!control.valid() || !control.put(hostId) || !control.get(&status) || status != 0 ||
            !control.get(&session) || !control.getString(&parameters, 65536)) {
        logLine("a15_camera_probe_failed id=%d", hostId);
        return caps;
    }
    int32_t width = 0, height = 0;
    if (camerahost::choosePictureSize(
                camerahost::parameterValue(parameters, "picture-size-values"),
                kMaxPictureWidth, kMaxPictureHeight, &width, &height)) {
        caps.pictureWidth = width;
        caps.pictureHeight = height;
    }
    caps.focusMode = camerahost::chooseFocusMode(
        camerahost::parameterValue(parameters, "focus-mode-values"));
    logLine("a15_camera_probe id=%d picture=%dx%d focus=%s", hostId,
            caps.pictureWidth, caps.pictureHeight,
            caps.focusMode.empty() ? "-" : caps.focusMode.c_str());
    return caps;
}

}  // namespace

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(6);
    auto provider = ndk::SharedRefBase::make<CameraProvider>();
    const std::vector<int32_t> cameras = cameraList();
    for (size_t offset = 0; offset + 2 < cameras.size(); offset += 3) {
        int32_t hostId = cameras[offset];
        int32_t facing = cameras[offset + 1];
        int32_t orientation = cameras[offset + 2];
        if (facing != 0 && facing != 1) continue;
        logLine("a15_camera_device id=%d facing=%d orientation=%d", hostId, facing, orientation);
        std::string name = "device@1.1/virtual/v" + std::to_string(hostId) + "_" +
                           std::to_string(hostId);
        provider->add(name, hostId, facing, orientation, probeHostCamera(hostId));
    }
    std::string service = "android.hardware.camera.provider.ICameraProvider/virtual/0";
    auto binder = provider->asBinder();
    AIBinder_forceDowngradeToLocalStability(binder.get());
    binder_exception_t result = AServiceManager_registerLazyService(binder.get(), service.c_str());
    if (result != EX_NONE) {
        logLine("a15_camera_provider_register=%d", result);
        return 1;
    }
    logLine("a15_camera_provider_ready=%zu service=%s", provider->count(), service.c_str());
    ABinderProcess_joinThreadPool();
    return 0;
}
