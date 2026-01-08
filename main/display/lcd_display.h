#ifndef LCD_DISPLAY_H
#define LCD_DISPLAY_H

#include "gif/lvgl_gif.h"
#include "lvgl_display.h"

#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <font_emoji.h>

#include <memory>
#include <string>
#include <vector>

class LcdDisplay : public LvglDisplay {
protected:
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;

    lv_draw_buf_t draw_buf_;
    lv_obj_t *status_bar_ = nullptr;
    lv_obj_t *content_ = nullptr;
    lv_obj_t *container_ = nullptr;
    lv_obj_t *side_bar_ = nullptr;
    lv_obj_t *image_view_ = nullptr;
    lv_obj_t *emoji_label_ = nullptr;
    lv_obj_t *emoji_image_ = nullptr;
    std::unique_ptr<LvglGif> gif_controller_ = nullptr;
    lv_obj_t *emoji_box_ = nullptr;
    lv_obj_t *chat_message_label_ = nullptr;
    std::string last_emotion_ = "";

    std::unique_ptr<LvglImage> image_cached_ = nullptr;
    bool image_view_visible_ = false;
    bool camera_mode_ = false;

    // WeChat style camera bubble (for continuous camera preview)
    lv_obj_t *camera_bubble_ = nullptr;
    lv_obj_t *camera_image_ = nullptr;

    std::vector<lv_obj_t *> camera_overlay_boxes_;
    std::vector<lv_obj_t *> camera_overlay_labels_;
    uint16_t camera_frame_width_ = 0;
    uint16_t camera_frame_height_ = 0;
    lv_coord_t camera_scaled_width_ = 0;
    lv_coord_t camera_scaled_height_ = 0;
    bool mirror_x_ = false;
    bool mirror_y_ = false;
    bool swap_xy_ = false;
    void ResetCameraOverlay();
    void EnsureOverlayCapacity(size_t required);
    void DestroyCameraOverlayObjects();

    esp_timer_handle_t image_auto_hide_timer_ = nullptr;

    void InitializeLcdThemes();
    void SetupUI();
    virtual bool Lock(int timeout_ms = 0) override;
    virtual void Unlock() override;

protected:
    // 添加protected构造函数
    LcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
               int height);

public:
    ~LcdDisplay();
    virtual void SetEmotion(const char *emotion) override;
    virtual void SetChatMessage(const char *role, const char *content) override;
    virtual void SetImage(std::unique_ptr<LvglImage> image) override;
    virtual bool TrySetImage(std::unique_ptr<LvglImage> image) override;
    virtual void ClearImage() override;

    virtual void ShowCam(std::unique_ptr<LvglImage> image) override;
    virtual void HideCam() override;

    virtual void UpdateCameraOverlay(const CameraOverlay &overlay) override;
    virtual void ClearCameraOverlay() override;

    virtual void SetTheme(Theme *theme) override;
};

// SPI LCD显示器
class SpiLcdDisplay : public LcdDisplay {
public:
    SpiLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
                  int height, int offset_x, int offset_y, bool mirror_x, bool mirror_y,
                  bool swap_xy);
};

// RGB LCD显示器
class RgbLcdDisplay : public LcdDisplay {
public:
    RgbLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
                  int height, int offset_x, int offset_y, bool mirror_x, bool mirror_y,
                  bool swap_xy);
};

// MIPI LCD显示器
class MipiLcdDisplay : public LcdDisplay {
public:
    MipiLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
                   int height, int offset_x, int offset_y, bool mirror_x, bool mirror_y,
                   bool swap_xy);
};

#endif  // LCD_DISPLAY_H
