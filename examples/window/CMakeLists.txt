# Copyright (c) 2026 Philipp Orlov
# SPDX-License-Identifier: Apache-2.0

# The example: one window with one web view (macOS).

add_executable(webkit_window main.mm)
target_link_libraries(webkit_window PRIVATE webkit::webkit "-framework Cocoa")
target_compile_options(webkit_window PRIVATE -fobjc-arc ${WEBKIT_WARNINGS})
