#pragma once

#include "core/logger.hpp"
#include "router/intent_router.hpp"

#include <memory>

namespace dot_station::router {

class HttpRouteClassifier : public IRouteClassifier {
public:
    HttpRouteClassifier(std::string endpoint_url, core::Logger& logger);
    ~HttpRouteClassifier() override;
    ClassifierResult classify(std::string_view utterance, int timeout_ms) override;

private:
    struct Endpoint;
    std::unique_ptr<Endpoint> endpoint_;
    core::Logger& logger_;
    ClassifierResult failure(std::string_view reason);
};

} // namespace dot_station::router
