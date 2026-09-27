// SPDX-License-Identifier: MIT
//
// provider_kind.hpp — single-owner provider construction in ARNday.
//
// This is the *one* place in ARNday that knows how to turn an ARNday
// ProviderId into an `arn::core::IModelProvider` for a real production
// network. UI code and EngineBridge code call into this factory instead of
// dispatching on ProviderId themselves, so adding a fourth production
// provider is a single-file change here.
//
// ARN Core already owns the wire-protocol implementation (Gemini / DeepSeek /
// OpenRouter HTTP/SSE/retries). ARNday never reimplements any of that.
//
// `produce_mock_provider` is a separate function so tests and the REPL can
// produce the deterministic MockModelProvider without going through the
// production constructor (which would attempt real network calls).

#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "arnday/platform_services.hpp"

namespace arnday {

class MockModelProvider;

/// Produce the offline MockModelProvider. Always non-null; never reaches
/// the network. Used by both the GUI's "Mock / Development" mode and all
/// Slice 2 / Slice 4 offline tests.
[[nodiscard]] std::shared_ptr<arn::core::IModelProvider> produce_mock_provider();

/// Produce an `arn::core::IModelProvider` for a real production provider.
///
/// Returns nullptr for ProviderId::mock (callers should use
/// `produce_mock_provider` instead).
///
/// For production providers this returns the result of
/// `arn::core::create_provider(to_core_provider_type(p))`. The returned
/// provider is **unconfigured** — the caller is expected to pass it to
/// `arn::core::AgentSession::configure_provider(provider, api_key)` along
/// with a real API key.
[[nodiscard]] std::shared_ptr<arn::core::IModelProvider>
produce_provider(ProviderId p);

/// Convenience for the GUI/REPL: a human-readable provider name safe to
/// display. We deliberately do NOT expose `arn::core::provider_type_name`
/// from QML because that returns the ARN Core enum spelling and may shift
/// between ARN Core versions. This function is the canonical user-facing
/// spelling for ARNday.
[[nodiscard]] std::string_view human_provider_name(ProviderId p) noexcept;

/// Returns the list of selectable ProviderIds in stable display order.
[[nodiscard]] std::vector<ProviderId> selectable_providers() noexcept;

/// Returns the canonical user-facing label for an empty / unset model
/// placeholder (e.g. "provider default").
[[nodiscard]] std::string_view model_placeholder_label() noexcept;

} // namespace arnday
