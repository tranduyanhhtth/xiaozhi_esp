#include "websocket_protocol.h"
#include "application.h"
#include "board.h"
#include "esp_app_desc.h"
#include "settings.h"
#include "system_info.h"

#include <arpa/inet.h>
#include <cJSON.h>
#include <esp_log.h>
#include <wifi_station.h>
#include <cstring>
#include "assets/lang_config.h"

#define TAG "WS"

WebsocketProtocol::WebsocketProtocol() { event_group_handle_ = xEventGroupCreate(); }

WebsocketProtocol::~WebsocketProtocol() { vEventGroupDelete(event_group_handle_); }

bool WebsocketProtocol::Start() {
    // Only connect to server when audio channel is needed
    return true;
}

bool WebsocketProtocol::SendAudio(std::unique_ptr<AudioStreamPacket> packet) {
    if (websocket_ == nullptr || !websocket_->IsConnected()) {
        return false;
    }

    if (version_ == 2) {
        std::string serialized;
        serialized.resize(sizeof(BinaryProtocol2) + packet->payload.size());
        auto bp2 = (BinaryProtocol2 *)serialized.data();
        bp2->version = htons(version_);
        bp2->type = 0;
        bp2->reserved = 0;
        bp2->timestamp = htonl(packet->timestamp);
        bp2->payload_size = htonl(packet->payload.size());
        memcpy(bp2->payload, packet->payload.data(), packet->payload.size());

        return websocket_->Send(serialized.data(), serialized.size(), true);
    } else if (version_ == 3) {
        std::string serialized;
        serialized.resize(sizeof(BinaryProtocol3) + packet->payload.size());
        auto bp3 = (BinaryProtocol3 *)serialized.data();
        bp3->type = 0;
        bp3->reserved = 0;
        bp3->payload_size = htons(packet->payload.size());
        memcpy(bp3->payload, packet->payload.data(), packet->payload.size());

        return websocket_->Send(serialized.data(), serialized.size(), true);
    } else {
        return websocket_->Send(packet->payload.data(), packet->payload.size(), true);
    }
}

bool WebsocketProtocol::SendImage(std::unique_ptr<ImageStreamPacket> packet) {
    if (websocket_ == nullptr || !websocket_->IsConnected()) {
        return false;
    }

    if (version_ == 2) {
        std::string serialized;
        serialized.resize(sizeof(BinaryProtocol2) + packet->payload.size());
        auto bp2 = (BinaryProtocol2 *)serialized.data();
        bp2->version = htons(version_);
        bp2->type = htons(kBinaryTypeImage);
        bp2->reserved = 0;
        bp2->timestamp = 0;
        bp2->payload_size = htonl(packet->payload.size());
        memcpy(bp2->payload, packet->payload.data(), packet->payload.size());

        return websocket_->Send(serialized.data(), serialized.size(), true);
    } else if (version_ == 3) {
        std::string serialized;
        serialized.resize(sizeof(BinaryProtocol3) + packet->payload.size());
        auto bp3 = (BinaryProtocol3 *)serialized.data();
        bp3->type = kBinaryTypeImage;
        bp3->reserved = 0;
        bp3->payload_size = htons(packet->payload.size());
        memcpy(bp3->payload, packet->payload.data(), packet->payload.size());

        return websocket_->Send(serialized.data(), serialized.size(), true);
    } else {
        // Version 1 doesn't support image sending
        ESP_LOGW(TAG, "Image sending not supported in protocol version 1");
        return false;
    }
}

bool WebsocketProtocol::SendText(const std::string &text) {
    if (websocket_ == nullptr || !websocket_->IsConnected()) {
        return false;
    }

    if (!websocket_->Send(text)) {
        ESP_LOGE(TAG, "Failed to send text: %s", text.c_str());
        SetError(Lang::Strings::SERVER_ERROR);
        return false;
    }

    return true;
}

bool WebsocketProtocol::IsChannelOpened() const {
    return websocket_ != nullptr && websocket_->IsConnected() && !error_occurred_ && !IsTimeout();
}

void WebsocketProtocol::CloseChannel() { websocket_.reset(); }

bool WebsocketProtocol::OpenChannel() {
    Settings settings("websocket", false);
    std::string url = settings.GetString("url");
    std::string token = settings.GetString("token");
    int version = settings.GetInt("version");

    ESP_LOGI(TAG, "OpenChannel - url: %s", url.c_str());
    ESP_LOGI(TAG, "OpenChannel - token: %s", token.empty() ? "(empty)" : "(exists)");
    ESP_LOGI(TAG, "OpenChannel - version from NVS: %d, current version_: %d", version, version_);

    if (version != 0) {
        version_ = version;
        ESP_LOGI(TAG, "OpenChannel - updated version_ to: %d", version_);
    }

    error_occurred_ = false;

    auto network = Board::GetInstance().GetNetwork();
    websocket_ = network->CreateWebSocket(1);
    if (websocket_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create websocket");
        return false;
    }

    if (!token.empty()) {
        // If token not has a space, add "Bearer " prefix
        if (token.find(" ") == std::string::npos) {
            token = "Bearer " + token;
        }
        header_authorization_ = token;
        websocket_->SetHeader("Authorization", header_authorization_.c_str());
    }

    header_protocol_version_ = std::to_string(version_);
    header_device_id_ = SystemInfo::GetMacAddress();
    header_client_id_ = Board::GetInstance().GetUuid();

    websocket_->SetHeader("Protocol-Version", header_protocol_version_.c_str());
    websocket_->SetHeader("Device-Id", header_device_id_.c_str());
    websocket_->SetHeader("Client-Id", header_client_id_.c_str());

    websocket_->OnData([this](const char *data, size_t len, bool binary) {
        if (binary) {
            if (on_incoming_audio_ != nullptr) {
                if (version_ == 2) {
                    BinaryProtocol2 *bp2 = (BinaryProtocol2 *)data;
                    bp2->version = ntohs(bp2->version);
                    bp2->type = ntohs(bp2->type);
                    bp2->timestamp = ntohl(bp2->timestamp);
                    bp2->payload_size = ntohl(bp2->payload_size);
                    auto payload = (uint8_t *)bp2->payload;
                    on_incoming_audio_(std::make_unique<AudioStreamPacket>(AudioStreamPacket{
                        .sample_rate = server_sample_rate_,
                        .frame_duration = server_frame_duration_,
                        .timestamp = bp2->timestamp,
                        .payload = std::vector<uint8_t>(payload, payload + bp2->payload_size)}));
                } else if (version_ == 3) {
                    BinaryProtocol3 *bp3 = (BinaryProtocol3 *)data;
                    bp3->type = bp3->type;
                    bp3->payload_size = ntohs(bp3->payload_size);
                    auto payload = (uint8_t *)bp3->payload;
                    on_incoming_audio_(std::make_unique<AudioStreamPacket>(AudioStreamPacket{
                        .sample_rate = server_sample_rate_,
                        .frame_duration = server_frame_duration_,
                        .timestamp = 0,
                        .payload = std::vector<uint8_t>(payload, payload + bp3->payload_size)}));
                } else {
                    on_incoming_audio_(std::make_unique<AudioStreamPacket>(AudioStreamPacket{
                        .sample_rate = server_sample_rate_,
                        .frame_duration = server_frame_duration_,
                        .timestamp = 0,
                        .payload = std::vector<uint8_t>((uint8_t *)data, (uint8_t *)data + len)}));
                }
            }
        } else {
            // Parse JSON data (data may not be null-terminated)
            std::string text(data, len);
            auto root = cJSON_Parse(text.c_str());
            if (root == nullptr) {
                ESP_LOGE(TAG, "Failed to parse JSON message (len=%u)", (unsigned)len);
            } else {
                auto type = cJSON_GetObjectItem(root, "type");
                if (cJSON_IsString(type)) {
                    if (strcmp(type->valuestring, "hello") == 0) {
                        ParseServerHello(root);
                    } else if (on_incoming_json_ != nullptr) {
                        on_incoming_json_(root);
                    }
                } else {
                    ESP_LOGE(TAG, "Missing message type, len=%u", (unsigned)len);
                }
                cJSON_Delete(root);
            }
        }
        last_incoming_time_ = std::chrono::steady_clock::now();
    });

    websocket_->OnDisconnected([this]() {
        ESP_LOGI(TAG, "Websocket disconnected");
        if (on_channel_closed_ != nullptr) {
            on_channel_closed_();
        }
    });

    // URL encode MAC address to avoid parsing issues with colons
    const std::string &mac_address = SystemInfo::GetMacAddress();
    connect_url_.clear();
    connect_url_.reserve(url.length() + mac_address.length() + 32);
    connect_url_ = url;
    if (connect_url_.find('?') == std::string::npos) {
        connect_url_ += "?id=";
    } else if (!connect_url_.empty() &&
               (connect_url_.back() == '?' || connect_url_.back() == '&')) {
        connect_url_ += "id=";
    } else {
        connect_url_ += "&id=";
    }

    for (char c : mac_address) {
        if (c == ':') {
            connect_url_ += "%3A";
        } else {
            connect_url_ += c;
        }
    }
    connect_url_ += "&type=device";

    ESP_LOGI(TAG, "Connecting to websocket server: %s with version: %d", connect_url_.c_str(),
             version_);

    if (!websocket_->Connect(connect_url_.c_str())) {
        ESP_LOGE(TAG, "Failed to connect to websocket server");
        SetError(Lang::Strings::SERVER_NOT_CONNECTED);
        return false;
    }

    // Send hello message to describe the client
    ESP_LOGI(TAG, "Preparing to send hello message...");
    auto message = GetHelloMessage();
    ESP_LOGI(TAG, "Hello message prepared, length: %d bytes", message.length());
    if (!SendText(message)) {
        ESP_LOGE(TAG, "Failed to send hello message");
        return false;
    }
    ESP_LOGI(TAG, "Hello message sent successfully");

    // Wait for server hello
    EventBits_t bits =
        xEventGroupWaitBits(event_group_handle_, WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT, pdTRUE,
                            pdFALSE, pdMS_TO_TICKS(10000));
    if (!(bits & WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT)) {
        ESP_LOGE(TAG, "Failed to receive server hello");
        SetError(Lang::Strings::SERVER_TIMEOUT);
        return false;
    }

    if (on_channel_opened_ != nullptr) {
        on_channel_opened_();
    }

    return true;
}

std::string WebsocketProtocol::GetHelloMessage() {
    // keys: message type, version, audio_params (format, sample_rate, channels)

    // Handshake
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "hello");
    cJSON_AddNumberToObject(root, "version", version_);
    cJSON *features = cJSON_CreateObject();
#if CONFIG_USE_SERVER_AEC
    cJSON_AddBoolToObject(features, "aec", true);
#endif
    cJSON_AddBoolToObject(features, "mcp", true);
    cJSON_AddItemToObject(root, "features", features);
    cJSON_AddStringToObject(root, "transport", "websocket");

    // Audio params
    cJSON *audio_params = cJSON_CreateObject();
    cJSON_AddStringToObject(audio_params, "format", "opus");
    cJSON_AddNumberToObject(audio_params, "sample_rate", 16000);
    cJSON_AddNumberToObject(audio_params, "channels", 1);
    cJSON_AddNumberToObject(audio_params, "frame_duration", OPUS_FRAME_DURATION_MS);
    cJSON_AddItemToObject(root, "audio_params", audio_params);

    // Device info
    auto &board = Board::GetInstance();
    cJSON *device_info = cJSON_CreateObject();
    cJSON_AddStringToObject(device_info, "board", BOARD_NAME);
    cJSON_AddStringToObject(device_info, "mac_address", SystemInfo::GetMacAddress().c_str());
    cJSON_AddStringToObject(device_info, "uuid", board.GetUuid().c_str());

    if (auto app_desc = esp_app_get_description()) {
        cJSON_AddStringToObject(device_info, "firmware_version", app_desc->version);
    }

    // Speaker volume
    if (auto codec = board.GetAudioCodec()) {
        cJSON_AddNumberToObject(device_info, "volume", codec->output_volume());
    }

    // Screen
    cJSON *screen = cJSON_CreateObject();
    if (auto backlight = board.GetBacklight()) {
        cJSON_AddNumberToObject(screen, "brightness", backlight->brightness());
    }

    // Theme
#if HAVE_LVGL
    if (auto display = board.GetDisplay(); display && display->height() > 64) {
        if (auto theme = display->GetTheme()) {
            cJSON_AddStringToObject(screen, "theme", theme->name().c_str());
        }
    }
#endif
    cJSON_AddItemToObject(device_info, "screen", screen);

    // Battery
    int level = 0;
    bool charging = false, discharging = false;
    if (board.GetBatteryLevel(level, charging, discharging)) {
        auto battery = cJSON_CreateObject();
        cJSON_AddNumberToObject(battery, "level", level);
        cJSON_AddBoolToObject(battery, "charging", charging);
        cJSON_AddItemToObject(device_info, "battery", battery);
    }

    // Chip temperature
    float temp = 0.0f;
    if (board.GetTemperature(temp)) {
        auto chip = cJSON_CreateObject();
        cJSON_AddNumberToObject(chip, "temperature", temp);
        cJSON_AddItemToObject(device_info, "chip", chip);
    }

    // Network
    auto &wifi = WifiStation::GetInstance();
    if (wifi.IsConnected()) {
        auto network = cJSON_CreateObject();
        cJSON_AddStringToObject(network, "type", "wifi");
        cJSON_AddStringToObject(network, "ssid", wifi.GetSsid().c_str());
        int8_t rssi = wifi.GetRssi();
        cJSON_AddNumberToObject(network, "signal", rssi);
        cJSON_AddItemToObject(device_info, "network", network);
    }

    cJSON_AddItemToObject(root, "device_info", device_info);

    {
        char *pretty = cJSON_Print(root);
        if (pretty != nullptr) {
            ESP_LOGI(TAG, "Hello message:\n%s", pretty);
            cJSON_free(pretty);
        }
    }

    auto json_str = cJSON_PrintUnformatted(root);
    std::string message(json_str);
    cJSON_free(json_str);
    cJSON_Delete(root);
    return message;
}

void WebsocketProtocol::ParseServerHello(const cJSON *root) {
    {
        char *pretty = cJSON_Print(root);
        if (pretty != nullptr) {
            ESP_LOGI(TAG, "Received server hello:\n%s", pretty);
            cJSON_free(pretty);
        }
    }

    auto transport = cJSON_GetObjectItem(root, "transport");
    if (!cJSON_IsString(transport) || transport->valuestring == nullptr ||
        strcmp(transport->valuestring, "websocket") != 0) {
        ESP_LOGE(TAG, "Unsupported or missing transport");
        return;
    }

    auto session_id = cJSON_GetObjectItem(root, "session_id");
    if (cJSON_IsString(session_id)) {
        session_id_ = session_id->valuestring;
        ESP_LOGI(TAG, "Session ID: %s", session_id_.c_str());
    }

    auto audio_params = cJSON_GetObjectItem(root, "audio_params");
    if (cJSON_IsObject(audio_params)) {
        auto sample_rate = cJSON_GetObjectItem(audio_params, "sample_rate");
        if (cJSON_IsNumber(sample_rate)) {
            server_sample_rate_ = sample_rate->valueint;
        }
        auto frame_duration = cJSON_GetObjectItem(audio_params, "frame_duration");
        if (cJSON_IsNumber(frame_duration)) {
            server_frame_duration_ = frame_duration->valueint;
        }
    }

    xEventGroupSetBits(event_group_handle_, WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT);
}
