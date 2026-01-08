#pragma once

#include "display/lcd_display.h"
#include <esp_timer.h>
#include <vector>
#include <string>

/**
 * @brief Electron Bot GIF表情显示类
 * 继承SpiLcdDisplay，使用EmojiCollection管理GIF表情
 */
class GifDisplay : public SpiLcdDisplay
{
public:
    /**
     * @brief 构造函数，参数与SpiLcdDisplay相同
     */
    GifDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
               int height, int offset_x, int offset_y, bool mirror_x, bool mirror_y, bool swap_xy);

    virtual ~GifDisplay();

    // 重写聊天消息设置方法
    virtual void SetChatMessage(const char *role, const char *content) override;

    // 重写SetEmotion để kiểm soát idle animation
    virtual void SetEmotion(const char *emotion) override;

private:
    void InitializeEyesEmojis();
    void SetupChatMessageLabel();
    void StartIdleAnimation();
    void StopIdleAnimation();
    void NextIdleEmotion();
    static void IdleTimerCallback(void *arg);

    // Idle animation state
    esp_timer_handle_t idle_timer_ = nullptr;
    std::vector<std::string> idle_emotions_;
    size_t current_idle_index_ = 0;
    bool is_idle_mode_ = false;
};