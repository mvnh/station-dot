#pragma once

#include "router/intent_router.hpp"

namespace dot_station::router {

class LocalWeightedClassifier : public IRouteClassifier {
public:
    explicit LocalWeightedClassifier(int dot_threshold = 20);
    ClassifierResult classify(std::string_view utterance, int timeout_ms) noexcept override;

private:
    int dot_threshold_;
};

} // namespace dot_station::router
