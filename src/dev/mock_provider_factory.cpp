// SPDX-License-Identifier: MIT
//
// mock_provider_factory.cpp — implementation of `produce_mock_provider`.
//
// Lives in arnday_dev (alongside MockModelProvider itself) so that
// arnday_engine never has to link MockModelProvider. The factory entry point
// `produce_mock_provider` is declared in arnday/provider_kind.hpp, which is
// shared by both libraries. Each library contributes the symbols it owns.

#include "arnday/provider_kind.hpp"

#include "arnday/mock_model_provider.hpp"

namespace arnday {

std::shared_ptr<arn::core::IModelProvider> produce_mock_provider() {
    // Provider instances contain conversation history and cancellation state;
    // each engine/session therefore receives its own instance.
    return std::make_shared<testing::MockModelProvider>();
}

} // namespace arnday
