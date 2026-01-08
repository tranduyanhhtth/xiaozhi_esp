#include "application.h"
#include "assets/lang_config.h"
#include "button.h"
#include "codecs/no_audio_codec.h"
#include "config.h"
#include "device_state_event.h"
#include "display/lcd_display.h"
#include "esp32_camera.h"
#include "gif_display.h"
#include "lamp_controller.h"
#include "led/gpio_led.h"
#include "led/single_led.h"
#include "mcp_server.h"
#include "settings.h"
#include "system_reset.h"
#include "wifi_board.h"

#include <driver/i2c_master.h>
#include <driver/spi_common.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <wifi_station.h>
#include <atomic>

#if defined(LCD_TYPE_ILI9341_SERIAL)
#include "esp_lcd_ili9341.h"
#endif

#if defined(LCD_TYPE_GC9A01_SERIAL)
#include "esp_lcd_gc9a01.h"
static const gc9a01_lcd_init_cmd_t gc9107_lcd_init_cmds[] = {
    //  {cmd, { data }, data_size, delay_ms}
    {0xfe, (uint8_t[]){0x00}, 0, 0},
    {0xef, (uint8_t[]){0x00}, 0, 0},
    {0xb0, (uint8_t[]){0xc0}, 1, 0},
    {0xb1, (uint8_t[]){0x80}, 1, 0},
    {0xb2, (uint8_t[]){0x27}, 1, 0},
    {0xb3, (uint8_t[]){0x13}, 1, 0},
    {0xb6, (uint8_t[]){0x19}, 1, 0},
    {0xb7, (uint8_t[]){0x05}, 1, 0},
    {0xac, (uint8_t[]){0xc8}, 1, 0},
    {0xab, (uint8_t[]){0x0f}, 1, 0},
    {0x3a, (uint8_t[]){0x05}, 1, 0},
    {0xb4, (uint8_t[]){0x04}, 1, 0},
    {0xa8, (uint8_t[]){0x08}, 1, 0},
    {0xb8, (uint8_t[]){0x08}, 1, 0},
    {0xea, (uint8_t[]){0x02}, 1, 0},
    {0xe8, (uint8_t[]){0x2A}, 1, 0},
    {0xe9, (uint8_t[]){0x47}, 1, 0},
    {0xe7, (uint8_t[]){0x5f}, 1, 0},
    {0xc6, (uint8_t[]){0x21}, 1, 0},
    {0xc7, (uint8_t[]){0x15}, 1, 0},
    {0xf0,
     (uint8_t[]){0x1D, 0x38, 0x09, 0x4D, 0x92, 0x2F, 0x35, 0x52, 0x1E, 0x0C, 0x04, 0x12, 0x14,
                 0x1f},
     14, 0},
    {0xf1,
     (uint8_t[]){0x16, 0x40, 0x1C, 0x54, 0xA9, 0x2D, 0x2E, 0x56, 0x10, 0x0D, 0x0C, 0x1A, 0x14,
                 0x1E},
     14, 0},
    {0xf4, (uint8_t[]){0x00, 0x00, 0xFF}, 3, 0},
    {0xba, (uint8_t[]){0xFF, 0xFF}, 2, 0},
};
#endif

#define TAG "CompactWifiBoardS3Cam"

class CompactWifiBoardS3Cam : public WifiBoard {
private:
    Button boot_button_;
    Button volume_up_button_;
    Button volume_down_button_;
#if CONFIG_USE_EMOTE_MESSAGE_STYLE
    GifDisplay* display_;
#else
    LcdDisplay* display_;
#endif
    Button camera_toggle_button_;
    Esp32Camera* camera_;
    GpioLed* camera_status_led_ = nullptr;
    std::atomic<bool> camera_preview_running_{false};
    std::atomic<bool> camera_preview_paused_for_chat_{false};
    TaskHandle_t camera_preview_task_ = nullptr;

    int64_t last_volume_up_click_us_ = 0;
    int64_t last_volume_down_click_us_ = 0;
    int64_t last_camera_toggle_click_us_ = 0;
    bool buttons_ready_ = false;

    static void CameraPreviewTask(void* arg) {
        auto* self = static_cast<CompactWifiBoardS3Cam*>(arg);
        ESP_LOGI(TAG, "CameraPreviewTask loop started (camera=%p)", self->camera_);
        uint32_t capture_count = 0;
        uint32_t fail_streak = 0;
        while (self->camera_preview_running_.load()) {
            if (self->camera_ != nullptr && self->camera_->IsEnabled()) {
                bool capture_result = self->camera_->Capture();
                ++capture_count;
                fail_streak = capture_result ? 0 : (fail_streak + 1);

                // Avoid a tight loop when the camera isn't ready; let other tasks run.
                if (!capture_result) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                }

                // Log at a low rate; if capture is failing continuously, this keeps logs usable.
                if (capture_count % 200 == 0 || (fail_streak > 0 && (fail_streak % 200 == 0))) {
                    ESP_LOGI(TAG, "Camera capture: count=%lu ok=%d fail_streak=%lu", capture_count,
                             capture_result, (unsigned long)fail_streak);
                }
            } else {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
        }
        ESP_LOGI(TAG, "CameraPreviewTask loop ended, deleting task");
        self->camera_preview_task_ = nullptr;
        vTaskDelete(nullptr);
    }

    void StartCameraPreview() {
        if (camera_preview_running_.load()) {
            ESP_LOGI(TAG, "Camera preview already running");
            return;
        }
        camera_preview_running_ = true;
        ESP_LOGI(TAG, "Starting camera preview task...");
        if (xTaskCreatePinnedToCore(CameraPreviewTask, "cam_preview", 4096, this, 5,
                                    &camera_preview_task_, 0) != pdPASS) {
            camera_preview_running_ = false;
            camera_preview_task_ = nullptr;
            ESP_LOGE(TAG, "Failed to start camera preview task");
        } else {
            ESP_LOGI(TAG, "Camera preview task started successfully");
        }
    }

    void StopCameraPreview() {
        if (!camera_preview_running_.load()) {
            return;
        }
        camera_preview_running_ = false;
        for (int i = 0; i < 50 && camera_preview_task_ != nullptr; ++i) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }

        if (display_ != nullptr) {
            display_->HideCam();
        }
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_MOSI_PIN;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = DISPLAY_CLK_PIN;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeLcdDisplay() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;
        // 液晶屏控制IO初始化
        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_CS_PIN;
        io_config.dc_gpio_num = DISPLAY_DC_PIN;
        io_config.spi_mode = DISPLAY_SPI_MODE;
        io_config.pclk_hz = 20 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io));

        // 初始化液晶屏驱动芯片
        ESP_LOGD(TAG, "Install LCD driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = DISPLAY_RST_PIN;
        panel_config.rgb_ele_order = DISPLAY_RGB_ORDER;
        panel_config.bits_per_pixel = 16;
#if defined(LCD_TYPE_ILI9341_SERIAL)
        ESP_ERROR_CHECK(esp_lcd_new_panel_ili9341(panel_io, &panel_config, &panel));
#elif defined(LCD_TYPE_GC9A01_SERIAL)
        ESP_ERROR_CHECK(esp_lcd_new_panel_gc9a01(panel_io, &panel_config, &panel));
        gc9a01_vendor_config_t gc9107_vendor_config = {
            .init_cmds = gc9107_lcd_init_cmds,
            .init_cmds_size = sizeof(gc9107_lcd_init_cmds) / sizeof(gc9a01_lcd_init_cmd_t),
        };
#else
        ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io, &panel_config, &panel));
#endif

        esp_lcd_panel_reset(panel);
        vTaskDelay(pdMS_TO_TICKS(10));

        esp_lcd_panel_init(panel);
        esp_lcd_panel_disp_on_off(panel, true);
        esp_lcd_panel_invert_color(panel, DISPLAY_INVERT_COLOR);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
#ifdef LCD_TYPE_GC9A01_SERIAL
        panel_config.vendor_config = &gc9107_vendor_config;
#endif

#if CONFIG_USE_EMOTE_MESSAGE_STYLE
        display_ =
            new GifDisplay(panel_io, panel, DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X,
                           DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
#else
        display_ = new SpiLcdDisplay(panel_io, panel, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                     DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X,
                                     DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
#endif
    }

    void InitializeCamera() {
        static esp_cam_ctlr_dvp_pin_config_t dvp_pin_config = {
            .data_width = CAM_CTLR_DATA_WIDTH_8,
            .data_io =
                {
                    [0] = CAMERA_PIN_D0,
                    [1] = CAMERA_PIN_D1,
                    [2] = CAMERA_PIN_D2,
                    [3] = CAMERA_PIN_D3,
                    [4] = CAMERA_PIN_D4,
                    [5] = CAMERA_PIN_D5,
                    [6] = CAMERA_PIN_D6,
                    [7] = CAMERA_PIN_D7,
                },
            .vsync_io = CAMERA_PIN_VSYNC,
            .de_io = CAMERA_PIN_HREF,
            .pclk_io = CAMERA_PIN_PCLK,
            .xclk_io = CAMERA_PIN_XCLK,
        };

        static esp_video_init_sccb_config_t sccb_config = {
            .init_sccb = true,
            .i2c_config =
                {
                    .port = 1,
                    .scl_pin = CAMERA_PIN_SIOC,
                    .sda_pin = CAMERA_PIN_SIOD,
                },
            .freq = 100000,
        };

        static esp_video_init_dvp_config_t dvp_config = {
            .sccb_config = sccb_config,
            .reset_pin = CAMERA_PIN_RESET,
            .pwdn_pin = CAMERA_PIN_PWDN,
            .dvp_pin = dvp_pin_config,
            .xclk_freq = XCLK_FREQ_HZ,
        };

        static esp_video_init_config_t video_config = {
            .dvp = &dvp_config,
        };

        camera_ = new Esp32Camera(video_config);
        camera_->SetHMirror(false);

        if (camera_status_led_) {
            camera_status_led_->SetBrightness(100);
            camera_status_led_->TurnOff();
        }
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting &&
                !WifiStation::GetInstance().IsConnected()) {
                ResetWifiConfiguration();
            }
            app.ToggleChatState();
        });

        boot_button_.OnLongPress([this]() {
            auto& app = Application::GetInstance();

            // Nếu đang starting và chưa có WiFi: chuyển sang chế độ thủ công
            if (app.GetDeviceState() == kDeviceStateStarting &&
                !WifiStation::GetInstance().IsConnected()) {
                ESP_LOGI(TAG,
                         "Boot button long pressed (3s), switching to manual WiFi config mode");
                Settings settings("wifi", true);
                settings.SetInt("force_ap", 1);
                settings.SetInt("manual_mode", 1);
                GetDisplay()->ShowNotification("Đang chuyển sang chế độ thủ công...");
                vTaskDelay(pdMS_TO_TICKS(1000));
                esp_restart();
            }
            // Nếu đã có WiFi: reset cấu hình WiFi và vào chế độ thủ công
            else {
                ESP_LOGI(TAG,
                         "Boot button long pressed (3s), resetting WiFi and entering manual mode");
                ResetWifiConfiguration();
            }
        });

        volume_up_button_.OnClick([this]() {
            if (!buttons_ready_)
                return;
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() + 10;
            if (volume > 100) {
                volume = 100;
            }
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_up_button_.OnLongPress([this]() {
            GetAudioCodec()->SetOutputVolume(100);
            GetDisplay()->ShowNotification(Lang::Strings::MAX_VOLUME);
        });

        volume_down_button_.OnClick([this]() {
            if (!buttons_ready_)
                return;
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() - 10;
            if (volume < 0) {
                volume = 0;
            }
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_down_button_.OnLongPress([this]() {
            GetAudioCodec()->SetOutputVolume(0);
            GetDisplay()->ShowNotification(Lang::Strings::MUTED);
        });

        camera_toggle_button_.OnClick([this]() {
            if (!buttons_ready_)
                return;
            if (!camera_)
                return;
            if (camera_->IsEnabled()) {
                StopCameraPreview();
                camera_->SetEnabled(false);
                if (display_) {
                    display_->SetImage(nullptr);
                }
                GetDisplay()->ShowNotification("Camera: OFF");
                ESP_LOGI(TAG, "Camera disabled by button");
                if (camera_status_led_) {
                    camera_status_led_->TurnOff();
                }
            } else {
                camera_->SetEnabled(true);
                StartCameraPreview();
                GetDisplay()->ShowNotification("Camera: ON");
                ESP_LOGI(TAG, "Camera enabled by button");
                if (camera_status_led_) {
                    camera_status_led_->SetBrightness(50);
                    camera_status_led_->TurnOn();
                }
            }
        });

        camera_toggle_button_.OnLongPress([this]() {
            if (!buttons_ready_)
                return;
            if (!camera_)
                return;

            last_camera_toggle_click_us_ = esp_timer_get_time();

            auto display = GetDisplay();
#if CONFIG_ENABLE_FACE_DETECTION || CONFIG_ENABLE_FACE_RECOGNITION
            auto& face_service = Application::GetInstance().GetFaceService();
#endif

            if (!camera_->IsEnabled()) {
                camera_->SetEnabled(true);
                if (!camera_preview_running_.load()) {
                    StartCameraPreview();
                }
                if (camera_status_led_) {
                    camera_status_led_->SetBrightness(50);
                    camera_status_led_->TurnOn();
                }
                if (display) {
                    display->ShowNotification("Camera: ON");
                }
            }

#if CONFIG_ENABLE_FACE_DETECTION || CONFIG_ENABLE_FACE_RECOGNITION
            face_service.Enable(true);

            esp_err_t err = face_service.EnrollNextFace();
            if (err == ESP_OK) {
                return;
            }
#else
            if (display) {
                display->ShowNotification("Face recognition not enabled", 3000);
            }
#endif
        });
    }

public:
    CompactWifiBoardS3Cam()
        : boot_button_(BOOT_BUTTON_GPIO, /*active_high=*/false,
                       /*long_press_time=*/3000, /*short_press_time=*/30,
                       /*enable_power_save=*/false),
          volume_up_button_(VOLUME_UP_BUTTON_GPIO, /*active_high=*/false,
                            /*long_press_time=*/1000, /*short_press_time=*/30,
                            /*enable_power_save=*/false),
          volume_down_button_(VOLUME_DOWN_BUTTON_GPIO, /*active_high=*/false,
                              /*long_press_time=*/1000, /*short_press_time=*/30,
                              /*enable_power_save=*/false),
          camera_toggle_button_(CAMERA_TOGGLE_BUTTON_GPIO, /*active_high=*/false,
                                /*long_press_time=*/1000, /*short_press_time=*/30,
                                /*enable_power_save=*/false) {
        InitializeSpi();
        InitializeLcdDisplay();
        InitializeButtons();
        if (CAMERA_ACTIVITY_LED_GPIO != GPIO_NUM_NC) {
            camera_status_led_ =
                new GpioLed(CAMERA_ACTIVITY_LED_GPIO, 0, LEDC_TIMER_1, LEDC_CHANNEL_1);
            camera_status_led_->SetBrightness(50);
            camera_status_led_->TurnOff();
        }
        InitializeCamera();
        if (DISPLAY_BACKLIGHT_PIN != GPIO_NUM_NC) {
            GetBacklight()->RestoreBrightness();
            GetBacklight()->SetBrightness(100, true);
        }
        buttons_ready_ = true;

        // Register state change listener to pause/resume camera during chat
        DeviceStateEventManager::GetInstance().RegisterStateChangeCallback(
            [this](DeviceState previous_state, DeviceState current_state) {
                // Pause camera preview when entering Listening or Speaking state to free resources
                // for audio processing
                if ((current_state == kDeviceStateListening ||
                     current_state == kDeviceStateSpeaking) &&
                    previous_state != kDeviceStateListening &&
                    previous_state != kDeviceStateSpeaking) {
                    if (camera_preview_running_.load()) {
                        ESP_LOGI(TAG,
                                 "Pausing camera preview to free resources for chat (state: %d)",
                                 current_state);
                        StopCameraPreview();
                        camera_preview_paused_for_chat_.store(true);
#if CONFIG_ENABLE_FACE_DETECTION || CONFIG_ENABLE_FACE_RECOGNITION
                        auto& face_service = Application::GetInstance().GetFaceService();
                        face_service.Enable(false);
#endif
                    }
                }
                // Resume camera preview when returning to Idle state
                else if (current_state == kDeviceStateIdle &&
                         camera_preview_paused_for_chat_.load()) {
                    ESP_LOGI(TAG, "Resuming camera preview after chat ended");
                    if (camera_ && camera_->IsEnabled()) {
                        StartCameraPreview();
#if CONFIG_ENABLE_FACE_DETECTION || CONFIG_ENABLE_FACE_RECOGNITION
                        auto& face_service = Application::GetInstance().GetFaceService();
                        face_service.Enable(true);
#endif
                    }
                    camera_preview_paused_for_chat_.store(false);
                }
            });
    }

    virtual Led* GetLed() override {
        static SingleLed led(BUILTIN_LED_GPIO);
        return &led;
    }

    virtual AudioCodec* GetAudioCodec() override {
#ifdef AUDIO_I2S_METHOD_SIMPLEX
        static NoAudioCodecSimplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
                                               AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK,
                                               AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_I2S_MIC_GPIO_SCK,
                                               AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN);
#else
        static NoAudioCodecDuplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
                                              AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS,
                                              AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN);
#endif
        return &audio_codec;
    }

    virtual Display* GetDisplay() override { return display_; }

    virtual Backlight* GetBacklight() override {
        if (DISPLAY_BACKLIGHT_PIN != GPIO_NUM_NC) {
            static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
            return &backlight;
        }
        return nullptr;
    }

    virtual Camera* GetCamera() override { return camera_; }
};

DECLARE_BOARD(CompactWifiBoardS3Cam);
