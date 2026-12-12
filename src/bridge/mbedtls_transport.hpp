#pragma once

#include "bridge/slack_transport.hpp"
#include "core/logger.hpp"

namespace dot_station::bridge {

class MbedTlsTransport : public ISlackTransport {
public:
    MbedTlsTransport(std::string ca_bundle_path, core::Logger& logger);

    HttpResponse post_json(std::string_view url,
                           const core::Secret& bearer_token,
                           std::string_view json_body) override;
    std::unique_ptr<IWebSocketSession> connect_websocket(std::string_view wss_url) override;

private:
    std::string ca_bundle_path_;
    core::Logger& logger_;
};

} // namespace dot_station::bridge
