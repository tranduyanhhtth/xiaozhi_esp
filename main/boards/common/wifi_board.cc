#include "wifi_board.h"

#include "application.h"
#include "assets/lang_config.h"
#include "display.h"
#include "settings.h"
#include "system_info.h"

#include <esp_log.h>
#include <esp_network.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <font_awesome.h>
#include <ssid_manager.h>
#include <wifi_configuration_ap.h>
#include <wifi_station.h>
#include "afsk_demod.h"
#include "ble_gatt_server.hpp"
#include "esp_netif.h"
#include "esp_wifi.h"

static const char* TAG = "WifiBoard";

static bool g_got_credentials = false;
static std::string g_ssid = "";
static std::string g_password = "";
static std::string g_otp = "";
static NimBLECharacteristic* g_prov_char = nullptr;  // Để gửi Notify

WifiBoard::WifiBoard() {
    Settings settings("wifi", true);
    wifi_config_mode_ = settings.GetInt("force_ap") == 1;
    manual_config_mode_ = settings.GetInt("manual_mode") == 1;

    if (wifi_config_mode_) {
        ESP_LOGI(TAG, "force_ap is set to 1, reset to 0");
        settings.SetInt("force_ap", 0);
    }

    if (manual_config_mode_) {
        ESP_LOGI(TAG, "manual_mode is set to 1, reset to 0");
        settings.SetInt("manual_mode", 0);
    }
}

std::string WifiBoard::GetBoardType() { return "wifi"; }

void WifiBoard::EnterWifiConfigMode() {
    if (manual_config_mode_) {
        EnterWifiConfigModeManual();
    } else {
        EnterWifiConfigModeAuto();
    }
}

void WifiBoard::EnterWifiConfigModeAuto() {
    ESP_LOGI(TAG, "Entering AUTO WiFi config mode");
    auto& application = Application::GetInstance();
    application.SetDeviceState(kDeviceStateWifiConfiguring);

    // Wait 1.5 seconds to display board information
    vTaskDelay(pdMS_TO_TICKS(1500));

    // === BLE GATT Server Provisioning ===
    static espp::BleGattServer ble_gatt_server;
    ble_gatt_server.set_log_level(espp::Logger::Verbosity::INFO);
    std::string mac = SystemInfo::GetMacAddress();
    std::string mac_suffix = mac.substr(mac.size() - 5);
    for (auto& c : mac_suffix)
        c = toupper(c);
    std::string device_name = "DEVICE" + mac_suffix;
    device_name.erase(std::remove(device_name.begin(), device_name.end(), ':'), device_name.end());
    ble_gatt_server.init(device_name);

    // Đảm bảo quảng bá BLE luôn bật
    ble_gatt_server.set_advertise_on_disconnect(true);

    // Tạo service và characteristic cho provisioning
    NimBLEService* prov_service = ble_gatt_server.server()->createService("1234");
    g_prov_char = prov_service->createCharacteristic(
        "5678", NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::NOTIFY | NIMBLE_PROPERTY::READ);

    // Callback nhận dữ liệu ghi vào characteristic
    class ProvisioningCallbacks : public NimBLECharacteristicCallbacks {
        void onWrite(NimBLECharacteristic* c, NimBLEConnInfo& connInfo) override {
            std::string data = c->getValue();
            if (g_prov_char) {
                g_prov_char->setValue("PENDING");
                g_prov_char->notify();
                vTaskDelay(pdMS_TO_TICKS(50));
            }
            ESP_LOGI("BLE_PROV", "Received: %s", data.c_str());
            cJSON* root = cJSON_Parse(data.c_str());
            if (root) {
                cJSON* ssid = cJSON_GetObjectItem(root, "ssid");
                cJSON* password = cJSON_GetObjectItem(root, "password");
                cJSON* otp = cJSON_GetObjectItem(root, "otp");
                if (ssid && password) {
                    ESP_LOGI("BLE_PROV", "SSID: %s, PASS: %s, OTP: %s", ssid->valuestring,
                             password->valuestring, otp ? otp->valuestring : "(none)");
                    g_ssid = std::string(ssid->valuestring);
                    g_password = std::string(password->valuestring);
                    g_otp = otp ? std::string(otp->valuestring) : "";
                    g_got_credentials = true;  // Bật cờ báo hiệu cho Main Loop
                    ESP_LOGI("BLE_PROV", "Đã nhận Credential, chờ Main Loop xử lý...");
                }
                cJSON_Delete(root);
            }
        }
    };
    g_prov_char->setCallbacks(new ProvisioningCallbacks());
    prov_service->start();
    ble_gatt_server.start();

    NimBLEAdvertising* pAdvertising = ble_gatt_server.server()->getAdvertising();
    pAdvertising->stop();
    NimBLEAdvertisementData advData;
    advData.setFlags(0x06);
    advData.setName(device_name);
    advData.setCompleteServices(NimBLEUUID("1234"));
    pAdvertising->setAdvertisementData(advData);
    pAdvertising->setScanResponseData(advData);
    pAdvertising->setMinInterval(100);
    pAdvertising->setMaxInterval(200);
    pAdvertising->start();
    ESP_LOGI(TAG, "BLE GATT Server started, device name: %s", device_name.c_str());

    // Hiển thị thông báo cấu hình BLE trên màn hình
    auto display = Board::GetInstance().GetDisplay();
    display->SetStatus("Chế độ tự động - BLE");
    std::string ble_message = "Kết nối qua BLE\nTên thiết bị: " + device_name;
    display->SetChatMessage("system", ble_message.c_str());

    ESP_LOGI(TAG, "ENTERING AUTO CONFIG MODE - WAITING FOR BLE CREDENTIALS");

    while (true) {
        if (g_got_credentials) {
            ESP_LOGI(TAG, "RECEIVED CREDENTIALS VIA BLE, ATTEMPTING CONNECTION");
            g_got_credentials = false;
            if (g_prov_char) {
                g_prov_char->setValue("CHECKING");
                g_prov_char->notify();
                vTaskDelay(pdMS_TO_TICKS(100));
            }

            vTaskDelay(pdMS_TO_TICKS(2000));

            auto& wifi_station = WifiStation::GetInstance();
            auto& ssid_manager = SsidManager::GetInstance();

            ssid_manager.AddSsid(g_ssid, g_password);

            wifi_station.Start();
            bool connected = wifi_station.WaitForConnected(10000);

            if (connected) {
                ESP_LOGI("BLE_PROV", "Kết nối thành công!");
                Settings settings("wifi", true);
                settings.SetString("otp", g_otp);
                if (g_prov_char) {
                    g_prov_char->setValue("SUCCESS");
                    g_prov_char->notify();
                    vTaskDelay(pdMS_TO_TICKS(2000));
                    g_prov_char->setValue("");
                }
                Board::GetInstance().GetDisplay()->ShowNotification("Kết nối Wifi thành công!",
                                                                    3000);

                ESP_LOGI("BLE_PROV", "Stopping BLE GATT Server to free resources...");
                ble_gatt_server.stop_advertising();
                ble_gatt_server.deinit();
                g_prov_char = nullptr;
                ESP_LOGI("BLE_PROV", "BLE GATT Server stopped successfully");

                vTaskDelay(pdMS_TO_TICKS(1000));
                return;
            } else {
                ESP_LOGW("BLE_PROV", "Kết nối thất bại!");
                ssid_manager.RemoveSsid(0);
                wifi_station.Stop();
                if (g_prov_char) {
                    g_prov_char->setValue("FAIL");
                    g_prov_char->notify();
                    vTaskDelay(pdMS_TO_TICKS(200));
                    g_prov_char->setValue("");
                }
                Board::GetInstance().GetDisplay()->ShowNotification(
                    "Kết nối thất bại! Sai mật khẩu?", 3000);
                vTaskDelay(pdMS_TO_TICKS(3000));

                // Hiển thị lại thông báo chờ cấu hình
                auto display_retry = Board::GetInstance().GetDisplay();
                display_retry->SetStatus("Chế độ tự động - BLE");
                std::string retry_message = "Kết nối qua BLE\nTên thiết bị: " + device_name;
                display_retry->SetChatMessage("system", retry_message.c_str());
                ESP_LOGI("BLE_PROV", "Chờ cấu hình lại...");
            }
        }

        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

void WifiBoard::EnterWifiConfigModeManual() {
    ESP_LOGI(TAG, "Entering MANUAL WiFi config mode");
    auto& application = Application::GetInstance();
    application.SetDeviceState(kDeviceStateWifiConfiguring);

    auto& wifi_ap = WifiConfigurationAp::GetInstance();
    wifi_ap.SetLanguage(Lang::CODE);
    wifi_ap.SetSsidPrefix("DEVICE");
    wifi_ap.Start();

    // Wait 1.5 seconds to display board information
    vTaskDelay(pdMS_TO_TICKS(1500));

    // Display WiFi configuration AP SSID and web server URL
    std::string hint = "Chế độ thủ công\n";
    hint += Lang::Strings::CONNECT_TO_HOTSPOT;
    hint += wifi_ap.GetSsid();
    hint += Lang::Strings::ACCESS_VIA_BROWSER;
    hint += wifi_ap.GetWebServerUrl();

    // Hiển thị thông báo cấu hình HTTP trên màn hình
    auto display = Board::GetInstance().GetDisplay();
    display->SetStatus("Chế độ thủ công - HTTP");
    display->SetChatMessage("system", hint.c_str());

    ESP_LOGI(TAG, "HTTP server started: %s", hint.c_str());
    ESP_LOGI(TAG, "ENTERING MANUAL CONFIG MODE - WAITING FOR HTTP CREDENTIALS");

#if CONFIG_USE_ACOUSTIC_WIFI_PROVISIONING
    auto codec = Board::GetInstance().GetAudioCodec();
    int channel = 1;
    if (codec) {
        channel = codec->input_channels();
    }
    ESP_LOGI(TAG, "Start receiving WiFi credentials from audio, input channels: %d", channel);
    audio_wifi_config::ReceiveWifiCredentialsFromAudio(&application, &wifi_ap, display, channel);
#endif

    // Chế độ thủ công: HTTP server sẽ tự động xử lý cấu hình WiFi
    // Đợi cho đến khi có SSID được thêm vào SsidManager
    auto& ssid_manager = SsidManager::GetInstance();
    size_t initial_ssid_count = ssid_manager.GetSsidList().size();

    ESP_LOGI(TAG, "Waiting for credentials from HTTP server... (initial SSID count: %d)",
             initial_ssid_count);

    while (ssid_manager.GetSsidList().size() <= initial_ssid_count) {
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    ESP_LOGI(TAG, "RECEIVED CREDENTIALS VIA HTTP, ATTEMPTING CONNECTION");

    ESP_LOGI(TAG, "HTTP server received credentials, stopping AP and connecting to WiFi...");
    wifi_ap.Stop();
    vTaskDelay(pdMS_TO_TICKS(2000));

    auto& wifi_station = WifiStation::GetInstance();

    // Dọn dẹp để WifiStation::Start() có thể tạo mới mà không bị lỗi "Duplicate Key".
    esp_netif_t* existing_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (existing_netif) {
        esp_netif_destroy(existing_netif);
        ESP_LOGI(TAG, "Removed manual STA Netif to prepare for WifiStation start");
    }

    wifi_station.Start();
    bool connected = wifi_station.WaitForConnected(10000);

    if (connected) {
        ESP_LOGI(TAG, "Manual mode: Kết nối WiFi thành công!");
        Board::GetInstance().GetDisplay()->ShowNotification("Kết nối Wifi thành công!", 3000);
        vTaskDelay(pdMS_TO_TICKS(3000));
        return;
    } else {
        ESP_LOGW(TAG, "Manual mode: Kết nối WiFi thất bại!");
        Board::GetInstance().GetDisplay()->ShowNotification("Kết nối thất bại! Sai mật khẩu?",
                                                            3000);
        vTaskDelay(pdMS_TO_TICKS(3000));

        // Xóa SSID không hợp lệ
        ssid_manager.RemoveSsid(ssid_manager.GetSsidList().size() - 1);

        // Tạo lại STA netif và bật lại AP để cấu hình lại
        if (esp_netif_get_handle_from_ifkey("WIFI_STA_DEF") == NULL) {
            esp_netif_create_default_wifi_sta();
            ESP_LOGI(TAG, "Re-created STA Netif manually to prevent crash");
        }

        // Hiển thị lại thông báo chờ cấu hình
        std::string retry_hint = "Chế độ thủ công\n";
        retry_hint += Lang::Strings::CONNECT_TO_HOTSPOT;
        retry_hint += wifi_ap.GetSsid();
        retry_hint += Lang::Strings::ACCESS_VIA_BROWSER;
        retry_hint += wifi_ap.GetWebServerUrl();

        auto display_retry = Board::GetInstance().GetDisplay();
        display_retry->SetStatus("Chế độ thủ công - HTTP");
        display_retry->SetChatMessage("system", retry_hint.c_str());

        wifi_ap.Start();
        ESP_LOGI(TAG, "=== RESTARTED AP MODE, WAITING FOR RETRY ===");

        // Đệ quy để thử lại
        EnterWifiConfigModeManual();
    }
}

void WifiBoard::StartNetwork() {
    // User can press BOOT button while starting to enter WiFi configuration mode
    if (wifi_config_mode_) {
        EnterWifiConfigMode();
        return;
    }

    // If no WiFi SSID is configured, enter WiFi configuration mode (auto mode by default)
    auto& ssid_manager = SsidManager::GetInstance();
    auto ssid_list = ssid_manager.GetSsidList();
    if (ssid_list.empty()) {
        wifi_config_mode_ = true;
        manual_config_mode_ = false;  // Mặc định là chế độ tự động (BLE)
        EnterWifiConfigMode();
        return;
    }

    auto& wifi_station = WifiStation::GetInstance();
    wifi_station.OnScanBegin([this]() {
        auto display = Board::GetInstance().GetDisplay();
        display->ShowNotification(Lang::Strings::SCANNING_WIFI, 30000);
    });
    wifi_station.OnConnect([this](const std::string& ssid) {
        auto display = Board::GetInstance().GetDisplay();
        std::string notification = Lang::Strings::CONNECT_TO;
        notification += ssid;
        notification += "...";
        display->ShowNotification(notification.c_str(), 30000);
    });
    wifi_station.OnConnected([this](const std::string& ssid) {
        auto display = Board::GetInstance().GetDisplay();
        std::string notification = Lang::Strings::CONNECTED_TO;
        notification += ssid;
        display->ShowNotification(notification.c_str(), 30000);
    });
    wifi_station.Start();

    // Try to connect to WiFi, if failed, launch the WiFi configuration AP
    if (!wifi_station.WaitForConnected(60 * 1000)) {
        wifi_station.Stop();
        wifi_config_mode_ = true;
        EnterWifiConfigMode();
        return;
    }
}

NetworkInterface* WifiBoard::GetNetwork() {
    static EspNetwork network;
    return &network;
}

const char* WifiBoard::GetNetworkStateIcon() {
    if (wifi_config_mode_) {
        return FONT_AWESOME_WIFI;
    }
    auto& wifi_station = WifiStation::GetInstance();
    if (!wifi_station.IsConnected()) {
        return FONT_AWESOME_WIFI_SLASH;
    }
    int8_t rssi = wifi_station.GetRssi();
    if (rssi >= -60) {
        return FONT_AWESOME_WIFI;
    } else if (rssi >= -70) {
        return FONT_AWESOME_WIFI_FAIR;
    } else {
        return FONT_AWESOME_WIFI_WEAK;
    }
}

std::string WifiBoard::GetBoardJson() {
    // Set the board type for OTA
    auto& wifi_station = WifiStation::GetInstance();
    std::string board_json = R"({)";
    board_json += R"("type":")" + std::string(BOARD_TYPE) + R"(",)";
    board_json += R"("name":")" + std::string(BOARD_NAME) + R"(",)";
    if (!wifi_config_mode_) {
        board_json += R"("ssid":")" + wifi_station.GetSsid() + R"(",)";
        board_json += R"("rssi":)" + std::to_string(wifi_station.GetRssi()) + R"(,)";
        board_json += R"("channel":)" + std::to_string(wifi_station.GetChannel()) + R"(,)";
        board_json += R"("ip":")" + wifi_station.GetIpAddress() + R"(",)";
    }
    board_json += R"("mac":")" + SystemInfo::GetMacAddress() + R"(")";
    board_json += R"(})";
    return board_json;
}

void WifiBoard::SetPowerSaveMode(bool enabled) {
    auto& wifi_station = WifiStation::GetInstance();
    wifi_station.SetPowerSaveMode(enabled);
}

void WifiBoard::ResetWifiConfiguration() {
    // Set a flag and reboot the device to enter the manual network configuration mode
    {
        Settings settings("wifi", true);
        settings.SetInt("force_ap", 1);
        settings.SetInt("manual_mode", 1);  // Bật chế độ thủ công khi reset WiFi
    }
    GetDisplay()->ShowNotification("Đang chuyển sang chế độ thủ công...");
    vTaskDelay(pdMS_TO_TICKS(1000));
    // Reboot the device
    esp_restart();
}

std::string WifiBoard::GetDeviceStatusJson() {
    /*
     * Return device status JSON
     *
     * The returned JSON structure is as follows:
     * {
     *     "audio_speaker": {
     *         "volume": 70
     *     },
     *     "screen": {
     *         "brightness": 100,
     *         "theme": "light"
     *     },
     *     "battery": {
     *         "level": 50,
     *         "charging": true
     *     },
     *     "network": {
     *         "type": "wifi",
     *         "ssid": "Xiaozhi",
     *         "rssi": -60
     *     },
     *     "chip": {
     *         "temperature": 25
     *     }
     * }
     */
    auto& board = Board::GetInstance();
    auto root = cJSON_CreateObject();

    // Audio speaker
    auto audio_speaker = cJSON_CreateObject();
    auto audio_codec = board.GetAudioCodec();
    if (audio_codec) {
        cJSON_AddNumberToObject(audio_speaker, "volume", audio_codec->output_volume());
    }
    cJSON_AddItemToObject(root, "audio_speaker", audio_speaker);

    // Screen brightness
    auto backlight = board.GetBacklight();
    auto screen = cJSON_CreateObject();
    if (backlight) {
        cJSON_AddNumberToObject(screen, "brightness", backlight->brightness());
    }
    auto display = board.GetDisplay();
    if (display && display->height() > 64) {  // For LCD display only
        auto theme = display->GetTheme();
        if (theme != nullptr) {
            cJSON_AddStringToObject(screen, "theme", theme->name().c_str());
        }
    }
    cJSON_AddItemToObject(root, "screen", screen);

    // Battery
    int battery_level = 0;
    bool charging = false;
    bool discharging = false;
    if (board.GetBatteryLevel(battery_level, charging, discharging)) {
        cJSON* battery = cJSON_CreateObject();
        cJSON_AddNumberToObject(battery, "level", battery_level);
        cJSON_AddBoolToObject(battery, "charging", charging);
        cJSON_AddItemToObject(root, "battery", battery);
    }

    // Network
    auto network = cJSON_CreateObject();
    auto& wifi_station = WifiStation::GetInstance();
    cJSON_AddStringToObject(network, "type", "wifi");
    cJSON_AddStringToObject(network, "ssid", wifi_station.GetSsid().c_str());
    int rssi = wifi_station.GetRssi();
    if (rssi >= -60) {
        cJSON_AddStringToObject(network, "signal", "strong");
    } else if (rssi >= -70) {
        cJSON_AddStringToObject(network, "signal", "medium");
    } else {
        cJSON_AddStringToObject(network, "signal", "weak");
    }
    cJSON_AddItemToObject(root, "network", network);

    // Chip
    float esp32temp = 0.0f;
    if (board.GetTemperature(esp32temp)) {
        auto chip = cJSON_CreateObject();
        cJSON_AddNumberToObject(chip, "temperature", esp32temp);
        cJSON_AddItemToObject(root, "chip", chip);
    }

    auto json_str = cJSON_PrintUnformatted(root);
    std::string json(json_str);
    cJSON_free(json_str);
    cJSON_Delete(root);
    return json;
}