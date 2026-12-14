#pragma once

#include "router/intent_router.hpp"
#include "router/ml_router_weights.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace dot_station::router {

enum class MlRouteClass { Alice, DotByScope, DotExplicit };

struct SparseFeature {
    std::uint32_t bucket = 0;
    float value = 0.0f;
};

struct MlClassification {
    MlRouteClass route = MlRouteClass::Alice;
    float score_dot_by_scope = 0.0f;
    float score_dot_explicit = 0.0f;
};

std::vector<std::string> tokenize_for_ml(std::string_view utterance);
std::vector<SparseFeature> extract_ml_features(std::string_view utterance);
bool is_bare_dot_invocation(std::string_view utterance);
std::string strip_explicit_dot_wrapper(std::string_view utterance);

class HashedMlClassifier : public IRouteClassifier {
public:
    MlClassification classify_detailed(std::string_view utterance) const;
    ClassifierResult classify(std::string_view utterance, int timeout_ms) override;
};

} // namespace dot_station::router
