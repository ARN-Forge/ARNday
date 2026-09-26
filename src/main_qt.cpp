// SPDX-License-Identifier: MIT
//
// main_qt.cpp — ARNday GUI entry point.
//
// Responsibilities:
//   * Create a QGuiApplication.
//   * Construct the EngineBridge and register it as a context property under
//     "engineBridge" so QML can reach it.
//   * Register the ChatMessageModel under "chatModel".
//   * Set up the QSettings (organization / app name) for future Qt-side
//     preferences persistence (not yet used in Slice 3).
//   * Load src/qml/Main.qml.
//   * On exit, drive EngineBridge::shutdownEngine() deterministically.
//
// We do NOT touch the headless REPL entry point at src/app/main.cpp.

#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QSettings>
#include <QSurfaceFormat>
#include <memory>

#include "arnday/qt/engine_bridge.hpp"
#include "arnday/qt/message_model.hpp"

namespace {

// Ensure the QML engine can find QML files shipped by this executable via
// the QML import path registered by qt_add_qml_module (URI = ARNday).
// (Hook left in place so future slices can add path augmentation without
// rewriting main().)
void register_qml_import_paths(QQmlApplicationEngine& engine, const QUrl& root) {
    Q_UNUSED(engine);
    Q_UNUSED(root);
}

} // namespace

int main(int argc, char* argv[]) {
    QCoreApplication::setOrganizationName("ARN");
    QCoreApplication::setOrganizationDomain("arn.local");
    QCoreApplication::setApplicationName("ARNday");
    QSettings::setDefaultFormat(QSettings::IniFormat);

    // Force the modern QtQuick.Controls 2 style — Slice 3 visual direction
    // is "clean, modern, dark by default" which Fusion/Basic do not provide.
    QQuickStyle::setStyle("Fusion");

    QGuiApplication app(argc, argv);

    arnday::EngineBridge bridge;
    if (!bridge.startWithMockProvider()) {
        return 1;
    }
    bridge.refreshApiKeyConfigured();

    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty("engineBridge", &bridge);
    engine.rootContext()->setContextProperty("chatModel", bridge.messages());

    QObject::connect(&engine, &QQmlApplicationEngine::objectCreationFailed,
                     &app, []() { QCoreApplication::exit(-1); },
                     Qt::QueuedConnection);

    engine.loadFromModule("ARNday", "Main");

    const int rc = app.exec();
    bridge.shutdownEngine();
    return rc;
}
