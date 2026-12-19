# Copyright (c) 2026 Philipp Orlov
# SPDX-License-Identifier: Apache-2.0

# WebBrowser.app: a small browser on libwebkit (macOS).

add_executable(webbrowser MACOSX_BUNDLE main.mm BrowserWindow.mm AddressField.mm TabBar.mm Data.mm)
target_link_libraries(webbrowser PRIVATE webkit::webkit "-framework Cocoa" "-framework QuartzCore")
target_compile_options(webbrowser PRIVATE -fobjc-arc ${WEBKIT_WARNINGS})
set_target_properties(webbrowser PROPERTIES
    OUTPUT_NAME "WebBrowser"
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist.in"
    MACOSX_BUNDLE_BUNDLE_NAME "WebBrowser"
    MACOSX_BUNDLE_GUI_IDENTIFIER "net.gotcf.webbrowser"
    MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
    MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}")

# The tests of the logic of the browser (what the address field makes of typed text, the name of a download).
if(WEBKIT_BUILD_TESTS AND BUILD_TESTING)
    add_executable(webbrowser_test_input tests/test_input.mm Data.mm)
    target_link_libraries(webbrowser_test_input PRIVATE webkit::webkit "-framework Cocoa")
    target_include_directories(webbrowser_test_input PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/tests)
    target_compile_options(webbrowser_test_input PRIVATE -fobjc-arc ${WEBKIT_WARNINGS})
    add_test(NAME webbrowser_input COMMAND webbrowser_test_input)
endif()
