cmake_minimum_required(VERSION 3.20)

if (POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()

project(arnday
    VERSION 0.1.0
    DESCRIPTION "ARNday — personal AI assistant built on ARN Core"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(CTest)

# Resolve OpenSSL in this directory on Windows so its imported targets are
# visible both to ARN Core and to the runtime-DLL deployment helper below.
# When ARN Core is added as a sibling subdirectory, targets created by its own
# find_package(OpenSSL) call are scoped to that subdirectory and cannot be
# queried from this parent directory.
if (WIN32)
    find_package(OpenSSL REQUIRED)
endif()

# -----------------------------------------------------------------------------
# ARN Core dependency
# -----------------------------------------------------------------------------
# Strategy (mirrors ARN Code / ARN Core docs/getting-started.md):
#   1. Prefer installed package  -> find_package(arn_core 0.1.0 CONFIG REQUIRED)
#   2. Fall back to a sibling checkout (../arn-core) via add_subdirectory for
#      local development without modifying ARN Core.
#   3. FetchContent fallback is intentionally NOT used — ARN Core must not be
#      silently re-fetched. If both above fail the build fails loudly.
# -----------------------------------------------------------------------------

set(ARNDAY_ARN_CORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../arn-core"
    CACHE PATH "Path to a local ARN Core checkout (sibling repo).")

set(ARNDAY_ARN_CORE_SOURCE "unknown" CACHE INTERNAL "How ARN Core was resolved")

find_package(arn_core 0.1.0 CONFIG QUIET)
if (arn_core_FOUND)
    set(ARNDAY_ARN_CORE_SOURCE "find_package(arn_core)")
elseif (EXISTS "${ARNDAY_ARN_CORE_DIR}/CMakeLists.txt")
    message(STATUS "ARNday: arn_core package not found locally; using sibling ARN Core at ${ARNDAY_ARN_CORE_DIR}")
    # ARN Core is a dependency here. Keep its standalone tests out of ARNday's
    # CTest registry; EXCLUDE_FROM_ALL otherwise registers test executables
    # that are intentionally not built by the ARNday build.
    set(_arnday_saved_build_testing "${BUILD_TESTING}")
    set(BUILD_TESTING OFF)
    add_subdirectory("${ARNDAY_ARN_CORE_DIR}" "${CMAKE_BINARY_DIR}/_arn_core_build" EXCLUDE_FROM_ALL)
    set(BUILD_TESTING "${_arnday_saved_build_testing}")
    unset(_arnday_saved_build_testing)
    set(ARNDAY_ARN_CORE_SOURCE "add_subdirectory(${ARNDAY_ARN_CORE_DIR})")
else()
    message(FATAL_ERROR
        "ARNday: could not locate ARN Core. Either install arn_core 0.1.0 "
        "(find_package) or set ARNDAY_ARN_CORE_DIR to a local ARN Core checkout.")
endif()

# -----------------------------------------------------------------------------
# Common include / compile setup
# -----------------------------------------------------------------------------
function(arnday_apply_common_settings target)
    target_include_directories(${target}
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:${CMAKE_INCLUDEDIR}>
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_compile_features(${target} PUBLIC cxx_std_23)
    if (MSVC)
        target_compile_options(${target} PRIVATE /utf-8)
    endif()
endfunction()

# -----------------------------------------------------------------------------
# arnday_core — settings, platform services, secret store plumbing
# -----------------------------------------------------------------------------
add_library(arnday_core STATIC
    src/version.cpp
    src/settings/settings.cpp
    src/platform/platform_services.cpp
)
arnday_apply_common_settings(arnday_core)
target_link_libraries(arnday_core PUBLIC arn::core)
if (WIN32)
    target_link_libraries(arnday_core PUBLIC crypt32)
endif()

# -----------------------------------------------------------------------------
# Secret store backend — Windows Credential Manager, the Secret Service via
# libsecret on Linux, or the stub (every call Unsupported; never plaintext).
# -----------------------------------------------------------------------------
if (UNIX AND NOT APPLE)
    option(ARNDAY_USE_LIBSECRET
        "Linux: store API keys in the Secret Service via libsecret (OFF = stub, keys cannot be saved)" ON)
endif()
if (WIN32)
    add_library(arnday_secret_store STATIC
        src/platform/windows/secret_store_windows.cpp
    )
elseif (UNIX AND NOT APPLE AND ARNDAY_USE_LIBSECRET)
    # Debian/Ubuntu: libsecret-1-dev.
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(ARNDAY_LIBSECRET REQUIRED IMPORTED_TARGET libsecret-1)
    add_library(arnday_secret_store STATIC
        src/platform/linux/secret_store_libsecret.cpp
    )
else()
    add_library(arnday_secret_store STATIC
        src/platform/stub/secret_store_stub.cpp
    )
endif()
arnday_apply_common_settings(arnday_secret_store)
target_link_libraries(arnday_secret_store
    PUBLIC arnday_core
)
if (WIN32)
    target_link_libraries(arnday_secret_store PUBLIC advapi32)
elseif (TARGET PkgConfig::ARNDAY_LIBSECRET)
    target_link_libraries(arnday_secret_store PRIVATE PkgConfig::ARNDAY_LIBSECRET)
endif()
add_library(arnday::secret_store ALIAS arnday_secret_store)

# -----------------------------------------------------------------------------
# arnday_engine — AssistantEngine, EventBus, EngineEvent, tools.
# -----------------------------------------------------------------------------
add_library(arnday_engine STATIC
    src/engine/assistant_engine.cpp
    src/engine/event_bus.cpp
    src/engine/engine_event.cpp
    src/engine/provider_kind.cpp
    src/tools/current_datetime_tool.cpp
    src/tools/memory_note_tool.cpp
)
arnday_apply_common_settings(arnday_engine)
target_link_libraries(arnday_engine PUBLIC arnday_core arn::core arnday::secret_store)
add_library(arnday::engine ALIAS arnday_engine)

# -----------------------------------------------------------------------------
# arnday_dev — MockModelProvider and the mock side of the provider factory.
# Linked into the REPL executable, the Qt GUI executable (for the offline
# smoke path), and the slice-2/3 test binaries. Never into arnday_core or
# arnday_engine itself — the factory entry point declared in
# arnday/provider_kind.hpp is satisfied by this library, so any code that
# wants to produce a MockModelProvider must link arnday_dev.
# -----------------------------------------------------------------------------
add_library(arnday_dev STATIC
    src/dev/mock_model_provider.cpp
    src/dev/mock_provider_factory.cpp
)
arnday_apply_common_settings(arnday_dev)
target_link_libraries(arnday_dev PUBLIC arnday_core arn::core)
add_library(arnday::dev ALIAS arnday_dev)

add_library(arnday::core ALIAS arnday_core)

# -----------------------------------------------------------------------------
# arnday_shellbridge — ShellBridge v1 (M2): the JSON protocol between the C++
# backend and the TypeScript frontend, plus the platform-neutral bridge that
# drives AssistantEngine. No WebView2, no Win32, no Qt: always built, and
# tested without a web view. The native shells (WebView2 today, WebKitGTK
# later) only move JSON strings in and out.
# -----------------------------------------------------------------------------
add_library(arnday_shellbridge STATIC
    src/shell/protocol.cpp
    src/shell/shell_bridge.cpp
    src/shell/transcript.cpp
)
arnday_apply_common_settings(arnday_shellbridge)
target_link_libraries(arnday_shellbridge
    PUBLIC arnday_core arnday::engine arnday::secret_store
    # produce_mock_provider() for the offline "Mock / Development" provider,
    # exactly as the Qt GUI uses it.
    PRIVATE arnday::dev)
add_library(arnday::shellbridge ALIAS arnday_shellbridge)

# -----------------------------------------------------------------------------
# Runtime DLL deployment — Windows only.
#
# arn::core transitively links OpenSSL::SSL / OpenSSL::Crypto (via the
# FetchContent cpp-httplib dependency used for HTTPS providers). The Windows
# loader must find libssl-4-x64.dll / libcrypto-4-x64.dll next to each
# executable at runtime; otherwise we get STATUS_DLL_NOT_FOUND
# (0xC0000135) when launching arnday.exe, arnday_gui.exe or any test binary.
# -----------------------------------------------------------------------------
if (WIN32 AND TARGET OpenSSL::SSL AND TARGET OpenSSL::Crypto)
    # FindOpenSSL exposes the MSVC import libraries as TARGET_FILE, not the
    # runtime DLLs. Discover the latter beside the selected OpenSSL install.
    get_filename_component(_arnday_openssl_root "${OPENSSL_INCLUDE_DIR}" DIRECTORY)
    file(GLOB _arnday_openssl_runtime_dlls CONFIGURE_DEPENDS
        "${_arnday_openssl_root}/bin/libssl-*.dll"
        "${_arnday_openssl_root}/bin/libcrypto-*.dll"
    )

    if (_arnday_openssl_runtime_dlls)
        function(arnday_deploy_openssl_dlls target)
            add_custom_command(TARGET ${target} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E make_directory
                    "$<TARGET_FILE_DIR:${target}>"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    ${_arnday_openssl_runtime_dlls}
                    "$<TARGET_FILE_DIR:${target}>"
                COMMENT "Deploying OpenSSL runtime DLLs next to ${target}"
                VERBATIM
            )
        endfunction()
    else()
        function(arnday_deploy_openssl_dlls target)
            # A static OpenSSL installation has no runtime DLLs to deploy.
        endfunction()
    endif()
else()
    function(arnday_deploy_openssl_dlls target)
        # No-op on non-Windows or when OpenSSL isn't an imported target.
    endfunction()
endif()

# -----------------------------------------------------------------------------
# Headless REPL executable — unchanged from Slice 2.
# -----------------------------------------------------------------------------
add_executable(arnday src/app/main.cpp)
target_link_libraries(arnday
    PRIVATE
        arnday_core
        arnday::secret_store
        arnday::engine
        arnday::dev
)
arnday_deploy_openssl_dlls(arnday)

# -----------------------------------------------------------------------------
# arnday_shell — the new native shell (M2/M6): C++23 + system web view +
# TypeScript frontend, no Qt. The web view is chosen per platform:
#   Windows : Microsoft Edge WebView2 (src/shell/windows)
#   Linux   : GTK 4 + WebKitGTK 6.0 via pkg-config (src/shell/linux, M6)
# Off by default so existing builds are unchanged:
#
#   cmake -S . -B build -DARNDAY_BUILD_SHELL=ON -DARNDAY_FETCH_WEBVIEW2_SDK=ON   (Windows)
#   cmake -S . -B build -DARNDAY_BUILD_SHELL=ON -DARNDAY_BUILD_QT_GUI=OFF        (Linux)
#   (cd shell/frontend && npm ci && npm run build)   # before building
# -----------------------------------------------------------------------------
option(ARNDAY_BUILD_SHELL "Build the native shell (arnday_shell): WebView2 on Windows, WebKitGTK on Linux" OFF)
set(ARNDAY_SHELL_FRONTEND_DIST "${CMAKE_CURRENT_SOURCE_DIR}/shell/frontend/dist" CACHE PATH
    "Built TypeScript frontend (npm run build in shell/frontend)")

# Copy the built frontend next to an executable (<exe dir>/frontend).
function(arnday_deploy_shell_frontend target)
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E remove_directory "$<TARGET_FILE_DIR:${target}>/frontend"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${ARNDAY_SHELL_FRONTEND_DIST}"
                "$<TARGET_FILE_DIR:${target}>/frontend"
        COMMENT "Deploying the shell frontend next to ${target}"
        VERBATIM)
endfunction()

if (ARNDAY_BUILD_SHELL)
    if (NOT WIN32 AND NOT (UNIX AND NOT APPLE))
        message(FATAL_ERROR "ARNDAY_BUILD_SHELL: only the Windows (WebView2) and Linux (WebKitGTK) shells exist.")
    endif()
    if (NOT EXISTS "${ARNDAY_SHELL_FRONTEND_DIST}/index.html")
        message(WARNING
            "ARNday shell: the frontend is not built (${ARNDAY_SHELL_FRONTEND_DIST}/index.html missing).\n"
            "Run: cd shell/frontend && npm ci && npm run build — then build again.")
    endif()
endif()

if (ARNDAY_BUILD_SHELL AND WIN32)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/ArndayWebView2.cmake)
    arnday_find_webview2_sdk()

    add_library(arnday_shell_win STATIC
        src/shell/windows/webview2_shell.cpp
        src/shell/windows/shell_app.cpp
    )
    arnday_apply_common_settings(arnday_shell_win)
    target_compile_definitions(arnday_shell_win PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(arnday_shell_win PUBLIC arnday::shellbridge arnday::webview2)

    add_executable(arnday_shell WIN32 src/shell/windows/main.cpp)
    arnday_apply_common_settings(arnday_shell)
    target_link_libraries(arnday_shell PRIVATE arnday_shell_win)
    arnday_deploy_openssl_dlls(arnday_shell)

    if (EXISTS "${ARNDAY_SHELL_FRONTEND_DIST}/index.html")
        arnday_deploy_shell_frontend(arnday_shell)
    endif()
endif()

if (ARNDAY_BUILD_SHELL AND UNIX AND NOT APPLE)
    # GTK 4 + WebKitGTK 6.0 (see src/shell/linux/webkitgtk_shell.hpp for why
    # not GTK 3 + WebKitGTK 4.1). Debian/Ubuntu: libwebkitgtk-6.0-dev libgtk-4-dev.
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(ARNDAY_WEBKITGTK REQUIRED IMPORTED_TARGET webkitgtk-6.0 gtk4)

    # The web view host alone (no engine): also used by arnday_webkitgtk_shell_test.
    add_library(arnday_shell_gtk STATIC src/shell/linux/webkitgtk_shell.cpp)
    arnday_apply_common_settings(arnday_shell_gtk)
    target_link_libraries(arnday_shell_gtk PUBLIC PkgConfig::ARNDAY_WEBKITGTK)

    # One window + one bridge + one engine (shared with the e2e test).
    add_library(arnday_shell_linux STATIC src/shell/linux/shell_app.cpp)
    arnday_apply_common_settings(arnday_shell_linux)
    target_link_libraries(arnday_shell_linux PUBLIC arnday_shell_gtk arnday::shellbridge)

    add_executable(arnday_shell src/shell/linux/main.cpp)
    arnday_apply_common_settings(arnday_shell)
    target_link_libraries(arnday_shell PRIVATE arnday_shell_linux)
    if (EXISTS "${ARNDAY_SHELL_FRONTEND_DIST}/index.html")
        arnday_deploy_shell_frontend(arnday_shell)
    endif()
endif()

# -----------------------------------------------------------------------------
# Qt 6 GUI executable — Slice 3.
#
# Qt is discovered at configure time. The path is intentionally NOT hard-coded
# into this file. Typical invocation:
#   cmake -S . -B build -G "Visual Studio 18 2026" -A x64 ^
#         -DCMAKE_PREFIX_PATH="D:/Qt/6.11.1/msvc2022_64"
# Or via Qt6_DIR / VCPKG / conan-style presets. The build fails loudly if Qt
# is not found, rather than silently skipping the GUI.
# -----------------------------------------------------------------------------
option(ARNDAY_BUILD_QT_GUI "Build the Qt 6 / QML desktop GUI" ON)
set(ARNDAY_QT_MIN_VERSION "6.5" CACHE STRING "Minimum Qt version required for the GUI")

if (ARNDAY_BUILD_QT_GUI)
    find_package(Qt6 ${ARNDAY_QT_MIN_VERSION} REQUIRED COMPONENTS
        Core
        Gui
        Qml
        Quick
        QuickControls2
    )
    # Pulled in implicitly by find_package but make explicit so we can
    # document intent.
    find_package(Qt6 ${ARNDAY_QT_MIN_VERSION} REQUIRED COMPONENTS LinguistTools)

    # Qt's qt_add_qml_module expects a qmldir file per extra import path.
    # We use the modern default which auto-generates them.
    qt_policy(SET QTP0004 NEW)

    # Use Qt 6's recommended project setup. Sets sensible defaults for
    # AUTOMOC / AUTORCC / AUTOUIC, and prepares the ground for qt_add_*
    # helpers below. Requires Qt >= 6.5.
    qt_standard_project_setup(REQUIRES ${ARNDAY_QT_MIN_VERSION})

    # QML module — URI must be unique per package. We use the project's
    # npm-style namespace "ARNday" so QML files import via `import ARNday`
    # (rare here since QML is internal) and so Qt tooling treats them as a
    # single module.
    add_library(arnday_qt_bridge STATIC
        src/qt/engine_bridge.cpp
        src/qt/message_model.cpp
        include/arnday/qt/engine_bridge.hpp
        include/arnday/qt/message_model.hpp
    )
    arnday_apply_common_settings(arnday_qt_bridge)
    # AUTOMOC / AUTORCC must run on any target that contains Q_OBJECT
    # classes. We set them explicitly on this static library because
    # qt_standard_project_setup()'s global defaults do not always reach
    # hand-rolled add_library() targets in standalone configurations.
    set_target_properties(arnday_qt_bridge PROPERTIES
        AUTOMOC ON
        AUTORCC ON
        AUTOMOC_INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )
    target_link_libraries(arnday_qt_bridge
        PUBLIC
            arnday_core
            arnday::engine
            arnday::secret_store
            arnday::dev
            Qt6::Core
            Qt6::Gui
            Qt6::Qml
    )
    add_library(arnday::qt_bridge ALIAS arnday_qt_bridge)

    # The GUI executable.
    qt_add_executable(arnday_gui
        MANUAL_FINALIZATION
        src/main_qt.cpp
    )
    target_link_libraries(arnday_gui
        PRIVATE
            arnday::qt_bridge
            Qt6::Core
            Qt6::Gui
            Qt6::Qml
            Qt6::Quick
            Qt6::QuickControls2
    )

    # Register the QML module with the executable. We list every QML file
    # we ship so Qt generates the right import metadata and `qt_add_qml_module`
    # can run the linter (if enabled) on them.
    set(ARNDAY_QML_FILES
        src/qml/Main.qml
        src/qml/components/Sidebar.qml
        src/qml/components/SidebarButton.qml
        src/qml/components/ChatMessage.qml
        src/qml/components/Composer.qml
        src/qml/components/ConfirmationCard.qml
        src/qml/components/ActivityIndicator.qml
        src/qml/pages/ChatPage.qml
        src/qml/pages/SettingsPage.qml
    )
    qt_add_qml_module(arnday_gui
        URI ARNday
        VERSION 1.0
        QML_FILES ${ARNDAY_QML_FILES}
    )

    # Qt 6's add_executable-style manual finalization requires us to call
    # qt_finalize_executable after all QML modules + resources are attached.
    # Without this the runtime cannot find QML imports.
    qt_finalize_executable(arnday_gui)

    # OpenSSL deploy (for the engine's provider network stack). Harmless
    # while we are using MockModelProvider; correct once real providers are
    # wired in.
    arnday_deploy_openssl_dlls(arnday_gui)

    # Deploy Qt runtime + QML plugins next to the executable so it can run
    # outside Visual Studio / without Qt on PATH. Uses Qt's own
    # `windeployqt6.exe` from the Qt install tree. Path is taken from
    # Qt6_DIR's `bin/` directory so it tracks the kit in use.
    if (WIN32)
        get_target_property(_qt_bin_dir Qt6::qmake LOCATION)
        get_filename_component(_qt_bin_dir "${_qt_bin_dir}" DIRECTORY)
        find_program(ARNDAY_WINDEPLOYQT_EXE
            NAMES windeployqt6.exe windeployqt.exe
            HINTS "${_qt_bin_dir}"
            NO_DEFAULT_PATH
        )
        if (ARNDAY_WINDEPLOYQT_EXE)
            add_custom_command(TARGET arnday_gui POST_BUILD
                COMMAND "${ARNDAY_WINDEPLOYQT_EXE}"
                    --no-translations
                    --no-system-d3d-compiler
                    --no-opengl-sw
                    # --qmldir tells windeployqt which QML sources to scan so
                    # it can also stage the matching QML modules under
                    # $<TARGET_FILE_DIR>/qml/. Without this flag a fresh
                    # build needed a second manual windeployqt invocation.
                    --qmldir "${CMAKE_CURRENT_SOURCE_DIR}/src/qml"
                    "$<TARGET_FILE:arnday_gui>"
                COMMENT "Running windeployqt for arnday_gui (DLLs + QML modules)"
                VERBATIM
            )
        else()
            message(WARNING
                "ARNday: windeployqt6.exe not found near Qt; runtime DLLs will "
                "need to be deployed manually for arnday_gui to run.")
        endif()

        # Hardening: pin the Qt install prefix via a qt.conf file placed next
        # to arnday_gui.exe. This is purely defensive — it stops Qt's
        # plugin / QML search from ever consulting a non-MSVC Qt
        # installation even if one happens to be on PATH.
        file(READ "${CMAKE_CURRENT_SOURCE_DIR}/cmake/qt.conf.in"
             _arnday_qt_conf_template)
        string(REPLACE "@QT_MSVC_PREFIX@"
               "${_qt_bin_dir}/.."
               _arnday_qt_conf_contents "${_arnday_qt_conf_template}")
        # file(GENERATE ...) evaluates at generate time once the target's
        # location is known. We emit a qt.conf next to arnday_gui.exe.
        file(GENERATE OUTPUT "$<TARGET_FILE_DIR:arnday_gui>/qt.conf"
             CONTENT "${_arnday_qt_conf_contents}")
    endif()
endif()

# -----------------------------------------------------------------------------
# Tests
# -----------------------------------------------------------------------------
option(ARNDAY_BUILD_TESTS "Build ARNday tests" ON)
if (ARNDAY_BUILD_TESTS)
    enable_testing()

    # --- Slice 1 tests (preserved verbatim) -----------------------------
    add_executable(arnday_settings_test tests/settings_test.cpp)
    target_link_libraries(arnday_settings_test PRIVATE arnday_core)
    add_test(NAME arnday_settings COMMAND arnday_settings_test)

    add_executable(arnday_secret_store_test tests/secret_store_test.cpp)
    target_link_libraries(arnday_secret_store_test PRIVATE arnday_core arnday::secret_store)
    add_test(NAME arnday_secret_store COMMAND arnday_secret_store_test)
    if (TARGET PkgConfig::ARNDAY_LIBSECRET)
        # Linux: a real Secret Service round-trip in a private D-Bus session
        # with a throwaway gnome-keyring (never the user's keyring) ...
        add_test(NAME arnday_secret_store_libsecret
                 COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_with_test_keyring.sh"
                         $<TARGET_FILE:arnday_secret_store_test>)
        set_tests_properties(arnday_secret_store_libsecret PROPERTIES
            ENVIRONMENT "ARNDAY_EXPECT_SECRET_SERVICE=1" TIMEOUT 60 SKIP_RETURN_CODE 77)
        # ... and Unsupported (no plaintext fallback) when no bus is reachable.
        add_test(NAME arnday_secret_store_no_bus COMMAND arnday_secret_store_test)
        set_tests_properties(arnday_secret_store_no_bus PROPERTIES ENVIRONMENT
            "ARNDAY_EXPECT_SECRET_STORE_UNSUPPORTED=1;DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent/arnday-no-bus")
    endif()

    add_executable(arnday_version_test tests/version_test.cpp)
    target_link_libraries(arnday_version_test PRIVATE arnday_core)
    add_test(NAME arnday_version COMMAND arnday_version_test)

    # --- Slice 2 tests (preserved verbatim) -----------------------------
    add_executable(arnday_event_bus_test tests/event_bus_test.cpp)
    target_link_libraries(arnday_event_bus_test PRIVATE arnday_core arnday::engine)
    add_test(NAME arnday_event_bus COMMAND arnday_event_bus_test)

    add_executable(arnday_engine_lifecycle_test tests/engine_lifecycle_test.cpp)
    target_link_libraries(arnday_engine_lifecycle_test
        PRIVATE arnday_core arnday::engine arnday::dev)
    add_test(NAME arnday_engine_lifecycle COMMAND arnday_engine_lifecycle_test)

    add_executable(arnday_engine_cancellation_test tests/engine_cancellation_test.cpp)
    target_link_libraries(arnday_engine_cancellation_test
        PRIVATE arnday_core arnday::engine arnday::dev)
    add_test(NAME arnday_engine_cancellation COMMAND arnday_engine_cancellation_test)

    add_executable(arnday_engine_confirmation_test tests/engine_confirmation_test.cpp)
    target_link_libraries(arnday_engine_confirmation_test
        PRIVATE arnday_core arnday::engine arnday::dev)
    add_test(NAME arnday_engine_confirmation COMMAND arnday_engine_confirmation_test)

    add_executable(arnday_secret_boundary_test tests/engine_secret_boundary_test.cpp)
    target_link_libraries(arnday_secret_boundary_test
        PRIVATE arnday_core arnday::engine arnday::secret_store arnday::dev)
    add_test(NAME arnday_engine_secret_boundary COMMAND arnday_secret_boundary_test)

    # --- Slice 3 non-visual tests ---------------------------------------
    # ChatMessageModel is a plain QObject; we can instantiate it under
    # QCoreApplication (no QGuiApplication needed). This keeps the
    # non-visual Qt-adapter logic testable without a window system.
    if (ARNDAY_BUILD_QT_GUI)
        # Qt6::Test provides QSignalSpy.
        find_package(Qt6 ${ARNDAY_QT_MIN_VERSION} REQUIRED COMPONENTS Test)
        add_executable(arnday_message_model_test tests/message_model_test.cpp)
        # Run moc on this executable too: it includes the Q_OBJECT header
        # transitively through arnday::qt_bridge (its Q_OBJECTs are baked
        # into the lib, but the executable still needs the moc-generated
        # glue for Qt's static-metaobject lookup).
        set_target_properties(arnday_message_model_test PROPERTIES AUTOMOC ON)
        target_link_libraries(arnday_message_model_test
            PRIVATE arnday_core arnday::qt_bridge Qt6::Core Qt6::Test)
        add_test(NAME arnday_message_model COMMAND arnday_message_model_test)

        add_executable(arnday_engine_bridge_provider_test
            tests/engine_bridge_provider_test.cpp)
        set_target_properties(arnday_engine_bridge_provider_test PROPERTIES AUTOMOC ON)
        target_link_libraries(arnday_engine_bridge_provider_test
            PRIVATE arnday_core arnday::qt_bridge Qt6::Core Qt6::Test)
        add_test(NAME arnday_engine_bridge_provider
            COMMAND arnday_engine_bridge_provider_test)

        # Instantiate the same compiled QML module as the production GUI and
        # assert that both routed pages receive geometry, expose their expected
        # controls, survive repeated navigation, and render a Mock response.
        qt_add_executable(arnday_qml_navigation_test
            MANUAL_FINALIZATION
            tests/qml_navigation_test.cpp
        )
        target_link_libraries(arnday_qml_navigation_test
            PRIVATE
                arnday::qt_bridge
                Qt6::Core
                Qt6::Gui
                Qt6::Qml
                Qt6::Quick
                Qt6::QuickControls2
                Qt6::Test
        )
        qt_add_qml_module(arnday_qml_navigation_test
            URI ARNday
            VERSION 1.0
            OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/qml_test/ARNday"
            QML_FILES ${ARNDAY_QML_FILES}
        )
        qt_finalize_executable(arnday_qml_navigation_test)
        add_test(NAME arnday_qml_navigation COMMAND arnday_qml_navigation_test)
        set_tests_properties(arnday_qml_navigation PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
        )

        # --- M1 bridge regression tests (B1, B3, B6, B7 at the Qt boundary) ---
        add_executable(arnday_engine_bridge_m1_test tests/engine_bridge_m1_test.cpp)
        set_target_properties(arnday_engine_bridge_m1_test PROPERTIES AUTOMOC ON)
        target_link_libraries(arnday_engine_bridge_m1_test
            PRIVATE arnday_core arnday::qt_bridge Qt6::Core)
        add_test(NAME arnday_engine_bridge_m1 COMMAND arnday_engine_bridge_m1_test)

        # The Qt test executables are not processed by windeployqt (only
        # arnday_gui is), so on a machine without Qt on PATH they cannot find
        # Qt6Test(d).dll etc. and Windows shows a modal "DLL not found" dialog.
        # Let ctest put the Qt kit's bin/ directory (and its QML/plugins)
        # in front of PATH for exactly these tests.
        set(ARNDAY_QT_TEST_TARGETS
            arnday_message_model
            arnday_engine_bridge_provider
            arnday_qml_navigation
            arnday_engine_bridge_m1)
        if (WIN32)
            foreach(qt_test ${ARNDAY_QT_TEST_TARGETS})
                set_property(TEST ${qt_test} APPEND PROPERTY ENVIRONMENT_MODIFICATION
                    "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")
            endforeach()
        endif()
    endif()

    # --- Slice 4 provider-configuration tests ---------------------------
    # Pure-C++ provider mapping tests. No Qt, no network, no key files.
    # Links against arnday_engine because selectable_providers lives in
    # src/engine/provider_kind.cpp, and against arnday_dev because
    # produce_mock_provider lives in src/dev/mock_provider_factory.cpp.
    # The test only exercises the mock factory as a sanity check that the
    # symbol resolves — it never invokes the mock provider over the wire.
    add_executable(arnday_provider_config_test tests/provider_config_test.cpp)
    target_link_libraries(arnday_provider_config_test
        PRIVATE arnday_core arnday::engine arnday::dev)
    add_test(NAME arnday_provider_config COMMAND arnday_provider_config_test)

    # --- M1 engine regression tests (B1-B5, B7; no Qt, no network) ----------
    add_executable(arnday_engine_m1_regression_test tests/engine_m1_regression_test.cpp)
    target_link_libraries(arnday_engine_m1_regression_test
        PRIVATE arnday_core arnday::engine arnday::dev)
    add_test(NAME arnday_engine_m1_regression COMMAND arnday_engine_m1_regression_test)

    # --- M2 ShellBridge v1 tests (no WebView2, no Qt) ------------------------
    add_executable(arnday_shell_protocol_test tests/shell_protocol_test.cpp)
    target_link_libraries(arnday_shell_protocol_test PRIVATE arnday::shellbridge)
    add_test(NAME arnday_shell_protocol COMMAND arnday_shell_protocol_test)

    add_executable(arnday_shell_bridge_test tests/shell_bridge_test.cpp)
    target_link_libraries(arnday_shell_bridge_test PRIVATE arnday::shellbridge arnday::dev)
    add_test(NAME arnday_shell_bridge COMMAND arnday_shell_bridge_test)

    # --- M3 display transcript (conversation.snapshot source) ------------------
    add_executable(arnday_shell_transcript_test tests/shell_transcript_test.cpp)
    target_link_libraries(arnday_shell_transcript_test PRIVATE arnday::shellbridge arnday::dev)
    add_test(NAME arnday_shell_transcript COMMAND arnday_shell_transcript_test)

    # --- M2 shell end-to-end (real window + WebView2 + frontend bundle) ------
    # Needs a desktop session and the WebView2 Runtime; only the model is
    # scripted. Built with -DARNDAY_BUILD_SHELL=ON.
    if (TARGET arnday_shell_win)
        add_executable(arnday_shell_e2e_test tests/shell_e2e_main.cpp)
        # Own output folder: its frontend copy also contains the self-test page,
        # which must never end up next to the real arnday_shell.exe.
        set_target_properties(arnday_shell_e2e_test PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/shell_e2e")
        arnday_apply_common_settings(arnday_shell_e2e_test)
        target_link_libraries(arnday_shell_e2e_test PRIVATE arnday_shell_win arnday::dev)
        arnday_deploy_openssl_dlls(arnday_shell_e2e_test)
        set(_selftest_dir "${ARNDAY_SHELL_FRONTEND_DIST}/../dist-selftest")
        if (EXISTS "${ARNDAY_SHELL_FRONTEND_DIST}/index.html" AND EXISTS "${_selftest_dir}/selftest.html")
            arnday_deploy_shell_frontend(arnday_shell_e2e_test)
            # The self-test page is added only to the test's copy of the frontend.
            add_custom_command(TARGET arnday_shell_e2e_test POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_directory "${_selftest_dir}"
                        "$<TARGET_FILE_DIR:arnday_shell_e2e_test>/frontend"
                VERBATIM)
            add_test(NAME arnday_shell_e2e COMMAND arnday_shell_e2e_test)
            set_tests_properties(arnday_shell_e2e PROPERTIES TIMEOUT 180)
        endif()
    endif()

    # --- M6 Linux shell tests (WebKitGTK) --------------------------------------
    # Display tests run under xvfb-run when it is installed (headless CI);
    # without a display they exit 77 and ctest reports them as skipped.
    if (TARGET arnday_shell_gtk)
        find_program(ARNDAY_XVFB_RUN xvfb-run)
        set(_arnday_display_wrapper "")
        if (ARNDAY_XVFB_RUN)
            set(_arnday_display_wrapper "${ARNDAY_XVFB_RUN}" -a -s "-screen 0 1280x1024x24")
        endif()

        add_executable(arnday_webkitgtk_shell_test tests/webkitgtk_shell_test.cpp)
        arnday_apply_common_settings(arnday_webkitgtk_shell_test)
        target_link_libraries(arnday_webkitgtk_shell_test PRIVATE arnday_shell_gtk nlohmann_json::nlohmann_json)
        add_test(NAME arnday_webkitgtk_shell
                 COMMAND ${_arnday_display_wrapper} $<TARGET_FILE:arnday_webkitgtk_shell_test> "${ARNDAY_SHELL_FRONTEND_DIST}")
        set_tests_properties(arnday_webkitgtk_shell PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
    endif()

    # Linux counterpart of the shell e2e (same self-test page, same checks).
    if (TARGET arnday_shell_linux)
        add_executable(arnday_shell_e2e_test tests/shell_e2e_linux.cpp)
        set_target_properties(arnday_shell_e2e_test PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/shell_e2e")
        arnday_apply_common_settings(arnday_shell_e2e_test)
        target_link_libraries(arnday_shell_e2e_test PRIVATE arnday_shell_linux arnday::dev)
        set(_selftest_dir "${ARNDAY_SHELL_FRONTEND_DIST}/../dist-selftest")
        if (EXISTS "${ARNDAY_SHELL_FRONTEND_DIST}/index.html" AND EXISTS "${_selftest_dir}/selftest.html")
            arnday_deploy_shell_frontend(arnday_shell_e2e_test)
            add_custom_command(TARGET arnday_shell_e2e_test POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_directory "${_selftest_dir}"
                        "$<TARGET_FILE_DIR:arnday_shell_e2e_test>/frontend"
                VERBATIM)
            add_test(NAME arnday_shell_e2e
                     COMMAND ${_arnday_display_wrapper} $<TARGET_FILE:arnday_shell_e2e_test>)
            set_tests_properties(arnday_shell_e2e PROPERTIES TIMEOUT 240 SKIP_RETURN_CODE 77)
        endif()
    endif()

    # Deploy OpenSSL runtime DLLs to every test executable so ctest can
    # launch them without the OpenSSL bin/ directory on PATH.
    foreach(test_target
            arnday_settings_test
            arnday_secret_store_test
            arnday_version_test
            arnday_event_bus_test
            arnday_engine_lifecycle_test
            arnday_engine_cancellation_test
            arnday_engine_confirmation_test
            arnday_secret_boundary_test
            arnday_message_model_test
            arnday_engine_bridge_provider_test
            arnday_qml_navigation_test
            arnday_provider_config_test
            arnday_engine_m1_regression_test
            arnday_engine_bridge_m1_test
            arnday_shell_protocol_test
            arnday_shell_bridge_test
            arnday_shell_transcript_test)
        # The Qt test targets do not exist when ARNDAY_BUILD_QT_GUI=OFF.
        if (TARGET ${test_target})
            arnday_deploy_openssl_dlls(${test_target})
        endif()
    endforeach()
endif()
