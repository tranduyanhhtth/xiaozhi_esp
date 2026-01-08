#ifndef _WEBSOCKET_PROTOCOL_H_
#define _WEBSOCKET_PROTOCOL_H_

#include "protocol.h"

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <web_socket.h>

#define WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT (1 << 0)

class WebsocketProtocol : public Protocol {
public:
    WebsocketProtocol();
    ~WebsocketProtocol();

    bool Start() override;
    bool SendAudio(std::unique_ptr<AudioStreamPacket> packet) override;
    bool SendImage(std::unique_ptr<ImageStreamPacket> packet) override;
    bool OpenChannel() override;
    void CloseChannel() override;
    bool IsChannelOpened() const override;

private:
    EventGroupHandle_t event_group_handle_;
    std::unique_ptr<WebSocket> websocket_;
    int version_ = 2;

    // Keep URL/headers alive in case the WebSocket implementation stores pointers.
    std::string connect_url_;
    std::string header_authorization_;
    std::string header_protocol_version_;
    std::string header_device_id_;
    std::string header_client_id_;

    void ParseServerHello(const cJSON *root);
    bool SendText(const std::string &text) override;
    std::string GetHelloMessage();
};

#endif
