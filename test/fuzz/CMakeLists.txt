# libFuzzer harnesses (test/fuzz/README.md): clang only, with ASan and
# UBSan, tesserkit_core instrumented for coverage. Off by default
# (-DTESSERKIT_FUZZ=ON).
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "TESSERKIT_FUZZ needs clang (libFuzzer); set CMAKE_CXX_COMPILER=clang++")
endif()

set(TESSERKIT_FUZZ_FLAGS -fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=all
                         -fno-omit-frame-pointer -g)
target_compile_options(tesserkit_core PRIVATE ${TESSERKIT_FUZZ_FLAGS})

foreach(name artnet sacn mapped)
    add_executable(fuzz_${name} fuzz_${name}.cpp)
    target_link_libraries(fuzz_${name} PRIVATE tesserkit_fake)
    set_target_properties(fuzz_${name} PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
    target_compile_options(fuzz_${name} PRIVATE ${TESSERKIT_WARNINGS}
                           -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
    target_link_options(fuzz_${name} PRIVATE -fsanitize=fuzzer,address,undefined)
endforeach()
