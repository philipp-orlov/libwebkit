# Copyright (c) 2026 Philipp Orlov
# SPDX-License-Identifier: Apache-2.0

function(webkit_test name)
    add_executable(webkit_test_${name} test_${name}.cpp)
    target_link_libraries(webkit_test_${name} PRIVATE webkit::webkit)
    target_include_directories(webkit_test_${name} PRIVATE ${PROJECT_SOURCE_DIR}/src)
    add_test(NAME webkit_${name} COMMAND webkit_test_${name})
endfunction()

webkit_test(url)
webkit_test(html)
webkit_test(style)
webkit_test(layout)
webkit_test(net)
webkit_test(js)
webkit_test(webview)
if(APPLE)
    webkit_test(mac)
endif()
if(TARGET core::zip)
    target_link_libraries(webkit_test_net PRIVATE core::zip)
    target_compile_definitions(webkit_test_net PRIVATE WEBKIT_WITH_ZIP=1)
endif()
