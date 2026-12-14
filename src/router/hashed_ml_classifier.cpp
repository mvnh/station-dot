#include "router/hashed_ml_classifier.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <utility>

namespace dot_station::router {
namespace {

constexpr std::array<std::string_view, 9> dot_addresses{
    "дот", "дота", "доту", "дотом", "доте", "дотик", "дотику", "dot", "dota"
};

struct TokenSpan {
    std::string normalized;
    std::size_t byte_start;
    std::size_t byte_end;
};

bool whitespace(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

bool separator(unsigned char c) {
    return c == ',' || c == ':' || c == '-';
}

std::string_view trim_wrapper(std::string_view text, bool leading = false, bool trailing = false) {
    while (!text.empty() && (whitespace(text.front()) || (leading && separator(text.front())))) text.remove_prefix(1);
    while (!text.empty() && (whitespace(text.back()) || (trailing && separator(text.back())))) text.remove_suffix(1);
    return text;
}

std::uint32_t feature_bucket(std::string_view feature) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char byte : feature) {
        hash = (hash ^ byte) * 1099511628211ULL;
    }
    return static_cast<std::uint32_t>(hash & (ml_weights::kNumBuckets - 1));
}

float add_product(float score, float weight, float value) {
    // Python rounds the product before adding it. The volatile store prevents FMA contraction.
    const volatile float product = weight * value;
    return score + product;
}

std::vector<TokenSpan> tokenize_with_spans(std::string_view utterance) {
    std::vector<TokenSpan> tokens;
    std::string word;
    std::size_t byte_start = 0;
    std::size_t byte_end = 0;
    for (std::size_t i = 0; i < utterance.size(); ++i) {
        const auto point_start = i;
        auto code = static_cast<unsigned char>(utterance[i]);
        std::uint32_t point = code;
        if ((code == 0xd0 || code == 0xd1) && i + 1 < utterance.size()) {
            const auto next = static_cast<unsigned char>(utterance[i + 1]);
            if (next >= 0x80 && next <= 0xbf) {
                point = ((code & 0x1fU) << 6) | (next & 0x3fU);
                ++i;
            }
        }
        if (point == 0x0401 || point == 0x0451) point = 0x0435; // Ё/ё → е
        else if ((point >= 'A' && point <= 'Z') || (point >= 0x0410 && point <= 0x042f)) point += 0x20;

        if ((point >= 'a' && point <= 'z') || (point >= '0' && point <= '9')) {
            if (word.empty()) byte_start = point_start;
            word.push_back(static_cast<char>(point));
            byte_end = i + 1;
        } else if (point >= 0x0430 && point <= 0x044f) {
            if (word.empty()) byte_start = point_start;
            word.push_back(static_cast<char>(0xc0 | (point >> 6)));
            word.push_back(static_cast<char>(0x80 | (point & 0x3f)));
            byte_end = i + 1;
        } else if (!word.empty()) {
            tokens.push_back({std::move(word), byte_start, byte_end});
            word.clear();
        }
    }
    if (!word.empty()) tokens.push_back({std::move(word), byte_start, byte_end});
    return tokens;
}

} // namespace

std::vector<std::string> tokenize_for_ml(std::string_view utterance) {
    auto spans = tokenize_with_spans(utterance);
    std::vector<std::string> tokens;
    tokens.reserve(spans.size());
    for (auto& span : spans) tokens.push_back(std::move(span.normalized));
    return tokens;
}

std::vector<SparseFeature> extract_ml_features(std::string_view utterance) {
    const auto tokens = tokenize_for_ml(utterance);
    std::map<std::uint32_t, std::uint64_t> counts;
    for (const auto& word : tokens) {
        const auto wrapped = "<" + word + ">";
        // Tokens contain only ASCII and two-byte Cyrillic characters; trigrams count characters.
        std::vector<std::size_t> offsets;
        for (std::size_t i = 0; i < wrapped.size();) {
            offsets.push_back(i);
            i += static_cast<unsigned char>(wrapped[i]) < 0x80 ? 1 : 2;
        }
        offsets.push_back(wrapped.size());
        for (std::size_t i = 0; i + 3 < offsets.size(); ++i) {
            ++counts[feature_bucket("c:" + wrapped.substr(offsets[i], offsets[i + 3] - offsets[i]))];
        }
    }
    for (std::size_t i = 1; i < tokens.size(); ++i) {
        ++counts[feature_bucket("b:" + tokens[i - 1] + " " + tokens[i])];
    }
    double squared_norm = 0.0;
    for (const auto& [bucket, count] : counts) {
        squared_norm += static_cast<double>(count) * static_cast<double>(count);
    }
    const double norm = std::sqrt(squared_norm);
    std::vector<SparseFeature> features;
    features.reserve(counts.size());
    for (const auto& [bucket, count] : counts) {
        features.push_back({bucket, static_cast<float>(static_cast<double>(count) / norm)});
    }
    return features;
}

bool is_bare_dot_invocation(std::string_view utterance) {
    constexpr std::array<std::string_view, 24> vocabulary{
        "алиса", "эй", "слушай", "позови", "вызови", "попроси", "поручи", "передай", "соедини",
        "переключи", "спроси", "пожалуйста", "плиз", "ну", "же", "у", "к", "с", "на", "помощь",
        "мне", "сюда", "его", "ему"
    };
    bool has_address = false;
    for (const auto& token : tokenize_for_ml(utterance)) {
        if (std::find(dot_addresses.begin(), dot_addresses.end(), token) != dot_addresses.end()) has_address = true;
        else if (std::find(vocabulary.begin(), vocabulary.end(), token) == vocabulary.end()) return false;
    }
    return has_address;
}

std::string strip_explicit_dot_wrapper(std::string_view utterance) {
    constexpr std::array<std::string_view, 19> connectors{
        "и", "а", "поручи", "попроси", "скажи", "передай", "спроси", "чтобы", "чтоб", "пусть",
        "пожалуйста", "плиз", "он", "ему", "его", "у", "него", "к", "нему"
    };
    constexpr std::array<std::string_view, 7> trailing_fillers{
        "пожалуйста", "плиз", "у", "к", "с", "для", "от"
    };
    const auto tokens = tokenize_with_spans(utterance);
    for (std::size_t idx = 0; idx < tokens.size(); ++idx) {
        if (std::find(dot_addresses.begin(), dot_addresses.end(), tokens[idx].normalized) == dot_addresses.end()) continue;
        auto start_idx = idx + 1;
        while (start_idx < tokens.size() &&
               std::find(connectors.begin(), connectors.end(), tokens[start_idx].normalized) != connectors.end()) {
            ++start_idx;
        }
        if (start_idx < tokens.size()) {
            return std::string(trim_wrapper(utterance.substr(tokens[start_idx].byte_start), true));
        }
        auto cut_idx = idx;
        while (cut_idx > 0 &&
               std::find(trailing_fillers.begin(), trailing_fillers.end(), tokens[cut_idx - 1].normalized) != trailing_fillers.end()) {
            --cut_idx;
        }
        if (cut_idx > 0) {
            const auto payload = trim_wrapper(utterance.substr(0, tokens[cut_idx].byte_start), false, true);
            if (!payload.empty()) return std::string(payload);
        }
        break;
    }
    return std::string(trim_wrapper(utterance));
}

MlClassification HashedMlClassifier::classify_detailed(std::string_view utterance) const {
    const auto features = extract_ml_features(utterance);
    MlClassification result{MlRouteClass::Alice, ml_weights::kBiasDotByScope, ml_weights::kBiasDotExplicit};
    for (const auto& [bucket, value] : features) {
        result.score_dot_by_scope = add_product(result.score_dot_by_scope, ml_weights::kWeightsDotByScope[bucket], value);
        result.score_dot_explicit = add_product(result.score_dot_explicit, ml_weights::kWeightsDotExplicit[bucket], value);
    }
    if (features.empty() || std::max(result.score_dot_by_scope, result.score_dot_explicit) < ml_weights::kMarginThreshold) {
        return result;
    }
    result.route = result.score_dot_explicit >= result.score_dot_by_scope
        ? MlRouteClass::DotExplicit : MlRouteClass::DotByScope;
    return result;
}

ClassifierResult HashedMlClassifier::classify(std::string_view utterance, int /*timeout_ms*/) {
    switch (classify_detailed(utterance).route) {
    case MlRouteClass::DotByScope: return {true, RouteTarget::Dot, "ml dot_by_scope", false};
    case MlRouteClass::DotExplicit: return {true, RouteTarget::Dot, "ml dot_explicit", true};
    case MlRouteClass::Alice: return {true, RouteTarget::Alice, "ml alice", false};
    }
    return {true, RouteTarget::Alice, "ml alice", false};
}

} // namespace dot_station::router
