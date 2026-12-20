# Copyright (c) 2026 Philipp Orlov
# SPDX-License-Identifier: Apache-2.0

# libFuzzer targets. They need a clang with libFuzzer (on macOS the Homebrew llvm: Xcode's clang has none):
#   cmake -S . -B ../build/webkit-fuzz -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DWEBKIT_BUILD_FUZZ=ON \
#         -DCMAKE_C_COMPILER=/opt/homebrew/opt/llvm/bin/clang -DCMAKE_CXX_COMPILER=/opt/homebrew/opt/llvm/bin/clang++
#   ../build/webkit-fuzz/fuzz/fuzz_html -dict=fuzz/html.dict -max_total_time=3600 <new corpus folder> fuzz/corpus/html

foreach(target html css url cookies text svg_path page webm)
    add_executable(fuzz_${target} fuzz_${target}.cpp)
    target_link_libraries(fuzz_${target} PRIVATE webkit::webkit)
    target_include_directories(fuzz_${target} PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_link_options(fuzz_${target} PRIVATE -fsanitize=fuzzer)
    # The inputs that made a report once (-runs=0: run them, no fuzzing).
    if(BUILD_TESTING AND EXISTS ${PROJECT_SOURCE_DIR}/tests/data/regress/${target})
        add_test(NAME fuzz_${target}_regress COMMAND fuzz_${target} -runs=0 ${PROJECT_SOURCE_DIR}/tests/data/regress/${target})
    endif()
endforeach()
