#pragma once
#include "sdkconfig.h"

#ifndef CONFIG_IDF_TARGET_ESP32
#include <lvgl.h>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

#include "camera.h"
#include "display/camera_overlay.h"
#include "esp_video_init.h"
#include "jpg/image_to_jpeg.h"

#if CONFIG_ENABLE_FACE_DETECTION || CONFIG_ENABLE_FACE_RECOGNITION
#include "dl_image_define.hpp"
#endif

struct JpegChunk {
    uint8_t* data;
    size_t len;
};

class Esp32Camera : public Camera {
private:
    struct FrameBuffer {
        uint8_t* data = nullptr;
        size_t len = 0;
        uint16_t width = 0;
        uint16_t height = 0;
        v4l2_pix_fmt_t format = 0;
    } frame_;
    v4l2_pix_fmt_t sensor_format_ = 0;
    int video_fd_ = -1;
    bool streaming_on_ = false;
    bool video_inited_ = false;
    bool init_in_progress_ = false;
    int64_t last_init_attempt_us_ = 0;
    static constexpr int64_t kInitRetryIntervalUs = 2 * 1000 * 1000;  // 2s
    std::string video_device_name_;
    esp_video_init_config_t init_config_{};
    struct MmapBuffer {
        void* start = nullptr;
        size_t length = 0;
    };
    std::vector<MmapBuffer> mmap_buffers_;
    std::string explain_url_;
    std::string explain_token_;
    std::thread encoder_thread_;
    std::mutex capture_mutex_;
    bool enabled_ = false;

    // Frame rate control
    static constexpr int64_t kDisplayUpdateIntervalUs = 41667;
    int64_t last_display_update_time_ = 0;

#if CONFIG_ENABLE_FACE_DETECTION || CONFIG_ENABLE_FACE_RECOGNITION
    std::function<bool(dl::image::img_t)> face_frame_callback_;
#endif
#if CONFIG_ENABLE_FACE_OVERLAY
    std::function<std::optional<CameraOverlay>()> overlay_provider_;
#endif

public:
    Esp32Camera(const esp_video_init_config_t& config);
    ~Esp32Camera();

    virtual void SetExplainUrl(const std::string& url, const std::string& token);
    virtual bool Capture();
    virtual bool SetHMirror(bool enabled) override;
    virtual bool SetVFlip(bool enabled) override;
    virtual std::string Explain(const std::string& question);

    bool IsEnabled() const { return enabled_; }
    void SetEnabled(bool enabled) { enabled_ = enabled; }

#if CONFIG_ENABLE_FACE_DETECTION || CONFIG_ENABLE_FACE_RECOGNITION
    void SetFaceFrameCallback(std::function<bool(dl::image::img_t)> callback) {
        face_frame_callback_ = std::move(callback);
    }
#endif
#if CONFIG_ENABLE_FACE_OVERLAY
    void SetOverlayProvider(std::function<std::optional<CameraOverlay>()> provider) {
        overlay_provider_ = std::move(provider);
    }
#endif

private:
    const char* ResolveVideoDeviceName() const;
    void CloseDeviceLocked();
    bool OpenAndStartLocked(const char* video_device_name);
    bool EnsureReadyLocked();
    bool CaptureFrameFromSensor();
    bool CopyFrameToMemory(const struct v4l2_buffer& buf);
    void UpdateDisplay();
    void ProcessFaceDetection();

    // Color conversion helper
    void ConvertYUYVToRGB565(const uint8_t* src, uint16_t* dst, uint16_t width, uint16_t height);
};

#endif  // ndef CONFIG_IDF_TARGET_ESP32