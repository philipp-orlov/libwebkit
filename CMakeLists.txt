# Copyright (c) 2026 Philipp Orlov
# SPDX-License-Identifier: Apache-2.0

# libwebkit: a web engine with the interface of Apple's WebKit (WKWebView and its delegates), in C++17.
#   webkit             the library: HTML, CSS, layout, paint, the DOM for JavaScript (libscript), the loader (libhttp)
#   webkit_window      the example: one window with one web view, for macOS and Windows (examples/window)
# System code is behind src/platform/<system>. macOS and Windows are done; Linux uses the headless platform until its
# folder is filled in (see docs/porting.md).
cmake_minimum_required(VERSION 3.16...3.28)
project(libwebkit VERSION 0.1 LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    include(CTest)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(WEBKIT_BUILD_TESTS "Build the tests" ON)
option(WEBKIT_BUILD_EXAMPLES "Build the example" ON)
option(WEBKIT_WITH_TLS "https: TLS through libhttp (OpenSSL; SChannel on Windows)" ON)
# The features that a project turns on when it needs them (each one is a WEBKIT_WITH_ definition of the library).
option(WEBKIT_WITH_CLIPBOARD "navigator.clipboard and execCommand(copy) write to the clipboard of the system" OFF)
option(WEBKIT_WITH_SELECTION "The user selects and copies the text of a page; Range and Selection are complete" OFF)
option(WEBKIT_WITH_EDITING "Rich text: contenteditable and execCommand (turns WEBKIT_WITH_SELECTION on)" OFF)
option(WEBKIT_WITH_MEDIA_SOURCE "Media Source Extensions (streams such as those of hls.js), and media from blob: URLs (Windows only)" OFF)
option(WEBKIT_WITH_EVENT_STREAMS "EventSource, and fetch() bodies of text/event-stream and NDJSON that arrive piece by piece" OFF)
option(WEBKIT_WITH_CLIP_PATH "CSS clip-path on HTML elements: the shapes, path() and the <clipPath> elements of the page" OFF)
option(WEBKIT_WITH_FILTERS "CSS filter and backdrop-filter on HTML elements (backdrop-filter: Windows only)" OFF)
option(WEBKIT_WITH_TRANSFORMS_3D "CSS transforms in space: perspective, preserve-3d, rotateX (Windows; macOS shows a perspective without its slant)" OFF)
option(WEBKIT_WITH_HTTP_AUTH "The login of HTTP servers: Basic and Digest (WebViewConfiguration::authenticate)" OFF)
option(WEBKIT_WITH_WEB_AUDIO "Web Audio: AudioContext and its nodes (Windows only)" OFF)
option(WEBKIT_WITH_SERVICE_WORKERS "Service workers and the Cache API" OFF)
option(WEBKIT_WITH_SHARED_WORKERS "SharedWorker, for the pages and the frames of one view" OFF)
option(WEBKIT_WITH_GEOLOCATION "navigator.geolocation (Windows only)" OFF)
option(WEBKIT_WITH_NOTIFICATIONS "The Notification interface; the program shows the notifications (WebViewConfiguration::notifications)" OFF)
option(WEBKIT_WITH_MEDIA_CAPTURE "Camera and microphone: getUserMedia and MediaStream (Windows only; turns WEBKIT_WITH_WEB_AUDIO on)" OFF)
option(WEBKIT_WITH_WEBRTC "Calls and data between browsers: RTCPeerConnection (Windows only; turns WEBKIT_WITH_MEDIA_CAPTURE on)" OFF)
option(WEBKIT_WITH_WEBGL "WebGL 1 and 2 (Windows only: Direct3D 11)" OFF)
if(WEBKIT_WITH_WEBRTC)
    set(WEBKIT_WITH_MEDIA_CAPTURE ON)
endif()
if(WEBKIT_WITH_MEDIA_CAPTURE)
    set(WEBKIT_WITH_WEB_AUDIO ON)
endif()
if(WEBKIT_WITH_EDITING)
    set(WEBKIT_WITH_SELECTION ON)
endif()
# (Not an option: something that asks the user is on.)
set(WEBKIT_WITH_PERMISSIONS OFF)
if(WEBKIT_WITH_MEDIA_CAPTURE OR WEBKIT_WITH_GEOLOCATION OR WEBKIT_WITH_NOTIFICATIONS)
    set(WEBKIT_WITH_PERMISSIONS ON)
endif()
option(WEBKIT_SANITIZE "Build the engine, the tests and the libraries with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(WEBKIT_BUILD_FUZZ "Build the libFuzzer targets in fuzz/ (with the sanitizers; needs a clang with libFuzzer)" OFF)
if(WEBKIT_BUILD_FUZZ)
    set(WEBKIT_SANITIZE ON)
endif()

# The libraries are the git submodules in deps/ by default.
set(WEBKIT_LIBS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/deps" CACHE PATH "The folder that holds libcore, libhttp, libscript and libwasm")
foreach(lib libcore libhttp libscript libwasm)
    if(NOT EXISTS "${WEBKIT_LIBS_DIR}/${lib}/CMakeLists.txt")
        message(FATAL_ERROR "${WEBKIT_LIBS_DIR}/${lib} is empty. Run: git submodule update --init")
    endif()
endforeach()

set(CORE_BUILD_TESTS OFF CACHE BOOL "")
set(HTTP_BUILD_EXAMPLES OFF CACHE BOOL "")
set(HTTP_BUILD_TESTS OFF CACHE BOOL "")
set(HTTP_LIBCORE_DIR "${WEBKIT_LIBS_DIR}/libcore" CACHE PATH "")
set(SCRIPT_LIBCORE_DIR "${WEBKIT_LIBS_DIR}/libcore" CACHE PATH "")
set(SCRIPT_BUILD_TESTS OFF CACHE BOOL "")
set(SCRIPT_BUILD_EXAMPLES OFF CACHE BOOL "")
set(SCRIPT_BUILD_TOOLS OFF CACHE BOOL "")
set(WASM_LIBCORE_DIR "${WEBKIT_LIBS_DIR}/libcore" CACHE PATH "")
set(WASM_BUILD_TESTS OFF CACHE BOOL "")
set(WASM_BUILD_TOOLS OFF CACHE BOOL "")
# Pages run JavaScript only: the other front ends of libscript stay out of the binary.
foreach(lang CSHARP TYPESCRIPT PYTHON C CPP LUA)
    set(SCRIPT_LANG_${lang} OFF CACHE BOOL "")
endforeach()
if(WEBKIT_WITH_TLS)
    set(HTTP_WITH_SSL ON CACHE BOOL "" FORCE)
    if(WIN32)
        set(HTTP_TLS_SCHANNEL ON CACHE BOOL "" FORCE)
    elseif(APPLE AND NOT OPENSSL_ROOT_DIR AND EXISTS /opt/homebrew/opt/openssl@3)
        set(OPENSSL_ROOT_DIR /opt/homebrew/opt/openssl@3 CACHE PATH "")
        set(OPENSSL_USE_STATIC_LIBS ON CACHE BOOL "")
    endif()
endif()
if(WEBKIT_SANITIZE)
    # (Before the libraries: each target from here on gets the flags.)
    add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)  # (a report stops the test)
    add_link_options(-fsanitize=address,undefined)
endif()
if(WEBKIT_BUILD_FUZZ)
    add_compile_options(-fsanitize=fuzzer-no-link)  # (the coverage that guides the fuzzer, in all the code)
endif()
add_subdirectory("${WEBKIT_LIBS_DIR}/libscript" libscript EXCLUDE_FROM_ALL)
add_subdirectory("${WEBKIT_LIBS_DIR}/libhttp" libhttp EXCLUDE_FROM_ALL)
# WebAssembly: libwasm and its JavaScript API (wasm::js), which it makes since libscript is there.
add_subdirectory("${WEBKIT_LIBS_DIR}/libwasm" libwasm EXCLUDE_FROM_ALL)

if(MSVC)
    set(WEBKIT_WARNINGS /W4 /D_CRT_SECURE_NO_WARNINGS /D_USE_MATH_DEFINES)
else()
    set(WEBKIT_WARNINGS -Wall -Wextra -Wno-unused-parameter)
endif()

# The user-agent style sheet and the script prelude go into the library as C++ strings.
function(webkit_embed input output symbol)
    add_custom_command(OUTPUT ${output}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${input} -DOUTPUT=${output} -DSYMBOL=${symbol} -P ${PROJECT_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS ${input} ${PROJECT_SOURCE_DIR}/cmake/embed.cmake)
endfunction()
webkit_embed(${PROJECT_SOURCE_DIR}/src/css/html.css ${PROJECT_BINARY_DIR}/generated/ua_css.cpp kUserAgentStyleSheet)
webkit_embed(${PROJECT_SOURCE_DIR}/src/js/prelude.js ${PROJECT_BINARY_DIR}/generated/prelude_js.cpp kScriptPrelude)

set(WEBKIT_SOURCES
    src/base/atom.cpp
    src/base/string.cpp
    src/base/url.cpp
    src/dom/node.cpp
    src/dom/document.cpp
    src/dom/event.cpp
    src/dom/flat_tree.cpp
    src/dom/selector_query.cpp
    src/html/entities.cpp
    src/html/tokenizer.cpp
    src/html/parser.cpp
    src/html/serializer.cpp
    src/css/tokenizer.cpp
    src/css/parser.cpp
    src/css/values.cpp
    src/css/selector.cpp
    src/css/properties.cpp
    src/style/resolver.cpp
    src/layout/builder.cpp
    src/layout/block.cpp
    src/layout/inline.cpp
    src/layout/flex.cpp
    src/layout/grid.cpp
    src/layout/table.cpp
    src/layout/layout.cpp
    src/paint/filter.cpp
    src/paint/painter.cpp
    src/svg/svg.cpp
    src/net/loader.cpp
    src/net/cookies.cpp
    src/net/hsts.cpp
    src/net/public_suffix.cpp
    src/net/public_suffixes.cpp
    src/net/blocklist.cpp
    src/page/fingerprint.cpp
    src/net/tracker_hosts.cpp
    src/js/bindings.cpp
    src/js/bindings_canvas.cpp
    src/js/bindings_crypto.cpp
    src/js/bindings_node.cpp
    src/js/bindings_window.cpp
    src/js/bindings_worker.cpp
    src/page/csp.cpp
    src/page/page.cpp
    src/page/download.cpp
    src/page/accessibility.cpp
    src/page/input.cpp
    src/page/animations.cpp
    src/page/media.cpp
    src/page/fullscreen.cpp
    src/webview.cpp
    src/platform/headless.cpp
    src/platform/webm.cpp
    ${PROJECT_BINARY_DIR}/generated/ua_css.cpp
    ${PROJECT_BINARY_DIR}/generated/prelude_js.cpp
)
if(WEBKIT_WITH_SELECTION)
    webkit_embed(${PROJECT_SOURCE_DIR}/src/js/selection.js ${PROJECT_BINARY_DIR}/generated/selection_js.cpp kSelectionScript)
    list(APPEND WEBKIT_SOURCES src/page/selection.cpp src/js/bindings_selection.cpp ${PROJECT_BINARY_DIR}/generated/selection_js.cpp)
endif()
if(WEBKIT_WITH_EDITING)
    webkit_embed(${PROJECT_SOURCE_DIR}/src/js/editing.js ${PROJECT_BINARY_DIR}/generated/editing_js.cpp kEditingScript)
    list(APPEND WEBKIT_SOURCES src/page/editing.cpp ${PROJECT_BINARY_DIR}/generated/editing_js.cpp)
endif()
if(WEBKIT_WITH_EVENT_STREAMS)
    webkit_embed(${PROJECT_SOURCE_DIR}/src/js/event_source.js ${PROJECT_BINARY_DIR}/generated/event_source_js.cpp kEventSourceScript)
    list(APPEND WEBKIT_SOURCES ${PROJECT_BINARY_DIR}/generated/event_source_js.cpp)
endif()
if(WEBKIT_WITH_MEDIA_SOURCE)
    webkit_embed(${PROJECT_SOURCE_DIR}/src/js/media_source.js ${PROJECT_BINARY_DIR}/generated/media_source_js.cpp kMediaSourceScript)
    list(APPEND WEBKIT_SOURCES src/js/bindings_media_source.cpp ${PROJECT_BINARY_DIR}/generated/media_source_js.cpp)
endif()
if(WEBKIT_WITH_WEB_AUDIO)
    webkit_embed(${PROJECT_SOURCE_DIR}/src/js/web_audio.js ${PROJECT_BINARY_DIR}/generated/web_audio_js.cpp kWebAudioScript)
    list(APPEND WEBKIT_SOURCES src/audio/graph.cpp src/js/bindings_web_audio.cpp ${PROJECT_BINARY_DIR}/generated/web_audio_js.cpp)
    if(WIN32)
        list(APPEND WEBKIT_SOURCES src/platform/windows/audio_windows.cpp)
    endif()
endif()
if(WEBKIT_WITH_MEDIA_CAPTURE)
    webkit_embed(${PROJECT_SOURCE_DIR}/src/js/media_stream.js ${PROJECT_BINARY_DIR}/generated/media_stream_js.cpp kMediaStreamScript)
    list(APPEND WEBKIT_SOURCES src/media/stream.cpp src/media/capture.cpp src/js/bindings_media_stream.cpp ${PROJECT_BINARY_DIR}/generated/media_stream_js.cpp)
    if(WIN32)
        list(APPEND WEBKIT_SOURCES src/platform/windows/capture_windows.cpp)
    endif()
endif()
if(WEBKIT_WITH_WEBRTC)
    webkit_embed(${PROJECT_SOURCE_DIR}/src/js/webrtc.js ${PROJECT_BINARY_DIR}/generated/webrtc_js.cpp kWebRtcScript)
    list(APPEND WEBKIT_SOURCES src/rtc/keys.cpp src/rtc/dtls.cpp src/rtc/srtp.cpp src/rtc/ice.cpp src/rtc/sctp.cpp src/rtc/rtp.cpp src/rtc/peer.cpp
        src/rtc/udp_network.cpp src/js/bindings_webrtc.cpp ${PROJECT_BINARY_DIR}/generated/webrtc_js.cpp)
    if(WIN32)
        list(APPEND WEBKIT_SOURCES src/rtc/keys_windows.cpp src/platform/windows/codec_windows.cpp)
    endif()
endif()
if(WEBKIT_WITH_GEOLOCATION OR WEBKIT_WITH_NOTIFICATIONS)
    list(APPEND WEBKIT_SOURCES src/js/bindings_services.cpp)
endif()
if(WEBKIT_WITH_GEOLOCATION)
    webkit_embed(${PROJECT_SOURCE_DIR}/src/js/geolocation.js ${PROJECT_BINARY_DIR}/generated/geolocation_js.cpp kGeolocationScript)
    list(APPEND WEBKIT_SOURCES src/page/location.cpp ${PROJECT_BINARY_DIR}/generated/geolocation_js.cpp)
    if(WIN32)
        list(APPEND WEBKIT_SOURCES src/platform/windows/location_windows.cpp)
    endif()
endif()
if(WEBKIT_WITH_NOTIFICATIONS)
    webkit_embed(${PROJECT_SOURCE_DIR}/src/js/notifications.js ${PROJECT_BINARY_DIR}/generated/notifications_js.cpp kNotificationsScript)
    list(APPEND WEBKIT_SOURCES ${PROJECT_BINARY_DIR}/generated/notifications_js.cpp)
endif()
if(WEBKIT_WITH_SHARED_WORKERS)
    webkit_embed(${PROJECT_SOURCE_DIR}/src/js/shared_worker.js ${PROJECT_BINARY_DIR}/generated/shared_worker_js.cpp kSharedWorkerScript)
    list(APPEND WEBKIT_SOURCES ${PROJECT_BINARY_DIR}/generated/shared_worker_js.cpp)
endif()
if(WEBKIT_WITH_SERVICE_WORKERS)
    webkit_embed(${PROJECT_SOURCE_DIR}/src/js/service_worker.js ${PROJECT_BINARY_DIR}/generated/service_worker_js.cpp kServiceWorkerScript)
    list(APPEND WEBKIT_SOURCES src/page/service_worker.cpp src/js/bindings_service_worker.cpp ${PROJECT_BINARY_DIR}/generated/service_worker_js.cpp)
endif()
if(WEBKIT_WITH_FILTERS)
    list(APPEND WEBKIT_SOURCES src/style/filter_style.cpp)
endif()
if(WEBKIT_WITH_WEBGL)
    list(APPEND WEBKIT_SOURCES src/webgl/shader.cpp src/webgl/formats.cpp src/js/bindings_webgl.cpp)
    if(WIN32)
        list(APPEND WEBKIT_SOURCES src/platform/windows/webgl_windows.cpp)
    endif()
endif()
if(WEBKIT_WITH_HTTP_AUTH)
    list(APPEND WEBKIT_SOURCES src/net/http_auth.cpp)
endif()
if(APPLE)
    enable_language(OBJCXX)
    list(APPEND WEBKIT_SOURCES
        src/platform/mac/platform_mac.mm
        src/platform/mac/media_mac.mm
        src/platform/mac/view_mac.mm)
elseif(WIN32)
    list(APPEND WEBKIT_SOURCES
        src/platform/windows/platform_windows.cpp
        src/platform/windows/draw_windows.cpp
        src/platform/windows/canvas_windows.cpp
        src/platform/windows/view_windows.cpp
        src/platform/windows/media_windows.cpp
        src/platform/windows/pdf_windows.cpp
        src/platform/windows/accessibility_windows.cpp)
else()
    list(APPEND WEBKIT_SOURCES src/platform/linux/platform_linux.cpp)
endif()

add_library(webkit STATIC ${WEBKIT_SOURCES})
add_library(webkit::webkit ALIAS webkit)
target_include_directories(webkit PUBLIC include PRIVATE src)
target_link_libraries(webkit PUBLIC http script::script core::mem core::base PRIVATE core::net core::sched core::hash core::crypt wasm::js)
if(TARGET core::zip)
    target_link_libraries(webkit PRIVATE core::zip)
    target_compile_definitions(webkit PRIVATE WEBKIT_WITH_ZIP=1)
endif()
foreach(feature CLIPBOARD SELECTION EDITING FILTERS TRANSFORMS_3D HTTP_AUTH MEDIA_SOURCE EVENT_STREAMS WEBGL WEB_AUDIO SERVICE_WORKERS SHARED_WORKERS CLIP_PATH PERMISSIONS GEOLOCATION NOTIFICATIONS MEDIA_CAPTURE WEBRTC)
    if(WEBKIT_WITH_${feature})
        target_compile_definitions(webkit PUBLIC WEBKIT_WITH_${feature}=1)
    endif()
endforeach()
target_compile_options(webkit PRIVATE ${WEBKIT_WARNINGS})
if(APPLE)
    target_compile_options(webkit PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
    target_link_libraries(webkit PUBLIC "-framework Cocoa" "-framework CoreText" "-framework CoreGraphics"
        "-framework ImageIO" "-framework QuartzCore" "-framework IOSurface" "-framework AVFoundation" "-framework CoreMedia"
        "-framework CoreVideo" "-framework VideoToolbox" "-framework UniformTypeIdentifiers")
elseif(WIN32)
    find_package(ZLIB REQUIRED)
    target_link_libraries(webkit PRIVATE ZLIB::ZLIB)
    target_link_libraries(webkit PUBLIC d2d1 d3d11 dxgi dxguid dwrite windowscodecs ole32 oleaut32 shell32 user32 comctl32 imm32 mfuuid
        uiautomationcore shlwapi)
    if(WEBKIT_WITH_WEBRTC)
        target_link_libraries(webkit PRIVATE bcrypt ws2_32)
    endif()
    if(WEBKIT_WITH_GEOLOCATION)
        target_link_libraries(webkit PRIVATE runtimeobject)
    endif()
endif()

if(WEBKIT_BUILD_TESTS AND BUILD_TESTING)
    add_subdirectory(tests)
endif()
if(WEBKIT_BUILD_FUZZ)
    add_subdirectory(fuzz)
endif()
if(WEBKIT_BUILD_EXAMPLES AND (APPLE OR WIN32))
    add_subdirectory(examples/window)
endif()
