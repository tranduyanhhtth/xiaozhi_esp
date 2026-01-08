#include "gif_display.h"

#include <esp_log.h>
#include <cstring>

#include "display/lvgl_display/emoji_collection.h"
#include "display/lvgl_display/lvgl_image.h"
#include "display/lvgl_display/lvgl_theme.h"
#include "test_emoji_gif.h"

#define TAG "GifDisplay"

// Electron Bot表情GIF声明
LV_IMAGE_DECLARE(staticstate);
LV_IMAGE_DECLARE(sad);
LV_IMAGE_DECLARE(happy);
LV_IMAGE_DECLARE(scare);
LV_IMAGE_DECLARE(buxue);
LV_IMAGE_DECLARE(anger);

GifDisplay::GifDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
                       int height, int offset_x, int offset_y, bool mirror_x, bool mirror_y,
                       bool swap_xy)
    : SpiLcdDisplay(panel_io, panel, width, height, offset_x, offset_y, mirror_x, mirror_y,
                    swap_xy) {
    ESP_LOGI(TAG, "GifDisplay constructor started");

    // First: Initialize emoji collection and add to themes (no UI operations)
    InitializeEyesEmojis();
    ESP_LOGI(TAG, "Emoji collection initialized");

    // Second: Setup chat message label (configure existing UI element)
    SetupChatMessageLabel();
    ESP_LOGI(TAG, "Chat message label configured");

    // Third: Set theme (this triggers SetEmotion internally via base class)
    auto &theme_manager = LvglThemeManager::GetInstance();
    auto theme = theme_manager.GetTheme("dark");
    if (theme != nullptr) {
        SetTheme(theme);
        ESP_LOGI(TAG, "Theme set successfully");
    } else {
        ESP_LOGE(TAG, "Failed to get light theme!");
    }

    // Fourth: Setup idle animation với các GIF
    idle_emotions_ = {"staticstate", "cat"};
    current_idle_index_ = 0;

    // Tạo timer cho idle animation (5 giây mỗi gif)
    esp_timer_create_args_t timer_args = {};
    timer_args.callback = IdleTimerCallback;
    timer_args.arg = this;
    timer_args.dispatch_method = ESP_TIMER_TASK;
    timer_args.name = "idle_anim";
    esp_timer_create(&timer_args, &idle_timer_);

    // Bắt đầu idle animation
    StartIdleAnimation();

    ESP_LOGI(TAG, "GifDisplay constructor completed with idle animation");
}

GifDisplay::~GifDisplay() {
    StopIdleAnimation();
    if (idle_timer_ != nullptr) {
        esp_timer_delete(idle_timer_);
        idle_timer_ = nullptr;
    }
}

void GifDisplay::InitializeEyesEmojis() {
    ESP_LOGI(TAG, "初始化Eyes GIF表情");

    auto eyes_emoji_collection = std::make_shared<EmojiCollection>();

    // 中性/平静类表情 -> staticstate
    eyes_emoji_collection->AddEmoji(
        "staticstate", new LvglRawImage((void *)staticstate.data, staticstate.data_size));
    eyes_emoji_collection->AddEmoji(
        "neutral", new LvglRawImage((void *)staticstate.data, staticstate.data_size));
    eyes_emoji_collection->AddEmoji(
        "relaxed", new LvglRawImage((void *)staticstate.data, staticstate.data_size));
    eyes_emoji_collection->AddEmoji(
        "sleepy", new LvglRawImage((void *)staticstate.data, staticstate.data_size));
    eyes_emoji_collection->AddEmoji(
        "idle", new LvglRawImage((void *)staticstate.data, staticstate.data_size));

    // 积极/开心类表情 -> happy
    eyes_emoji_collection->AddEmoji("happy", new LvglRawImage((void *)happy.data, happy.data_size));
    eyes_emoji_collection->AddEmoji("laughing",
                                    new LvglRawImage((void *)happy.data, happy.data_size));
    eyes_emoji_collection->AddEmoji("funny", new LvglRawImage((void *)happy.data, happy.data_size));
    eyes_emoji_collection->AddEmoji("loving",
                                    new LvglRawImage((void *)happy.data, happy.data_size));
    eyes_emoji_collection->AddEmoji("confident",
                                    new LvglRawImage((void *)happy.data, happy.data_size));
    eyes_emoji_collection->AddEmoji("winking",
                                    new LvglRawImage((void *)happy.data, happy.data_size));
    eyes_emoji_collection->AddEmoji("cool", new LvglRawImage((void *)happy.data, happy.data_size));
    eyes_emoji_collection->AddEmoji("delicious",
                                    new LvglRawImage((void *)happy.data, happy.data_size));
    eyes_emoji_collection->AddEmoji("kissy", new LvglRawImage((void *)happy.data, happy.data_size));
    eyes_emoji_collection->AddEmoji("silly", new LvglRawImage((void *)happy.data, happy.data_size));

    // 悲伤类表情 -> sad
    // eyes_emoji_collection->AddEmoji(
    //     "sad", new LvglRawImage((void *)Mochi_buonngu.data, Mochi_buonngu.data_size));
    // eyes_emoji_collection->AddEmoji(
    //     "crying", new LvglRawImage((void *)Mochi_buonngu.data, Mochi_buonngu.data_size));

    // 愤怒类表情 -> anger
    eyes_emoji_collection->AddEmoji("anger", new LvglRawImage((void *)anger.data, anger.data_size));
    eyes_emoji_collection->AddEmoji("angry", new LvglRawImage((void *)anger.data, anger.data_size));

    // 惊讶类表情 -> scare
    eyes_emoji_collection->AddEmoji("scare", new LvglRawImage((void *)scare.data, scare.data_size));
    eyes_emoji_collection->AddEmoji("surprised",
                                    new LvglRawImage((void *)scare.data, scare.data_size));
    eyes_emoji_collection->AddEmoji("shocked",
                                    new LvglRawImage((void *)scare.data, scare.data_size));

    // 思考/困惑类表情 -> buxue
    eyes_emoji_collection->AddEmoji("buxue", new LvglRawImage((void *)buxue.data, buxue.data_size));
    eyes_emoji_collection->AddEmoji("thinking",
                                    new LvglRawImage((void *)buxue.data, buxue.data_size));
    eyes_emoji_collection->AddEmoji("confused",
                                    new LvglRawImage((void *)buxue.data, buxue.data_size));
    eyes_emoji_collection->AddEmoji("embarrassed",
                                    new LvglRawImage((void *)buxue.data, buxue.data_size));

    // 测试类表情->cat
    eyes_emoji_collection->AddEmoji("cat", new LvglRawImage((void *)cat.data, cat.data_size));

    // // Mochi_batngo
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_batngo", new LvglRawImage((void *)Mochi_batngo.data, Mochi_batngo.data_size));
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_batngo2", new LvglRawImage((void *)Mochi_batngo2.data, Mochi_batngo2.data_size));

    // // Mochi_boiroi
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_boiroi", new LvglRawImage((void *)Mochi_boiroi.data, Mochi_boiroi.data_size));

    // // Mochi_buon
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_buon", new LvglRawImage((void *)Mochi_buon.data, Mochi_buon.data_size));

    // Mochi_buonngu
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_buonngu", new LvglRawImage((void *)Mochi_buonngu.data, Mochi_buonngu.data_size));
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_buonngu2", new LvglRawImage((void *)Mochi_buonngu2.data,
    //     Mochi_buonngu2.data_size));

    // // Mochi_cuoilon
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_cuoilon", new LvglRawImage((void *)Mochi_cuoilon.data, Mochi_cuoilon.data_size));

    // // Mochi_giandu
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_giandu", new LvglRawImage((void *)Mochi_giandu.data, Mochi_giandu.data_size));
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_giandu2", new LvglRawImage((void *)Mochi_giandu2.data, Mochi_giandu2.data_size));
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_giandu3", new LvglRawImage((void *)Mochi_giandu3.data, Mochi_giandu3.data_size));

    // // Mochi_haihuoc
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_haihuoc", new LvglRawImage((void *)Mochi_haihuoc.data, Mochi_haihuoc.data_size));

    // // Mochi_hon
    // eyes_emoji_collection->AddEmoji("Mochi_hon",
    //                                 new LvglRawImage((void *)Mochi_hon.data,
    //                                 Mochi_hon.data_size));

    // // Mochi_khoc
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_khoc", new LvglRawImage((void *)Mochi_khoc.data, Mochi_khoc.data_size));
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_khoc2", new LvglRawImage((void *)Mochi_khoc2.data, Mochi_khoc2.data_size));

    // // Mochi_ngau
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_ngau", new LvglRawImage((void *)Mochi_ngau.data, Mochi_ngau.data_size));
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_ngau2", new LvglRawImage((void *)Mochi_ngau2.data, Mochi_ngau2.data_size));

    // // Mochi_ngongan
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_ngongan", new LvglRawImage((void *)Mochi_ngongan.data, Mochi_ngongan.data_size));

    // // Mochi_ngonmieng
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_ngonmieng",
    //     new LvglRawImage((void *)Mochi_ngonmieng.data, Mochi_ngonmieng.data_size));
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_ngonmieng2",
    //     new LvglRawImage((void *)Mochi_ngonmieng2.data, Mochi_ngonmieng2.data_size));

    // // Mochi_nhaymat
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_nhaymat", new LvglRawImage((void *)Mochi_nhaymat.data, Mochi_nhaymat.data_size));
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_nhaymat2", new LvglRawImage((void *)Mochi_nhaymat2.data,
    //     Mochi_nhaymat2.data_size));

    // // Mochi_soc
    // eyes_emoji_collection->AddEmoji("Mochi_soc",
    //                                 new LvglRawImage((void *)Mochi_soc.data,
    //                                 Mochi_soc.data_size));

    // // Mochi_suynghi
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_suynghi", new LvglRawImage((void *)Mochi_suynghi.data, Mochi_suynghi.data_size));

    // // Mochi_thoaimai
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_thoaimai", new LvglRawImage((void *)Mochi_thoaimai.data,
    //     Mochi_thoaimai.data_size));
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_thoaimai2",
    //     new LvglRawImage((void *)Mochi_thoaimai2.data, Mochi_thoaimai2.data_size));
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_thoaimai3",
    //     new LvglRawImage((void *)Mochi_thoaimai3.data, Mochi_thoaimai3.data_size));
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_thoaimai4",
    //     new LvglRawImage((void *)Mochi_thoaimai4.data, Mochi_thoaimai4.data_size));
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_thoaimai5",
    //     new LvglRawImage((void *)Mochi_thoaimai5.data, Mochi_thoaimai5.data_size));
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_thoaimai6",
    //     new LvglRawImage((void *)Mochi_thoaimai6.data, Mochi_thoaimai6.data_size));

    // // Mochi_Trunglap
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_Trunglap", new LvglRawImage((void *)Mochi_Trunglap.data,
    //     Mochi_Trunglap.data_size));

    // // Mochi_tutin
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_tutin", new LvglRawImage((void *)Mochi_tutin.data, Mochi_tutin.data_size));
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_tutin2", new LvglRawImage((void *)Mochi_tutin2.data, Mochi_tutin2.data_size));
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_tutin3", new LvglRawImage((void *)Mochi_tutin3.data, Mochi_tutin3.data_size));

    // // Mochi_vuive
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_vuive", new LvglRawImage((void *)Mochi_vuive.data, Mochi_vuive.data_size));

    // // Mochi_xauho
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_xauho", new LvglRawImage((void *)Mochi_xauho.data, Mochi_xauho.data_size));

    // // Mochi_yeuthuong
    // eyes_emoji_collection->AddEmoji(
    //     "Mochi_yeuthuong",
    //     new LvglRawImage((void *)Mochi_yeuthuong.data, Mochi_yeuthuong.data_size));

    // 将表情集合添加到主题中
    auto &theme_manager = LvglThemeManager::GetInstance();
    auto light_theme = theme_manager.GetTheme("light");
    auto dark_theme = theme_manager.GetTheme("dark");

    if (light_theme != nullptr) {
        light_theme->set_emoji_collection(eyes_emoji_collection);
    }
    if (dark_theme != nullptr) {
        dark_theme->set_emoji_collection(eyes_emoji_collection);
    }

    ESP_LOGI(TAG, "Eyes GIF表情初始化完成");
}

void GifDisplay::SetupChatMessageLabel() {
    DisplayLockGuard lock(this);

    // chat_message_label_ is already created by base class in SetupUI()
    // Just configure it for our needs
    if (chat_message_label_ == nullptr) {
        ESP_LOGE(TAG, "chat_message_label_ is nullptr, base class did not create it!");
        return;
    }

    lv_label_set_text(chat_message_label_, "");
    lv_obj_set_width(chat_message_label_, width_ * 0.9);
    lv_label_set_long_mode(chat_message_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(chat_message_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(chat_message_label_, lv_color_white(), 0);
    lv_obj_set_style_border_width(chat_message_label_, 0, 0);
    lv_obj_set_style_bg_opa(chat_message_label_, LV_OPA_70, 0);
    lv_obj_set_style_bg_color(chat_message_label_, lv_color_black(), 0);
    lv_obj_set_style_pad_ver(chat_message_label_, 5, 0);
    lv_obj_align(chat_message_label_, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(chat_message_label_, LV_OBJ_FLAG_HIDDEN);

    ESP_LOGI(TAG, "Chat message label configured");
}

void GifDisplay::SetChatMessage(const char *role, const char *content) {
    DisplayLockGuard lock(this);
    if (chat_message_label_ == nullptr) {
        return;
    }

    if (content == nullptr || strlen(content) == 0) {
        lv_obj_add_flag(chat_message_label_, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    lv_label_set_text(chat_message_label_, content);
    lv_obj_remove_flag(chat_message_label_, LV_OBJ_FLAG_HIDDEN);

    ESP_LOGI(TAG, "设置聊天消息 [%s]: %s", role, content);
}

void GifDisplay::SetEmotion(const char *emotion) {
    if (emotion == nullptr) {
        return;
    }

    // Nếu set emotion khác "idle" hoặc "neutral", dừng idle animation
    if (strcmp(emotion, "idle") != 0 && strcmp(emotion, "neutral") != 0) {
        StopIdleAnimation();
        is_idle_mode_ = false;
    } else {
        // Nếu set về idle/neutral, bật lại idle animation
        if (!is_idle_mode_) {
            StartIdleAnimation();
        }
        return;  // Không gọi base class SetEmotion, để timer tự động xử lý
    }

    // Gọi base class để hiển thị emotion
    SpiLcdDisplay::SetEmotion(emotion);
}

void GifDisplay::StartIdleAnimation() {
    if (is_idle_mode_) {
        return;
    }

    is_idle_mode_ = true;
    current_idle_index_ = 0;

    // Hiển thị emotion đầu tiên ngay lập tức
    SpiLcdDisplay::SetEmotion(idle_emotions_[current_idle_index_].c_str());

    // Start timer để chuyển emotion sau 5 giây
    if (idle_timer_ != nullptr) {
        esp_timer_start_periodic(idle_timer_, 5000000);  // 5 giây = 5,000,000 microseconds
        ESP_LOGI(TAG, "Idle animation started");
    }
}

void GifDisplay::StopIdleAnimation() {
    if (!is_idle_mode_) {
        return;
    }

    is_idle_mode_ = false;

    if (idle_timer_ != nullptr) {
        esp_timer_stop(idle_timer_);
        ESP_LOGI(TAG, "Idle animation stopped");
    }
}

void GifDisplay::NextIdleEmotion() {
    if (!is_idle_mode_ || idle_emotions_.empty()) {
        return;
    }

    // Chuyển sang emotion tiếp theo
    current_idle_index_ = (current_idle_index_ + 1) % idle_emotions_.size();
    const char *next_emotion = idle_emotions_[current_idle_index_].c_str();

    ESP_LOGI(TAG, "Switching to idle emotion: %s", next_emotion);
    SpiLcdDisplay::SetEmotion(next_emotion);
}

void GifDisplay::IdleTimerCallback(void *arg) {
    GifDisplay *display = static_cast<GifDisplay *>(arg);
    if (display != nullptr) {
        display->NextIdleEmotion();
    }
}