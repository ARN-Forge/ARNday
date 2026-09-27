// SPDX-License-Identifier: MIT
//
// provider_kind.cpp — see header for design.
//
// This translation unit contains ONLY the production side of the factory.
// The mock side lives in src/dev/mock_provider_factory.cpp so that
// arnday_engine does not have to link MockModelProvider.

#include "arnday/provider_kind.hpp"

#include <vector>

#include <arn/core/provider/model_provider.hpp>

namespace arnday {

std::shared_ptr<arn::core::IModelProvider> produce_provider(ProviderId p) {
    if (p == ProviderId::mock) {
        return nullptr;
    }
    return arn::core::create_provider(to_core_provider_type(p));
}

std::string_view human_provider_name(ProviderId p) noexcept {
    switch (p) {
    case ProviderId::mock:       return "Mock / Development";
    case ProviderId::gemini:     return "Gemini";
    case ProviderId::deepseek:   return "DeepSeek";
    case ProviderId::openrouter: return "OpenRouter";
    }
    return "Mock / Development";
}

std::vector<ProviderId> selectable_providers() noexcept {
    return {
        ProviderId::mock,
        ProviderId::openrouter,
        ProviderId::gemini,
        ProviderId::deepseek,
    };
}

std::string_view model_placeholder_label() noexcept {
    return "Provider default";
}

} // namespace arnday
