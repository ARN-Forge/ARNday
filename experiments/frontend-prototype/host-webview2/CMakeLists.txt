# Standalone test host for the orb prototype. NOT part of the ARNday build:
# the root CMakeLists.txt never references this directory.
#
#   cmake -S host-webview2 -B host-webview2/build -G "Visual Studio 18 2026" -A x64
#   cmake --build host-webview2/build --config Release
#
# Requires the WebView2 SDK headers + static loader in third_party/webview2
# (extracted from the Microsoft.Web.WebView2 NuGet package, see README).
cmake_minimum_required(VERSION 3.20)
project(orb_host_webview2 LANGUAGES CXX)

if (NOT WIN32)
    message(FATAL_ERROR "orb_host_webview2 is Windows-only (WebView2).")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(WEBVIEW2_SDK "${CMAKE_CURRENT_SOURCE_DIR}/third_party/webview2/build/native"
    CACHE PATH "WebView2 SDK native folder")
if (NOT EXISTS "${WEBVIEW2_SDK}/include/WebView2.h")
    message(FATAL_ERROR "WebView2 SDK not found at ${WEBVIEW2_SDK}. See experiments/frontend-prototype/README.md.")
endif()

get_filename_component(ORB_DIST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../dist" ABSOLUTE)
file(TO_NATIVE_PATH "${ORB_DIST_DIR}" ORB_DIST_DIR_NATIVE)
string(REPLACE "\\" "\\\\" ORB_DIST_DIR_ESCAPED "${ORB_DIST_DIR_NATIVE}")

add_executable(orb_host_webview2 WIN32 main.cpp)
target_include_directories(orb_host_webview2 PRIVATE "${WEBVIEW2_SDK}/include")
target_compile_definitions(orb_host_webview2 PRIVATE
    UNICODE _UNICODE NOMINMAX
    ARNDAY_ORB_DIST_DIR=L"${ORB_DIST_DIR_ESCAPED}")
target_compile_options(orb_host_webview2 PRIVATE /W4 /utf-8 /EHsc)
target_link_libraries(orb_host_webview2 PRIVATE
    "${WEBVIEW2_SDK}/x64/WebView2LoaderStatic.lib"
    version advapi32 ole32 shell32 shlwapi user32)
