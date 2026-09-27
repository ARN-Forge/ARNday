// SPDX-License-Identifier: MIT

#include <QCoreApplication>
#include <QGuiApplication>
#include <QInputMethodEvent>
#include <QMetaObject>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QQuickStyle>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "arnday/qt/engine_bridge.hpp"

using namespace std::chrono_literals;

namespace {

std::mutex warning_mutex;
std::vector<std::string> qml_warnings;

void message_handler(QtMsgType type, const QMessageLogContext& context,
                     const QString& message) {
    const QByteArray utf8 = message.toUtf8();
    std::cerr << utf8.constData() << '\n';
    if (type < QtWarningMsg) return;

    const QString category = QString::fromLatin1(context.category ? context.category : "");
    const bool qml_related = category.startsWith(QStringLiteral("qt.qml"))
        || message.contains(QStringLiteral("qrc:/qt/qml/ARNday"))
        || message.contains(QStringLiteral("ReferenceError"))
        || message.contains(QStringLiteral("TypeError"))
        || message.contains(QStringLiteral("Binding loop"))
        || message.contains(QStringLiteral("Unable to assign"))
        || message.contains(QStringLiteral("is not a type"));
    if (qml_related) {
        std::lock_guard lock(warning_mutex);
        qml_warnings.emplace_back(utf8.constData());
    }
}

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

bool wait_until(const std::function<bool()>& predicate,
                std::chrono::milliseconds timeout = 2s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (predicate()) return true;
        QThread::msleep(5);
    }
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    return predicate();
}

class MemorySecretStore final : public arnday::ISecretStore {
public:
    arnday::SecretStoreStatus store_secret(std::string_view id,
                                           std::string_view value) noexcept override {
        std::lock_guard lock(mutex_);
        values_[std::string{id}] = std::string{value};
        return arnday::SecretStoreStatus::Ok;
    }

    std::optional<std::string> load_secret(std::string_view id) noexcept override {
        std::lock_guard lock(mutex_);
        const auto it = values_.find(std::string{id});
        return it == values_.end() ? std::nullopt
                                   : std::optional<std::string>{it->second};
    }

    arnday::SecretStoreStatus delete_secret(std::string_view id) noexcept override {
        std::lock_guard lock(mutex_);
        values_.erase(std::string{id});
        return arnday::SecretStoreStatus::Ok;
    }

    bool has_secret(std::string_view id) noexcept override {
        std::lock_guard lock(mutex_);
        return values_.contains(std::string{id});
    }

    std::string_view backend_name() const noexcept override { return "Memory"; }
    std::string last_error() const noexcept override { return {}; }

private:
    std::mutex mutex_;
    std::map<std::string, std::string> values_;
};

QQuickItem* item(QObject* root, const char* object_name) {
    auto* result = root->findChild<QQuickItem*>(QString::fromLatin1(object_name),
                                                Qt::FindChildrenRecursively);
    if (!result) {
        throw std::runtime_error(std::string{"missing QML item: "} + object_name);
    }
    return result;
}

void check_sized(QQuickItem* value, const char* message) {
    check(value->width() > 1.0 && value->height() > 1.0, message);
}

void invoke_page(QObject* root, const char* method) {
    check(QMetaObject::invokeMethod(root, method, Qt::DirectConnection),
          "could not invoke QML navigation method");
    check(wait_until([] { return true; }, 30ms), "event processing failed");
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
}

void run_navigation_regression() {
    QTemporaryDir settings_dir;
    check(settings_dir.isValid(), "could not create temporary settings directory");
    const auto settings_path = std::filesystem::u8path(
        (settings_dir.path() + QStringLiteral("/settings.json")).toUtf8().constData());

    auto secrets = std::make_shared<MemorySecretStore>();
    arnday::EngineBridge bridge(secrets, settings_path);
    check(bridge.startWithConfiguredProvider(), "bridge startup failed");
    check(wait_until([&] { return bridge.ready(); }), "mock provider did not become ready");

    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("engineBridge"), &bridge);
    engine.rootContext()->setContextProperty(QStringLiteral("chatModel"), bridge.messages());
    engine.loadFromModule(QStringLiteral("ARNday"), QStringLiteral("Main"));
    check(!engine.rootObjects().isEmpty(), "Main.qml did not create a root object");

    QObject* root = engine.rootObjects().constFirst();
    check(wait_until([&] {
        auto* main_area = root->findChild<QQuickItem*>(QStringLiteral("mainArea"));
        return main_area && main_area->width() > 1.0 && main_area->height() > 1.0;
    }), "main content area never received geometry");

    auto* main_area = item(root, "mainArea");
    auto* chat_page = item(root, "chatPage");
    auto* settings_page = item(root, "settingsPage");
    auto* message_list = item(root, "chatMessageList");
    auto* composer = item(root, "chatComposer");
    auto* prompt_input = item(root, "promptInput");
    auto* send_button = item(root, "sendButton");
    auto* provider_selector = item(root, "providerSelector");
    auto* model_field = item(root, "modelField");
    auto* api_key_field = item(root, "apiKeyField");
    auto* provider_status = item(root, "providerStatus");
    auto* api_key_status = item(root, "apiKeyStatus");

    check_sized(main_area, "main content area is zero-sized");
    check(chat_page->isVisible(), "Chat page is not initially visible");
    check(!settings_page->isVisible(), "Settings page is initially visible");
    check_sized(chat_page, "Chat page is zero-sized");
    check_sized(message_list, "message list is zero-sized");
    check_sized(composer, "composer is zero-sized");
    check(prompt_input->isEnabled(), "prompt input is disabled for Mock");

    auto* window = qobject_cast<QQuickWindow*>(root);
    check(window != nullptr, "Main.qml root is not a QQuickWindow");
    QSignalSpy composer_submits(composer, SIGNAL(submit(QString)));
    check(composer_submits.isValid(), "could not observe Composer.submit");

    // Empty Enter is consumed but does not submit.
    prompt_input->setProperty("text", QStringLiteral("   \t"));
    prompt_input->setProperty("cursorPosition", prompt_input->property("text").toString().size());
    prompt_input->forceActiveFocus();
    QTest::keyClick(window, Qt::Key_Return);
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    check(composer_submits.count() == 0, "empty Enter submitted a message");

    // Shift+Enter follows TextArea's native multiline editing path.
    prompt_input->setProperty("text", QStringLiteral("first line"));
    prompt_input->setProperty("cursorPosition", prompt_input->property("text").toString().size());
    QTest::keyClick(window, Qt::Key_Return, Qt::ShiftModifier);
    QInputMethodEvent second_line_input;
    second_line_input.setCommitString(QStringLiteral("second line"));
    QCoreApplication::sendEvent(prompt_input, &second_line_input);
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    check(composer_submits.count() == 0, "Shift+Enter submitted a message");
    check(prompt_input->property("text").toString() == QStringLiteral("first line\nsecond line"),
          "Shift+Enter did not preserve multiline text");

    // Plain Enter submits the exact multiline value without adding a newline.
    QTest::keyClick(window, Qt::Key_Return);
    check(composer_submits.count() == 1, "Enter did not submit a message");
    check(composer_submits.at(0).at(0).toString() == QStringLiteral("first line\nsecond line"),
          "Enter changed the multiline message before submission");
    check(prompt_input->property("text").toString().isEmpty(),
          "Enter inserted a newline instead of clearing the submitted message");
    check(wait_until([&] { return !bridge.busy(); }),
          "keyboard-submitted Mock response did not finish");

    for (int i = 0; i < 2; ++i) {
        invoke_page(root, "openSettings");
        check(settings_page->isVisible(), "Settings page did not become visible");
        check(!chat_page->isVisible(), "Chat page stayed visible under Settings");
        check_sized(settings_page, "Settings page is zero-sized");
        check_sized(provider_selector, "provider selector is zero-sized");
        check_sized(model_field, "model field is zero-sized");
        check_sized(api_key_field, "API-key field is zero-sized");
        check_sized(provider_status, "provider status is zero-sized");
        check_sized(api_key_status, "API-key status is zero-sized");

        invoke_page(root, "openChat");
        check(chat_page->isVisible(), "Chat page did not become visible again");
        check(!settings_page->isVisible(), "Settings page stayed visible under Chat");
    }

    invoke_page(root, "openSettings");
    bridge.setSelectedProvider(QStringLiteral("gemini"));
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    check(!bridge.ready(), "production provider without key stayed ready");
    check(settings_page->isVisible(), "Settings disappeared after missing-key selection");
    check(provider_selector->isEnabled(), "provider selector disabled after missing-key selection");
    check(api_key_field->isEnabled(), "API-key field disabled for production provider");

    invoke_page(root, "openChat");
    check(!prompt_input->isEnabled(), "chat input remained enabled without provider credentials");
    const int submits_before_disabled_key = composer_submits.count();
    QTest::keyClick(window, Qt::Key_Return);
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    check(composer_submits.count() == submits_before_disabled_key,
          "keyboard submitted while the provider was unavailable");

    bridge.setSelectedProvider(QStringLiteral("mock"));
    check(wait_until([&] { return bridge.ready(); }), "returning to Mock did not restore the engine");
    check(prompt_input->isEnabled(), "chat input did not re-enable for Mock");

    // The Send button continues through the same submit path.
    prompt_input->setProperty("text", QStringLiteral("hello from Send button"));
    prompt_input->setProperty("cursorPosition", prompt_input->property("text").toString().size());
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    check(send_button->isEnabled(), "Send button did not enable for non-empty text");
    const QPointF send_center = send_button->mapToScene(
        QPointF(send_button->width() / 2.0, send_button->height() / 2.0));
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, send_center.toPoint());
    check(composer_submits.count() == submits_before_disabled_key + 1,
          "Send button did not submit exactly once");
    check(composer_submits.constLast().at(0).toString()
              == QStringLiteral("hello from Send button"),
          "Send button changed the submitted text");
    check(wait_until([&] {
        return !bridge.busy() && bridge.messages()->rowCount() >= 4;
    }), "Mock response did not stream into the message model");
    check(message_list->property("count").toInt() >= 4,
          "message list did not expose rendered message rows");
    check(wait_until([&] {
        return chat_page->property("instantiatedMessageCount").toInt() >= 4;
    }), "message delegates were not instantiated");

    bridge.shutdownEngine();
    std::lock_guard lock(warning_mutex);
    if (!qml_warnings.empty()) {
        throw std::runtime_error("QML emitted a runtime warning: " + qml_warnings.front());
    }
}

} // namespace

int main(int argc, char** argv) {
    qInstallMessageHandler(message_handler);
    QQuickStyle::setStyle(QStringLiteral("Fusion"));
    QGuiApplication app(argc, argv);

    try {
        run_navigation_regression();
        std::cout << "QML navigation regression test passed.\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "QML navigation regression test failed: " << ex.what() << '\n';
        return 1;
    }
}
