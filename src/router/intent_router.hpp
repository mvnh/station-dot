#pragma once

#include <string>
#include <string_view>

namespace dot_station::router {

enum class RouteTarget { Alice, Dot };

enum class RouteSource {
    ExplicitDotRule,
    ExplicitAliceRule,
    FollowUpContinuation,
    Classifier,
    FailOpenDefault,
};

struct RouteDecision {
    RouteTarget target = RouteTarget::Alice;
    RouteSource source = RouteSource::FailOpenDefault;
    std::string forwarded_text;
    std::string reason;
    bool needs_task_prompt = false;
    bool read_notifications = false;
    bool clear_notifications = false;
    bool silent_close = false;
};

struct ClassifierResult {
    bool ok = false;
    RouteTarget target = RouteTarget::Alice;
    std::string reason;
    bool is_explicit_dot = false;
};

class IRouteClassifier {
public:
    virtual ~IRouteClassifier() = default;
    virtual ClassifierResult classify(std::string_view utterance, int timeout_ms) = 0;
};

class IntentRouter {
public:
    explicit IntentRouter(IRouteClassifier* classifier = nullptr, int classifier_timeout_ms = 800);
    RouteDecision route(std::string_view utterance, bool in_follow_up = false,
                        bool awaiting_dot = false, bool has_unread = false) const;

private:
    IRouteClassifier* classifier_;
    int classifier_timeout_ms_;
};

} // namespace dot_station::router
