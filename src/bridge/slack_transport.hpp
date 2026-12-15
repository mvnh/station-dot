#pragma once

#include "core/secret.hpp"

#include <memory>
#include <string>
#include <string_view>

namespace dot_station::bridge {

struct HttpResponse {
    int status_code = 0;
    std::string body;
    std::string error;
    bool ok() const noexcept { return error.empty() && status_code >= 200 && status_code < 300; }
};

enum class WsFrameOpcode { Text, Ping, Pong, Close, Binary };

struct WsFrame {
    WsFrameOpcode opcode = WsFrameOpcode::Text;
    std::string payload;
};

enum class WsRecvStatus { Frame, Timeout, Closed };

struct WsRecvResult {
    WsRecvStatus status = WsRecvStatus::Closed;
    WsFrame frame;
};

class IWebSocketSession {
public:
    virtual ~IWebSocketSession() = default;
    virtual bool send_text(std::string_view payload) = 0;
    virtual bool send_ping(std::string_view /*payload*/) { return true; }
    virtual bool send_pong(std::string_view payload) = 0;
    virtual WsRecvResult recv_frame() = 0;
    virtual void close() = 0;
};

class ISlackTransport {
public:
    virtual ~ISlackTransport() = default;
    virtual HttpResponse post_json(std::string_view url,
                                   const core::Secret& bearer_token,
                                   std::string_view json_body) = 0;
    virtual std::unique_ptr<IWebSocketSession> connect_websocket(std::string_view wss_url) = 0;
};

} // namespace dot_station::bridge
