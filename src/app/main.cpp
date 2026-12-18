// SPDX-License-Identifier: MIT
//
// main.cpp — ARNday development REPL.
//
// This is temporary developer infrastructure until Qt arrives. It exists to
// prove that AssistantEngine is wired correctly (commands, events,
// streaming, confirmation, cancellation) without any real provider keys or
// network calls.
//
// Dogfood: the REPL consumes the same EngineEvent API the future Qt UI will
// consume. There is no parallel direct AgentSession path inside this file.
//
// REPL prompt is ">". Available commands:
//   /reset       — clear conversation history
//   /cancel      — cancel the active turn (cross-thread)
//   /exit        — shut down the engine and quit
//   anything else — submit as a user prompt to the engine

#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "arnday/version.hpp"
#include "arnday/platform_services.hpp"
#include "arnday/assistant_engine.hpp"
#include "arnday/engine_event.hpp"
#include "arnday/mock_model_provider.hpp"

#include <arn/core/version.hpp>

namespace {

// Single global engine pointer used by the signal handler.
arnday::AssistantEngine* g_engine = nullptr;
std::atomic<bool> g_shutting_down{false};

void on_sigint(int) {
    if (g_shutting_down.exchange(true)) return;
    if (g_engine) g_engine->request_cancel();
    // If the user hits Ctrl-C again, exit immediately.
}

void print_banner() {
    std::cout << "ARNday " << arnday::version()
              << " (engine: arn::core " << arn::core::version() << ")\n"
              << "Development REPL. Provider: offline mock. "
              << "Type /help for commands.\n\n";
}

void print_event(const arnday::EngineEvent& e) {
    switch (e.kind) {
    case arnday::EngineEventKind::Ready:
        std::cout << "[ready] provider=" << e.provider_name
                  << " model=" << e.active_model
                  << " available=[";
        for (std::size_t i = 0; i < e.available_models.size(); ++i) {
            if (i) std::cout << ",";
            std::cout << e.available_models[i];
        }
        std::cout << "]\n";
        break;
    case arnday::EngineEventKind::Token:
        std::cout << e.text << std::flush;
        break;
    case arnday::EngineEventKind::Progress:
        std::cout << "\n[" << e.text << "]\n" << std::flush;
        break;
    case arnday::EngineEventKind::ToolStarted:
        std::cout << "\n[tool-start] " << e.tool_name << "\n" << std::flush;
        break;
    case arnday::EngineEventKind::ToolFinished:
        std::cout << "[tool-finish " << e.tool_status
                  << "] " << e.tool_name;
        if (!e.ok) std::cout << " err=" << e.text;
        std::cout << "\n" << std::flush;
        break;
    case arnday::EngineEventKind::ConfirmationRequested:
        std::cout << "\n[confirm] token=" << e.confirmation_token
                  << " tool=" << e.tool_name
                  << " summary=\"" << e.text << "\""
                  << (e.changes_state ? " (state-changing)" : "")
                  << "\n" << std::flush;
        break;
    case arnday::EngineEventKind::Cancelled:
        std::cout << "\n[cancelled]\n" << std::flush;
        break;
    case arnday::EngineEventKind::ConfirmationResolved:
        std::cout << "[confirm-resolved " << e.confirmation_outcome << "] "
                  << e.tool_name << "\n" << std::flush;
        break;
    case arnday::EngineEventKind::Error:
        std::cout << "\n[error/" << arnday::to_string(e.error_stage)
                  << (e.error_code.empty() ? "" : "/" + e.error_code)
                  << "] " << e.text << "\n" << std::flush;
        break;
    case arnday::EngineEventKind::Done:
        std::cout << "\n[done ok=" << (e.ok ? "true" : "false")
                  << " cancelled=" << (e.was_cancelled ? "true" : "false")
                  << "] " << e.text << "\n" << std::flush;
        break;
    }
}

bool is_all_whitespace(const std::string& s) {
    return std::all_of(s.begin(), s.end(),
                       [](unsigned char c){ return std::isspace(c); });
}

// Drain pending events for up to @p total milliseconds total wall time
// across all waits. Returns once the bus reports closure or once no events
// have arrived for `idle_for_ms` consecutive milliseconds.
void drain_with_timeout(arnday::EventBus& bus, std::chrono::milliseconds total) {
    const auto deadline = std::chrono::steady_clock::now() + total;
    bool printed_anything = false;
    while (std::chrono::steady_clock::now() < deadline) {
        std::vector<arnday::EngineEvent> chunk;
        while (auto e = bus.try_pop()) {
            chunk.push_back(std::move(*e));
        }
        for (auto& e : chunk) {
            print_event(e);
            printed_anything = true;
        }
        if (!printed_anything) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        } else {
            printed_anything = false;
        }
    }
}

// Wait specifically for a Done event with the right cancel flag. The
// developer prompt is short and tightly-coupled to the mock, so we use a
// simple "wait until Done arrives" loop instead of a long generic drain.
std::optional<arnday::EngineEvent> wait_for_done_or_confirmation(
    arnday::EventBus& bus,
    std::chrono::milliseconds total,
    arnday::EngineEventKind terminal_kind) {

    std::vector<arnday::EngineEvent> log;
    const auto deadline = std::chrono::steady_clock::now() + total;
    while (std::chrono::steady_clock::now() < deadline) {
        // Drain any pending events into log; stop when we see a terminal
        // of the requested kind.
        while (auto e = bus.try_pop()) {
            if (e->kind == terminal_kind) {
                return e;
            }
            log.push_back(std::move(*e));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    // Dump whatever we collected so the developer sees what happened.
    for (auto& e : log) print_event(e);
    return std::nullopt;
}

} // namespace

int main() try {
    print_banner();

    // ------------------------------------------------------------------
    // Build an offline-default EngineConfig. The mock provider is
    // injected via provider_override so the secret store is never
    // consulted. This is an explicit developer-only path; production
    // callers must not set provider_override.
    // ------------------------------------------------------------------
    arnday::testing::MockConfig mock;
    mock.provider_name = "MockProvider";
    mock.model_list   = {"mock-math", "mock-note"};
    mock.preferred    = "mock-math";
    mock.script = {
        arnday::testing::MockTurnStep{
            arnday::testing::MockTurnStep::Kind::ReplyText,
            "Hello from the mock provider! Try asking me to remember something."
        }
    };

    arnday::EngineConfig cfg;
    cfg.provider_id        = arnday::ProviderId::mock;
    cfg.core_provider_type = arn::core::ProviderType::custom; // not used
    cfg.provider_override  = std::make_shared<arnday::testing::MockModelProvider>(mock);

    arnday::AssistantEngine engine(std::move(cfg));
    g_engine = &engine;
    std::signal(SIGINT, on_sigint);

    if (!engine.start()) {
        std::cerr << "Failed to start engine worker thread.\n";
        return 1;
    }

    // Wait for Ready.
    auto ready_or_error = wait_for_done_or_confirmation(
        *engine.events(), std::chrono::seconds(3),
        arnday::EngineEventKind::Ready);
    if (ready_or_error) {
        print_event(*ready_or_error);
    } else {
        std::vector<arnday::EngineEvent> log;
        engine.drain_events(log);
        for (auto& e : log) print_event(e);
    }

    // ------------------------------------------------------------------
    // REPL loop.
    // ------------------------------------------------------------------
    std::string line;
    while (true) {
        // Drain pending events between turns so Token streams tail-print cleanly.
        {
            std::vector<arnday::EngineEvent> drained;
            engine.drain_events(drained);
            for (auto& e : drained) {
                // Skip Ready (already shown once at startup).
                if (e.kind == arnday::EngineEventKind::Ready) continue;
                print_event(e);
            }
        }

        std::cout << "> " << std::flush;
        if (!std::getline(std::cin, line)) {
            std::cout << "\n"; // graceful stdin EOF
            break;
        }
        if (line.empty() || is_all_whitespace(line)) continue;

        if (line == "/exit" || line == "/quit") {
            break;
        } else if (line == "/reset") {
            engine.submit_reset();
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        } else if (line == "/cancel") {
            engine.request_cancel();
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        } else if (line == "/help") {
            std::cout << "/reset  clear conversation\n"
                         "/cancel abort the active turn\n"
                         "/exit   quit (graceful)\n";
            continue;
        }

        // Normal prompt.
        if (!engine.submit_prompt(line)) {
            std::cout << "[repl] engine not running; ignoring.\n";
            continue;
        }

        // Drain events until Done / Cancelled / Error reaches the front.
        // We also handle ConfirmationRequested inside the loop:
        //   if one arrives, simulate a "yes" approval after a short pause
        //   so the REPL demonstrates the bridge end-to-end automatically.
        bool completed = false;
        const auto turn_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (!completed
               && std::chrono::steady_clock::now() < turn_deadline) {
            auto next = wait_for_done_or_confirmation(
                *engine.events(), std::chrono::milliseconds(250),
                arnday::EngineEventKind::Done);
            // Drain everything that arrived in the meantime.
            std::vector<arnday::EngineEvent> batch;
            engine.drain_events(batch);
            for (auto& e : batch) print_event(e);
            // Did a ConfirmationRequested appear? Auto-approve.
            for (auto& e : batch) {
                if (e.kind == arnday::EngineEventKind::ConfirmationRequested) {
                    std::cout << "[repl-auto-approve] " << e.confirmation_token << "\n";
                    engine.submit_answer_confirmation(e.confirmation_token, /*approved=*/true);
                }
            }
            if (next) {
                print_event(*next);
                completed = true;
            }
        }
    }

    std::cout << "\nShutting down...\n" << std::flush;
    engine.shutdown();
    g_engine = nullptr;
    return 0;
} catch (const std::exception& ex) {
    std::cerr << "fatal: " << ex.what() << '\n';
    if (g_engine) { g_engine->shutdown(); g_engine = nullptr; }
    return 1;
} catch (...) {
    std::cerr << "fatal: unknown exception\n";
    if (g_engine) { g_engine->shutdown(); g_engine = nullptr; }
    return 1;
}
