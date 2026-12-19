# Copyright (c) 2026 Philipp Orlov
# SPDX-License-Identifier: Apache-2.0

# The example: one window with one web view (macOS and Windows).

if(APPLE)
    add_executable(webkit_window main.mm)
    target_link_libraries(webkit_window PRIVATE webkit::webkit "-framework Cocoa")
    target_compile_options(webkit_window PRIVATE -fobjc-arc ${WEBKIT_WARNINGS})
elseif(WIN32)
    enable_language(RC)
    # The version: the project's major.minor, then the year and the day of the build (0.1.26.1218).
    string(TIMESTAMP WEBKIT_WINDOW_YEAR "%y")
    string(TIMESTAMP WEBKIT_WINDOW_DAY "%m%d")
    math(EXPR WEBKIT_WINDOW_DAY "${WEBKIT_WINDOW_DAY}")  # (no leading zero: 0105 is 105)
    set(WEBKIT_WINDOW_VERSION "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}.${WEBKIT_WINDOW_YEAR}.${WEBKIT_WINDOW_DAY}")
    string(REPLACE "." "," WEBKIT_WINDOW_VERSION_COMMAS "${WEBKIT_WINDOW_VERSION}")
    set(WEBKIT_WINDOW_MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/window.manifest")
    configure_file(window.rc.in window.rc @ONLY)
    add_executable(webkit_window WIN32 main_windows.cpp ${CMAKE_CURRENT_BINARY_DIR}/window.rc)
    target_link_libraries(webkit_window PRIVATE webkit::webkit shell32)
    target_compile_options(webkit_window PRIVATE ${WEBKIT_WARNINGS})
    # (The manifest is in the resources.)
    target_link_options(webkit_window PRIVATE /MANIFEST:NO)
endif()
