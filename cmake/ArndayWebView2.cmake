# ArndayWebView2.cmake — explicit Microsoft WebView2 SDK dependency (M2).
#
# The shell needs only the SDK's headers and its *static* loader library
# (no WebView2Loader.dll is shipped). Two ways to provide it:
#
#   1. Point ARNDAY_WEBVIEW2_SDK_DIR at an extracted Microsoft.Web.WebView2
#      NuGet package (the folder that contains build/native/include/WebView2.h).
#   2. -DARNDAY_FETCH_WEBVIEW2_SDK=ON downloads exactly the pinned package
#      below from nuget.org and verifies its SHA-256 (about 10 MB, once per
#      build tree). Nothing is downloaded unless this option is set.
#
# The WebView2 *Runtime* is not part of the build: it is a system component
# (Windows 11, current Windows 10). The shell reports a clear error when it is
# missing and never downloads or installs it.
#
# Result: an INTERFACE target arnday::webview2.

set(ARNDAY_WEBVIEW2_SDK_VERSION "1.0.4258.31")
set(ARNDAY_WEBVIEW2_SDK_SHA256 "56F7F4B8BF9AEE4B8EFEFBBDD4F67D5F74EBD1B100ED0806DA71BF76AF481AA9")

set(ARNDAY_WEBVIEW2_SDK_DIR "" CACHE PATH
    "Extracted Microsoft.Web.WebView2 NuGet package (contains build/native/include/WebView2.h)")
option(ARNDAY_FETCH_WEBVIEW2_SDK
    "Download the pinned WebView2 SDK ${ARNDAY_WEBVIEW2_SDK_VERSION} from nuget.org (SHA-256 verified)" OFF)

function(arnday_find_webview2_sdk)
    set(_sdk "${ARNDAY_WEBVIEW2_SDK_DIR}")
    if (_sdk STREQUAL "" AND ARNDAY_FETCH_WEBVIEW2_SDK)
        include(FetchContent)
        FetchContent_Declare(arnday_webview2_sdk
            URL "https://api.nuget.org/v3-flatcontainer/microsoft.web.webview2/${ARNDAY_WEBVIEW2_SDK_VERSION}/microsoft.web.webview2.${ARNDAY_WEBVIEW2_SDK_VERSION}.nupkg"
            URL_HASH "SHA256=${ARNDAY_WEBVIEW2_SDK_SHA256}"
            DOWNLOAD_NAME "microsoft.web.webview2.${ARNDAY_WEBVIEW2_SDK_VERSION}.zip"
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
        FetchContent_GetProperties(arnday_webview2_sdk)
        if (NOT arnday_webview2_sdk_POPULATED)
            FetchContent_Populate(arnday_webview2_sdk)
        endif()
        set(_sdk "${arnday_webview2_sdk_SOURCE_DIR}")
    endif()
    if (_sdk STREQUAL "" OR NOT EXISTS "${_sdk}/build/native/include/WebView2.h")
        message(FATAL_ERROR
            "ARNday shell: the WebView2 SDK was not found.\n"
            "Either set -DARNDAY_WEBVIEW2_SDK_DIR=<extracted Microsoft.Web.WebView2 package> "
            "or configure with -DARNDAY_FETCH_WEBVIEW2_SDK=ON to download the pinned "
            "${ARNDAY_WEBVIEW2_SDK_VERSION} package (SHA-256 verified). See docs/shell.md.")
    endif()

    if (CMAKE_SIZEOF_VOID_P EQUAL 8)
        if (CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|arm64" OR CMAKE_GENERATOR_PLATFORM STREQUAL "ARM64")
            set(_arch arm64)
        else()
            set(_arch x64)
        endif()
    else()
        set(_arch x86)
    endif()
    set(_loader "${_sdk}/build/native/${_arch}/WebView2LoaderStatic.lib")
    if (NOT EXISTS "${_loader}")
        message(FATAL_ERROR "ARNday shell: ${_loader} not found in the WebView2 SDK.")
    endif()

    add_library(arnday_webview2 INTERFACE)
    target_include_directories(arnday_webview2 SYSTEM INTERFACE "${_sdk}/build/native/include")
    # The static loader needs these system libraries.
    target_link_libraries(arnday_webview2 INTERFACE "${_loader}" version advapi32 ole32 shell32 shlwapi user32)
    add_library(arnday::webview2 ALIAS arnday_webview2)
    message(STATUS "ARNday shell: WebView2 SDK at ${_sdk} (${_arch})")
endfunction()
