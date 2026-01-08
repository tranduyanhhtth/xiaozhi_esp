#include "esp32_camera.h"
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <unistd.h>
#include "board.h"
#include "display.h"
#include "esp_timer.h"
#include "esp_video_device.h"
#include "esp_video_init.h"
#include "jpg/image_to_jpeg.h"
#include "lcd_display.h"
#include "linux/videodev2.h"
#include "lvgl_display.h"
#include "lvgl_image.h"
#include "mcp_server.h"
#include "system_info.h"

#if CONFIG_ENABLE_FACE_DETECTION || CONFIG_ENABLE_FACE_RECOGNITION
#include "dl_image_define.hpp"
#endif

#ifdef CONFIG_ENABLE_CAMERA_DEBUG_MODE
#undef LOG_LOCAL_LEVEL
#define LOG_LOCAL_LEVEL MAX(CONFIG_LOG_DEFAULT_LEVEL, ESP_LOG_DEBUG)
#endif  // CONFIG_ENABLE_CAMERA_DEBUG_MODE

#include <driver/i2c_master.h>
#include <errno.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <cstdio>
#include <cstring>

namespace {
// Rate-limit repeated warnings so logs stay readable.
static int64_t s_last_capture_warn_us = 0;
static constexpr int64_t kCaptureWarnIntervalUs = 1000 * 1000;  // 1s

static void log_sccb_probe_common_addrs(const esp_video_init_sccb_config_t* sccb) {
    static constexpr const char* kTag = "Esp32Camera";
    if (sccb == nullptr || !sccb->init_sccb) {
        ESP_LOGW(kTag, "SCCB probe skipped: SCCB not enabled in config");
        return;
    }

    i2c_master_bus_handle_t bus = nullptr;
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = static_cast<i2c_port_t>(sccb->i2c_config.port),
        .sda_io_num = sccb->i2c_config.sda_pin,
        .scl_io_num = sccb->i2c_config.scl_pin,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority = 0,
        .trans_queue_depth = 0,
        .flags =
            {
                .enable_internal_pullup = 1,
            },
    };

    esp_err_t err = i2c_new_master_bus(&bus_cfg, &bus);
    if (err != ESP_OK) {
        ESP_LOGW(kTag,
                 "SCCB probe: cannot create I2C master bus (port=%d sda=%d scl=%d), err=%d. "
                 "If SCCB bus is already initialized elsewhere, this may be expected.",
                 sccb->i2c_config.port, sccb->i2c_config.sda_pin, sccb->i2c_config.scl_pin,
                 (int)err);
        return;
    }

    // Quick probe of common camera sensor SCCB/I2C addresses.
    const uint8_t addrs[] = {
        0x21,  // some sensors
        0x30,  // OV2640 (common)
        0x36,  // some sensors
        0x37,  // some sensors
        0x3C,  // OV5640/GC2145/others (common)
    };

    bool any = false;
    for (uint8_t addr : addrs) {
        if (i2c_master_probe(bus, addr, 50) == ESP_OK) {
            ESP_LOGI(kTag, "SCCB probe: device ACK at 0x%02x (port=%d sda=%d scl=%d)", addr,
                     sccb->i2c_config.port, sccb->i2c_config.sda_pin, sccb->i2c_config.scl_pin);
            any = true;
        }
    }

    if (!any) {
        ESP_LOGE(kTag,
                 "SCCB probe: no ACK on common camera addresses (0x21/0x30/0x36/0x37/0x3C). "
                 "This strongly suggests wrong SCCB pins, sensor not powered, or XCLK not reaching "
                 "the sensor.");
    }

    (void)i2c_del_master_bus(bus);
}
}  // namespace

#define TAG "Esp32Camera"

#if defined(CONFIG_CAMERA_SENSOR_SWAP_PIXEL_BYTE_ORDER) || \
    defined(CONFIG_ENABLE_CAMERA_ENDIANNESS_SWAP)
#warning \
    "CAMERA_SENSOR_SWAP_PIXEL_BYTE_ORDER or CONFIG_ENABLE_CAMERA_ENDIANNESS_SWAP is enabled, which may cause image corruption in YUV422 format!"
#endif

#if CONFIG_ENABLE_CAMERA_DEBUG_MODE
#define CAM_PRINT_FOURCC(pixelformat)       \
    char fourcc[5];                         \
    fourcc[0] = pixelformat & 0xFF;         \
    fourcc[1] = (pixelformat >> 8) & 0xFF;  \
    fourcc[2] = (pixelformat >> 16) & 0xFF; \
    fourcc[3] = (pixelformat >> 24) & 0xFF; \
    fourcc[4] = '\0';                       \
    ESP_LOGD(TAG, "FOURCC: '%c%c%c%c'", fourcc[0], fourcc[1], fourcc[2], fourcc[3]);

static void log_available_video_devices() {
    for (int i = 0; i < 50; i++) {
        char path[16];
        snprintf(path, sizeof(path), "/dev/video%d", i);
        int fd = open(path, O_RDONLY);
        if (fd >= 0) {
            ESP_LOGD(TAG, "found video device: %s", path);
            close(fd);
        }
    }
}
#else
#define CAM_PRINT_FOURCC(pixelformat) (void)0;
#endif  // CONFIG_ENABLE_CAMERA_DEBUG_MODE

Esp32Camera::Esp32Camera(const esp_video_init_config_t& config) {
    init_config_ = config;
    if (esp_video_init(&init_config_) != ESP_OK) {
        ESP_LOGE(TAG, "esp_video_init failed");
        video_inited_ = false;
        return;
    }
    video_inited_ = true;

#ifdef CONFIG_ENABLE_CAMERA_DEBUG_MODE
    esp_log_level_set(TAG, ESP_LOG_DEBUG);
#endif  // CONFIG_ENABLE_CAMERA_DEBUG_MODE

    const char* video_device_name = ResolveVideoDeviceName();

    if (video_device_name == nullptr) {
        ESP_LOGE(TAG, "no video device is enabled");
        return;
    }

    video_device_name_ = video_device_name;
    (void)OpenAndStartLocked(video_device_name);
}

const char* Esp32Camera::ResolveVideoDeviceName() const {
    const char* video_device_name = nullptr;

    if (false) { /* 用于构建 else if */
    }
#if CONFIG_ESP_VIDEO_ENABLE_MIPI_CSI_VIDEO_DEVICE
    else if (init_config_.csi != nullptr) {
        video_device_name = ESP_VIDEO_MIPI_CSI_DEVICE_NAME;
    }
#endif
#if CONFIG_ESP_VIDEO_ENABLE_DVP_VIDEO_DEVICE
    else if (init_config_.dvp != nullptr) {
#ifdef CONFIG_ESP_VIDEO_ENABLE_ISP_VIDEO_DEVICE
        // When ISP is enabled, the DVP pipeline is exposed as ISP-DVP (/dev/video1).
        // Some configs may not expose the raw DVP node (/dev/video2).
        video_device_name = ESP_VIDEO_ISP_DVP_DEVICE_NAME;
#else
        video_device_name = ESP_VIDEO_DVP_DEVICE_NAME;
#endif
    }
#endif
#if CONFIG_ESP_VIDEO_ENABLE_HW_JPEG_VIDEO_DEVICE
    else if (init_config_.jpeg != nullptr) {
        video_device_name = ESP_VIDEO_JPEG_DEVICE_NAME;
    }
#endif
#if CONFIG_ESP_VIDEO_ENABLE_SPI_VIDEO_DEVICE
    else if (init_config_.spi != nullptr) {
        video_device_name = ESP_VIDEO_SPI_DEVICE_NAME;
    }
#endif
#if CONFIG_ESP_VIDEO_ENABLE_USB_UVC_VIDEO_DEVICE
    else if (init_config_.usb_uvc != nullptr) {
        video_device_name = ESP_VIDEO_USB_UVC_DEVICE_NAME(init_config_.usb_uvc->uvc.uvc_dev_num);
    }
#endif

    return video_device_name;
}

void Esp32Camera::CloseDeviceLocked() {
    init_in_progress_ = false;

    if (streaming_on_ && video_fd_ >= 0) {
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(video_fd_, VIDIOC_STREAMOFF, &type);
    }
    streaming_on_ = false;

    for (auto& b : mmap_buffers_) {
        if (b.start && b.length) {
            munmap(b.start, b.length);
        }
    }
    mmap_buffers_.clear();

    if (video_fd_ >= 0) {
        close(video_fd_);
        video_fd_ = -1;
    }
    sensor_format_ = 0;

    if (frame_.data) {
        heap_caps_free(frame_.data);
        frame_.data = nullptr;
        frame_.len = 0;
        frame_.format = 0;
    }
}

bool Esp32Camera::OpenAndStartLocked(const char* video_device_name) {
    CloseDeviceLocked();

    if (!video_inited_) {
        ESP_LOGE(TAG, "OpenAndStart: esp_video not initialized");
        return false;
    }
    if (video_device_name == nullptr || video_device_name[0] == '\0') {
        ESP_LOGE(TAG, "OpenAndStart: invalid video device name");
        return false;
    }

    std::string selected_device = video_device_name;
    video_fd_ = open(selected_device.c_str(), O_RDWR);
    if (video_fd_ < 0 && errno == ENOENT) {
        // The expected node may not exist depending on esp_video configuration.
        // Probe for an existing /dev/videoX and use the first one that opens.
        bool found_any = false;
        std::string found_list;
        for (int i = 0; i <= 49; ++i) {
            char path[16];
            snprintf(path, sizeof(path), "/dev/video%d", i);
            int fd = open(path, O_RDWR);
            if (fd >= 0) {
                if (!found_any) {
                    // First valid node becomes the fallback target.
                    ESP_LOGW(TAG, "open %s failed (ENOENT); falling back to %s",
                             selected_device.c_str(), path);
                    selected_device = path;
                    video_fd_ = fd;
                    found_any = true;
                } else {
                    close(fd);
                }

                // Keep a short list for troubleshooting.
                if (found_list.size() < 180) {
                    if (!found_list.empty()) {
                        found_list += ",";
                    }
                    found_list += path;
                }
            }
        }

        if (!found_any) {
            ESP_LOGE(TAG,
                     "No /dev/videoX nodes found (0..49). This usually means esp_video did not "
                     "register any video device (camera sensor init failed or esp_video config is "
                     "wrong). Expected node was %s.",
                     selected_device.c_str());

            // Provide an extra hint: check whether SCCB/I2C can see the sensor.
#if CONFIG_ESP_VIDEO_ENABLE_DVP_VIDEO_DEVICE
            if (init_config_.dvp != nullptr) {
                log_sccb_probe_common_addrs(&init_config_.dvp->sccb_config);
            }
#endif
        } else if (!found_list.empty()) {
            ESP_LOGI(TAG, "Available video nodes: %s", found_list.c_str());
        }
    }
    if (video_fd_ < 0) {
        ESP_LOGE(TAG, "open %s failed, errno=%d(%s)", selected_device.c_str(), errno,
                 strerror(errno));
#if CONFIG_ENABLE_CAMERA_DEBUG_MODE
        log_available_video_devices();
#endif  // CONFIG_ENABLE_CAMERA_DEBUG_MODE
        return false;
    }

    // Persist the selected node so future retries use the right path.
    video_device_name_ = selected_device;

    struct v4l2_capability cap = {};
    if (ioctl(video_fd_, VIDIOC_QUERYCAP, &cap) != 0) {
        ESP_LOGE(TAG, "VIDIOC_QUERYCAP failed, errno=%d(%s)", errno, strerror(errno));
        CloseDeviceLocked();
        return false;
    }

    ESP_LOGD(TAG,
             "VIDIOC_QUERYCAP: driver=%s, card=%s, bus_info=%s, version=0x%08lx, "
             "capabilities=0x%08lx, device_caps=0x%08lx",
             cap.driver, cap.card, cap.bus_info, cap.version, cap.capabilities, cap.device_caps);

    struct v4l2_format format = {};
    format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(video_fd_, VIDIOC_G_FMT, &format) != 0) {
        ESP_LOGE(TAG, "VIDIOC_G_FMT failed, errno=%d(%s)", errno, strerror(errno));
        CloseDeviceLocked();
        return false;
    }
    ESP_LOGD(TAG, "VIDIOC_G_FMT: pixelformat=0x%08lx, width=%ld, height=%ld",
             format.fmt.pix.pixelformat, format.fmt.pix.width, format.fmt.pix.height);
    CAM_PRINT_FOURCC(format.fmt.pix.pixelformat);

    struct v4l2_format setformat = {};
    setformat.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    setformat.fmt.pix.width = format.fmt.pix.width;
    setformat.fmt.pix.height = format.fmt.pix.height;

    struct v4l2_fmtdesc fmtdesc = {};
    fmtdesc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmtdesc.index = 0;
    uint32_t best_fmt = 0;
    int best_rank = 1 << 30;  // large number
    auto get_rank = [](uint32_t fmt) -> int {
        switch (fmt) {
            case V4L2_PIX_FMT_YUV422P:
                return 0;
            case V4L2_PIX_FMT_RGB565:
                return 1;
            case V4L2_PIX_FMT_RGB24:
                return 2;
            case V4L2_PIX_FMT_GREY:
                return 3;
            default:
                return 1 << 29;  // unsupported
        }
    };
    while (ioctl(video_fd_, VIDIOC_ENUM_FMT, &fmtdesc) == 0) {
        ESP_LOGD(TAG, "VIDIOC_ENUM_FMT: pixelformat=0x%08lx, description=%s", fmtdesc.pixelformat,
                 fmtdesc.description);
        CAM_PRINT_FOURCC(fmtdesc.pixelformat);
        int rank = get_rank(fmtdesc.pixelformat);
        if (rank < best_rank) {
            best_rank = rank;
            best_fmt = fmtdesc.pixelformat;
        }
        fmtdesc.index++;
    }
    if (best_rank < (1 << 29)) {
        setformat.fmt.pix.pixelformat = best_fmt;
        sensor_format_ = best_fmt;
    }

    if (!setformat.fmt.pix.pixelformat) {
        ESP_LOGE(TAG, "no supported pixel format found");
        CloseDeviceLocked();
        return false;
    }

    ESP_LOGD(TAG, "selected pixel format: 0x%08lx", setformat.fmt.pix.pixelformat);

    if (ioctl(video_fd_, VIDIOC_S_FMT, &setformat) != 0) {
        ESP_LOGE(TAG, "VIDIOC_S_FMT failed, errno=%d(%s)", errno, strerror(errno));
        CloseDeviceLocked();
        return false;
    }

    frame_.width = setformat.fmt.pix.width;
    frame_.height = setformat.fmt.pix.height;

    struct v4l2_requestbuffers req = {};
    req.count = strcmp(video_device_name_.c_str(), ESP_VIDEO_MIPI_CSI_DEVICE_NAME) == 0 ? 2 : 1;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(video_fd_, VIDIOC_REQBUFS, &req) != 0) {
        ESP_LOGE(TAG, "VIDIOC_REQBUFS failed, errno=%d(%s)", errno, strerror(errno));
        CloseDeviceLocked();
        return false;
    }
    mmap_buffers_.resize(req.count);
    for (uint32_t i = 0; i < req.count; i++) {
        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(video_fd_, VIDIOC_QUERYBUF, &buf) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QUERYBUF failed, errno=%d(%s)", errno, strerror(errno));
            CloseDeviceLocked();
            return false;
        }
        void* start =
            mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, video_fd_, buf.m.offset);
        if (start == MAP_FAILED) {
            ESP_LOGE(TAG, "mmap failed, errno=%d(%s)", errno, strerror(errno));
            CloseDeviceLocked();
            return false;
        }
        mmap_buffers_[i].start = start;
        mmap_buffers_[i].length = buf.length;

        if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QBUF failed, errno=%d(%s)", errno, strerror(errno));
            CloseDeviceLocked();
            return false;
        }
    }

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(video_fd_, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "VIDIOC_STREAMON failed, errno=%d(%s)", errno, strerror(errno));
        CloseDeviceLocked();
        return false;
    }

#ifdef CONFIG_ESP_VIDEO_ENABLE_ISP_VIDEO_DEVICE
    init_in_progress_ = true;
    xTaskCreate(
        [](void* arg) {
            Esp32Camera* self = static_cast<Esp32Camera*>(arg);
            uint16_t capture_count = 0;
            TickType_t start = xTaskGetTickCount();
            TickType_t duration = 5000 / portTICK_PERIOD_MS;  // 5s
            while ((xTaskGetTickCount() - start) < duration) {
                struct v4l2_buffer buf = {};
                buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
                buf.memory = V4L2_MEMORY_MMAP;
                if (ioctl(self->video_fd_, VIDIOC_DQBUF, &buf) != 0) {
                    ESP_LOGE(TAG, "VIDIOC_DQBUF failed during init");
                    vTaskDelay(10 / portTICK_PERIOD_MS);
                    continue;
                }
                if (ioctl(self->video_fd_, VIDIOC_QBUF, &buf) != 0) {
                    ESP_LOGE(TAG, "VIDIOC_QBUF failed during init");
                }
                capture_count++;
            }
            ESP_LOGI(TAG, "Camera init success, captured %d frames in %dms", capture_count,
                     (xTaskGetTickCount() - start) * portTICK_PERIOD_MS);
            self->streaming_on_ = true;
            self->init_in_progress_ = false;
            vTaskDelete(NULL);
        },
        "CameraInitTask", 4096, this, 5, nullptr);
#else
    ESP_LOGI(TAG, "Camera init success");
    streaming_on_ = true;
#endif  // CONFIG_ESP_VIDEO_ENABLE_ISP_VIDEO_DEVICE

    return true;
}

bool Esp32Camera::EnsureReadyLocked() {
    if (streaming_on_ && video_fd_ >= 0) {
        return true;
    }
    if (init_in_progress_) {
        return false;
    }
    if (video_device_name_.empty()) {
        const char* name = ResolveVideoDeviceName();
        if (name) {
            video_device_name_ = name;
        }
    }
    if (video_device_name_.empty()) {
        return false;
    }

    int64_t now = esp_timer_get_time();
    if (now - last_init_attempt_us_ < kInitRetryIntervalUs) {
        return false;
    }
    last_init_attempt_us_ = now;

    ESP_LOGW(TAG, "Camera not ready; retrying open/start for %s", video_device_name_.c_str());
    return OpenAndStartLocked(video_device_name_.c_str());
}

Esp32Camera::~Esp32Camera() {
    std::lock_guard<std::mutex> lock(capture_mutex_);
    CloseDeviceLocked();
    if (video_inited_) {
        esp_video_deinit();
        video_inited_ = false;
    }
}

void Esp32Camera::SetExplainUrl(const std::string& url, const std::string& token) {
    explain_url_ = url;
    explain_token_ = token;
}

bool Esp32Camera::Capture() {
    std::lock_guard<std::mutex> lock(capture_mutex_);

    if (encoder_thread_.joinable()) {
        encoder_thread_.join();
    }

    if (!streaming_on_ || video_fd_ < 0) {
        if (enabled_) {
            (void)EnsureReadyLocked();
        }
        int64_t now = esp_timer_get_time();
        if (now - s_last_capture_warn_us > kCaptureWarnIntervalUs) {
            s_last_capture_warn_us = now;
            ESP_LOGW(TAG, "Capture: Camera not ready (streaming_on=%d, video_fd=%d)", streaming_on_,
                     video_fd_);
        }
        return false;
    }

    if (!CaptureFrameFromSensor()) {
        ESP_LOGW(TAG, "Capture: Failed to capture frame from sensor");
        return false;
    }

    UpdateDisplay();
    ProcessFaceDetection();

    return true;
}

bool Esp32Camera::CaptureFrameFromSensor() {
    // Dequeue one buffer; retry briefly if the driver has no frame ready yet.
    static constexpr int kMaxTries = 8;
    for (int attempt = 0; attempt < kMaxTries; ++attempt) {
        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;

        if (ioctl(video_fd_, VIDIOC_DQBUF, &buf) != 0) {
            int err = errno;
            if (err == EAGAIN || err == EINTR) {
                vTaskDelay(pdMS_TO_TICKS(1));
                continue;
            }
            ESP_LOGE(TAG, "VIDIOC_DQBUF failed, errno=%d(%s)", err, strerror(err));
            return false;
        }

        bool ok = CopyFrameToMemory(buf);

        if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
            int err = errno;
            ESP_LOGE(TAG, "VIDIOC_QBUF failed, errno=%d(%s)", err, strerror(err));
        }

        return ok;
    }

    ESP_LOGW(TAG, "CaptureFrameFromSensor: timed out waiting for a frame");
    return false;
}

bool Esp32Camera::CopyFrameToMemory(const struct v4l2_buffer& buf) {
    if (frame_.data) {
        heap_caps_free(frame_.data);
        frame_.data = nullptr;
        frame_.format = 0;
    }

    frame_.len = buf.bytesused;
    frame_.data = (uint8_t*)heap_caps_malloc(frame_.len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!frame_.data) {
        ESP_LOGE(TAG, "Failed to allocate frame buffer");
        return false;
    }

    switch (sensor_format_) {
        case V4L2_PIX_FMT_RGB565:
        case V4L2_PIX_FMT_RGB24:
        case V4L2_PIX_FMT_YUYV:
#ifdef CONFIG_ENABLE_CAMERA_ENDIANNESS_SWAP
        {
            auto src16 = (uint16_t*)mmap_buffers_[buf.index].start;
            auto dst16 = (uint16_t*)frame_.data;
            size_t count = mmap_buffers_[buf.index].length / 2;
            for (size_t i = 0; i < count; i++) {
                dst16[i] = __builtin_bswap16(src16[i]);
            }
        }
#else
            memcpy(frame_.data, mmap_buffers_[buf.index].start, frame_.len);
#endif
            frame_.format = sensor_format_;
            break;

        case V4L2_PIX_FMT_YUV422P:
            // This format is actually YUYV, not planar
            frame_.format = V4L2_PIX_FMT_YUYV;
#ifdef CONFIG_ENABLE_CAMERA_ENDIANNESS_SWAP
            {
                auto src16 = (uint16_t*)mmap_buffers_[buf.index].start;
                auto dst16 = (uint16_t*)frame_.data;
                size_t count = mmap_buffers_[buf.index].length / 2;
                for (size_t i = 0; i < count; i++) {
                    dst16[i] = __builtin_bswap16(src16[i]);
                }
            }
#else
            memcpy(frame_.data, mmap_buffers_[buf.index].start, frame_.len);
#endif
            break;

        case V4L2_PIX_FMT_RGB565X:
            // Big-endian RGB565 needs byte swap
            {
                auto src16 = (uint16_t*)mmap_buffers_[buf.index].start;
                auto dst16 = (uint16_t*)frame_.data;
                size_t pixel_count = (size_t)frame_.width * (size_t)frame_.height;
                for (size_t i = 0; i < pixel_count; i++) {
                    dst16[i] = __builtin_bswap16(src16[i]);
                }
                frame_.format = V4L2_PIX_FMT_RGB565;
            }
            break;

        default:
            ESP_LOGE(TAG, "Unsupported sensor format: 0x%08lx", sensor_format_);
            return false;
    }

    ESP_LOGD(TAG, "Frame captured: len=%d, width=%d, height=%d, fmt=0x%08lx", frame_.len,
             frame_.width, frame_.height, frame_.format);
    ESP_LOG_BUFFER_HEXDUMP(TAG, frame_.data, MIN(frame_.len, 64), ESP_LOG_DEBUG);

    return true;
}

void Esp32Camera::UpdateDisplay() {
    auto display = dynamic_cast<LvglDisplay*>(Board::GetInstance().GetDisplay());
    if (!display || !frame_.data) {
        return;
    }

    int64_t now = esp_timer_get_time();
    if (now - last_display_update_time_ < kDisplayUpdateIntervalUs) {
        return;
    }
    last_display_update_time_ = now;

    uint16_t w = frame_.width;
    uint16_t h = frame_.height;
    size_t stride = ((w * 2) + 3) & ~3;  // 4-byte aligned
    lv_color_format_t color_format = LV_COLOR_FORMAT_RGB565;
    size_t display_size = w * h * 2;  // RGB565 is always 2 bytes per pixel

    std::unique_ptr<LvglImage> image;

    if (frame_.format == V4L2_PIX_FMT_RGB565) {
        // LVGL expects RGB565 in native CPU order.
        // The panel/transport byte order should be handled by the display driver
        // (e.g. lvgl_port display_cfg.flags.swap_bytes).
        uint8_t* display_data =
            (uint8_t*)heap_caps_malloc(display_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!display_data) {
            ESP_LOGW(TAG, "Failed to allocate display buffer for RGB565");
#if CONFIG_ENABLE_FACE_OVERLAY
            display->ClearCameraOverlay();
#endif
            return;
        }

        memcpy(display_data, frame_.data, display_size);
        image = std::make_unique<LvglAllocatedImage>(display_data, display_size, w, h, stride,
                                                     color_format);
    } else {
        uint8_t* display_data =
            (uint8_t*)heap_caps_malloc(display_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!display_data) {
            ESP_LOGW(TAG, "Failed to allocate display buffer");
#if CONFIG_ENABLE_FACE_OVERLAY
            display->ClearCameraOverlay();
#endif
            return;
        }

        if (frame_.format == V4L2_PIX_FMT_RGB24) {
            const uint8_t* src = frame_.data;
            uint16_t* dst16 = (uint16_t*)display_data;
            size_t pixel_count = (size_t)w * (size_t)h;
            for (size_t i = 0; i < pixel_count; i++) {
                uint8_t r = src[i * 3 + 0];
                uint8_t g = src[i * 3 + 1];
                uint8_t b = src[i * 3 + 2];
                uint16_t rgb565 = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
                dst16[i] = rgb565;
            }
        } else if (frame_.format == V4L2_PIX_FMT_YUYV) {
            uint16_t* dst16 = (uint16_t*)display_data;
            ConvertYUYVToRGB565(frame_.data, dst16, w, h);
        } else {
            heap_caps_free(display_data);
            ESP_LOGW(TAG, "Unsupported format for display: 0x%08lx", frame_.format);
#if CONFIG_ENABLE_FACE_OVERLAY
            display->ClearCameraOverlay();
#endif
            return;
        }

        image = std::make_unique<LvglAllocatedImage>(display_data, display_size, w, h, stride,
                                                     color_format);
    }

    if (!image) {
#if CONFIG_ENABLE_FACE_OVERLAY
        display->ClearCameraOverlay();
#endif
        return;
    }

    display->ShowCam(std::move(image));

#if CONFIG_ENABLE_FACE_OVERLAY
    if (overlay_provider_) {
        auto overlay = overlay_provider_();
        if (overlay && !overlay->faces.empty()) {
            ESP_LOGD(TAG, "Overlay provider returned %u faces (frame=%ux%u)",
                     (unsigned int)overlay->faces.size(), overlay->frame_width,
                     overlay->frame_height);
            display->UpdateCameraOverlay(*overlay);
        } else {
            ESP_LOGD(TAG, "Overlay provider returned no faces or empty overlay");
            display->ClearCameraOverlay();
        }
    } else {
        ESP_LOGD(TAG, "No overlay provider set");
        display->ClearCameraOverlay();
    }
#endif
}

void Esp32Camera::ConvertYUYVToRGB565(const uint8_t* src, uint16_t* dst, uint16_t width,
                                      uint16_t height) {
    // YUYV format: Y0 U Y1 V (4 bytes = 2 pixels)
    // Convert to RGB565 using BT.601 color space conversion
    size_t pixel_count = (size_t)width * (size_t)height;
    size_t src_idx = 0;

    auto clamp = [](int v) -> uint8_t { return (v < 0) ? 0 : ((v > 255) ? 255 : (uint8_t)v); };

    for (size_t i = 0; i < pixel_count; i += 2) {
        // Read YUYV macro pixel (2 pixels)
        int y0 = src[src_idx + 0];
        int u = src[src_idx + 1];
        int y1 = src[src_idx + 2];
        int v = src[src_idx + 3];
        src_idx += 4;

        // BT.601 conversion
        int c0 = y0 - 16;
        int c1 = y1 - 16;
        int d = u - 128;
        int e = v - 128;

        // First pixel
        int r0 = (298 * c0 + 409 * e + 128) >> 8;
        int g0 = (298 * c0 - 100 * d - 208 * e + 128) >> 8;
        int b0 = (298 * c0 + 516 * d + 128) >> 8;

        // Second pixel
        int r1 = (298 * c1 + 409 * e + 128) >> 8;
        int g1 = (298 * c1 - 100 * d - 208 * e + 128) >> 8;
        int b1 = (298 * c1 + 516 * d + 128) >> 8;

        // Clamp and pack to RGB565
        uint8_t cr0 = clamp(r0), cg0 = clamp(g0), cb0 = clamp(b0);
        uint8_t cr1 = clamp(r1), cg1 = clamp(g1), cb1 = clamp(b1);

        dst[i + 0] = (uint16_t)(((cr0 >> 3) << 11) | ((cg0 >> 2) << 5) | (cb0 >> 3));
        dst[i + 1] = (uint16_t)(((cr1 >> 3) << 11) | ((cg1 >> 2) << 5) | (cb1 >> 3));
    }
}

void Esp32Camera::ProcessFaceDetection() {
#if CONFIG_ENABLE_FACE_DETECTION || CONFIG_ENABLE_FACE_RECOGNITION
    static uint32_t frame_count = 0;
    frame_count++;

    if (frame_count % 30 == 1) {  // Log every 30th frame to avoid spam
        ESP_LOGI(TAG, "ProcessFaceDetection: frame#%lu (data=%p, len=%d, callback=%s)", frame_count,
                 frame_.data, frame_.len, face_frame_callback_ ? "SET" : "NOT_SET");
    }

    if (!frame_.data || frame_.len == 0) {
        ESP_LOGW(TAG, "ProcessFaceDetection: No frame data available");
        return;
    }

    // Map V4L2 format to DL image type for face detection
    dl::image::pix_type_t pix_type;
    size_t bytes_per_pixel;
    bool needs_conversion = false;

    switch (frame_.format) {
        case V4L2_PIX_FMT_RGB565:
            pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB565;
            bytes_per_pixel = 2;
            break;
        case V4L2_PIX_FMT_RGB24:
            pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB888;
            bytes_per_pixel = 3;
            break;
        case V4L2_PIX_FMT_YUYV:
            // YUYV needs conversion to RGB565 for face detection
            pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB565;
            bytes_per_pixel = 2;
            needs_conversion = true;
            break;
        default:
            ESP_LOGW(TAG, "Unsupported frame format for face detection: 0x%08lx", frame_.format);
            return;
    }

    size_t frame_size = frame_.width * frame_.height * bytes_per_pixel;
    uint8_t* frame_copy =
        (uint8_t*)heap_caps_malloc(frame_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (!frame_copy) {
        ESP_LOGW(TAG, "Failed to allocate frame copy for face detection (size: %zu)", frame_size);
        return;
    }

    if (needs_conversion) {
        ConvertYUYVToRGB565(frame_.data, (uint16_t*)frame_copy, frame_.width, frame_.height);
        ESP_LOGD(TAG, "Converted YUYV to RGB565 for face detection");
    } else {
        memcpy(frame_copy, frame_.data, frame_size);
    }

    dl::image::img_t img;
    img.data = frame_copy;  // FaceService will free this
    img.width = frame_.width;
    img.height = frame_.height;
    img.pix_type = pix_type;

    if (face_frame_callback_) {
        ESP_LOGD(TAG, "Calling face_frame_callback with frame %dx%d format=0x%lx", frame_.width,
                 frame_.height, frame_.format);
        if (!face_frame_callback_(img)) {
            ESP_LOGD(TAG, "Face processing busy, frame dropped");
        }
    } else {
        ESP_LOGW(TAG, "No face_frame_callback set, freeing frame buffer");
        heap_caps_free(frame_copy);
    }
#endif
}

bool Esp32Camera::SetHMirror(bool enabled) {
    if (video_fd_ < 0)
        return false;
    struct v4l2_ext_controls ctrls = {};
    struct v4l2_ext_control ctrl = {};
    ctrl.id = V4L2_CID_HFLIP;
    ctrl.value = enabled ? 1 : 0;
    ctrls.ctrl_class = V4L2_CTRL_CLASS_USER;
    ctrls.count = 1;
    ctrls.controls = &ctrl;
    if (ioctl(video_fd_, VIDIOC_S_EXT_CTRLS, &ctrls) != 0) {
        ESP_LOGE(TAG, "set HFLIP failed");
        return false;
    }
    return true;
}

bool Esp32Camera::SetVFlip(bool enabled) {
    if (video_fd_ < 0)
        return false;
    struct v4l2_ext_controls ctrls = {};
    struct v4l2_ext_control ctrl = {};
    ctrl.id = V4L2_CID_VFLIP;
    ctrl.value = enabled ? 1 : 0;
    ctrls.ctrl_class = V4L2_CTRL_CLASS_USER;
    ctrls.count = 1;
    ctrls.controls = &ctrl;
    if (ioctl(video_fd_, VIDIOC_S_EXT_CTRLS, &ctrls) != 0) {
        ESP_LOGE(TAG, "set VFLIP failed");
        return false;
    }
    return true;
}

/**
 * @brief 将摄像头捕获的图像发送到远程服务器进行AI分析和解释
 *
 * 该函数将当前摄像头缓冲区中的图像编码为JPEG格式，并通过HTTP POST请求
 * 以multipart/form-data的形式发送到指定的解释服务器。服务器将根据提供的
 * 问题对图像进行AI分析并返回结果。
 *
 * 实现特点：
 * - 使用独立线程编码JPEG，与主线程分离
 * - 采用分块传输编码(chunked transfer encoding)优化内存使用
 * - 通过队列机制实现编码线程和发送线程的数据同步
 * - 支持设备ID、客户端ID和认证令牌的HTTP头部配置
 *
 * @param question 要向AI提出的关于图像的问题，将作为表单字段发送
 * @return std::string 服务器返回的JSON格式响应字符串
 *         成功时包含AI分析结果，失败时包含错误信息
 *         格式示例：{"success": true, "result": "分析结果"}
 *                  {"success": false, "message": "错误信息"}
 *
 * @note 调用此函数前必须先调用SetExplainUrl()设置服务器URL
 * @note 函数会等待之前的编码线程完成后再开始新的处理
 * @warning 如果摄像头缓冲区为空或网络连接失败，将返回错误信息
 */
std::string Esp32Camera::Explain(const std::string& question) {
    if (explain_url_.empty()) {
        throw std::runtime_error("Image explain URL or token is not set");
    }

    // 创建局部的 JPEG 队列, 40 entries is about to store 512 * 40 = 20480 bytes of JPEG data
    QueueHandle_t jpeg_queue = xQueueCreate(40, sizeof(JpegChunk));
    if (jpeg_queue == nullptr) {
        ESP_LOGE(TAG, "Failed to create JPEG queue");
        throw std::runtime_error("Failed to create JPEG queue");
    }

    // We spawn a thread to encode the image to JPEG using optimized encoder (cost about 500ms and
    // 8KB SRAM)
    encoder_thread_ = std::thread([this, jpeg_queue]() {
        uint16_t w = frame_.width ? frame_.width : 320;
        uint16_t h = frame_.height ? frame_.height : 240;
        v4l2_pix_fmt_t enc_fmt = frame_.format;
        image_to_jpeg_cb(
            frame_.data, frame_.len, w, h, enc_fmt, 80,
            [](void* arg, size_t index, const void* data, size_t len) -> size_t {
                auto jpeg_queue = (QueueHandle_t)arg;
                JpegChunk chunk = {
                    .data = (uint8_t*)heap_caps_aligned_alloc(16, len, MALLOC_CAP_SPIRAM),
                    .len = len};
                memcpy(chunk.data, data, len);
                xQueueSend(jpeg_queue, &chunk, portMAX_DELAY);
                return len;
            },
            jpeg_queue);
    });

    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(3);
    // 构造multipart/form-data请求体
    std::string boundary = "----ESP32_CAMERA_BOUNDARY";

    // 配置HTTP客户端，使用分块传输编码
    http->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
    http->SetHeader("Client-Id", Board::GetInstance().GetUuid().c_str());
    if (!explain_token_.empty()) {
        http->SetHeader("Authorization", "Bearer " + explain_token_);
    }
    http->SetHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
    http->SetHeader("Transfer-Encoding", "chunked");
    if (!http->Open("POST", explain_url_)) {
        ESP_LOGE(TAG, "Failed to connect to explain URL");
        // Clear the queue
        encoder_thread_.join();
        JpegChunk chunk;
        while (xQueueReceive(jpeg_queue, &chunk, portMAX_DELAY) == pdPASS) {
            if (chunk.data != nullptr) {
                heap_caps_free(chunk.data);
            } else {
                break;
            }
        }
        vQueueDelete(jpeg_queue);
        throw std::runtime_error("Failed to connect to explain URL");
    }

    {
        // 第一块：question字段
        std::string question_field;
        question_field += "--" + boundary + "\r\n";
        question_field += "Content-Disposition: form-data; name=\"question\"\r\n";
        question_field += "\r\n";
        question_field += question + "\r\n";
        http->Write(question_field.c_str(), question_field.size());
    }
    {
        // 第二块：文件字段头部
        std::string file_header;
        file_header += "--" + boundary + "\r\n";
        file_header += "Content-Disposition: form-data; name=\"file\"; filename=\"camera.jpg\"\r\n";
        file_header += "Content-Type: image/jpeg\r\n";
        file_header += "\r\n";
        http->Write(file_header.c_str(), file_header.size());
    }

    // 第三块：JPEG数据
    size_t total_sent = 0;
    while (true) {
        JpegChunk chunk;
        if (xQueueReceive(jpeg_queue, &chunk, portMAX_DELAY) != pdPASS) {
            ESP_LOGE(TAG, "Failed to receive JPEG chunk");
            break;
        }
        if (chunk.data == nullptr) {
            break;  // The last chunk
        }
        http->Write((const char*)chunk.data, chunk.len);
        total_sent += chunk.len;
        heap_caps_free(chunk.data);
    }
    // Wait for the encoder thread to finish
    encoder_thread_.join();
    // 清理队列
    vQueueDelete(jpeg_queue);

    {
        // 第四块：multipart尾部
        std::string multipart_footer;
        multipart_footer += "\r\n--" + boundary + "--\r\n";
        http->Write(multipart_footer.c_str(), multipart_footer.size());
    }
    // 结束块
    http->Write("", 0);

    if (http->GetStatusCode() != 200) {
        ESP_LOGE(TAG, "Failed to upload photo, status code: %d", http->GetStatusCode());
        throw std::runtime_error("Failed to upload photo");
    }

    std::string result = http->ReadAll();
    http->Close();

    http->Close();

    // Get remain task stack size
    size_t remain_stack_size = uxTaskGetStackHighWaterMark(nullptr);
    ESP_LOGI(
        TAG,
        "Explain image size=%d bytes, compressed size=%d, remain stack size=%d, question=%s\n%s",
        (int)frame_.len, (int)total_sent, (int)remain_stack_size, question.c_str(), result.c_str());
    return result;
}
