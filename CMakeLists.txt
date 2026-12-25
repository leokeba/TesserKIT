# ESP-IDF component when built by idf.py, host library + tests otherwise.
set(TESSERKIT_CORE_SRCS
    src/tesserkit/device.cpp
    src/tesserkit/image.cpp
    src/tesserkit/system.cpp
    src/tesserkit/network.cpp
    src/tesserkit/mdns_wire.cpp
    src/tesserkit/mdns_light.cpp
    src/tesserkit/time_service.cpp
    src/tesserkit/firmware.cpp
    src/tesserkit/firmware_peers.cpp
    src/tesserkit/backup.cpp
    src/tesserkit/files.cpp
    src/tesserkit/stored_backups.cpp
    src/tesserkit/crypto.cpp
    src/tesserkit/auth.cpp
    src/tesserkit/timers.cpp
    src/tesserkit/sequencer.cpp
    src/tesserkit/dmx.cpp
    src/tesserkit/artnet.cpp
    src/tesserkit/sacn.cpp
    src/tesserkit/mqtt.cpp
    src/tesserkit/bluetooth.cpp
    src/tesserkit/nowtp.cpp
    src/tesserkit/log.cpp
    src/tesserkit/battery.cpp
    src/tesserkit/sleep.cpp
    src/tesserkit/udp_api.cpp
    src/tesserkit/tailscale.cpp
    src/tesserkit/peers.cpp
    src/tesserkit/network_clock.cpp
    src/tesserkit/timeline.cpp
    src/tesserkit/pwm.cpp
    src/tesserkit/pulses.cpp
    src/tesserkit/board.cpp
    src/tesserkit/button.cpp
    src/tesserkit/settings_store.cpp
    src/tesserkit/limits.cpp
    src/tesserkit/fingerprint.cpp)

if(ESP_PLATFORM)
    # TesserAPI and TesserUI are hard dependencies. Their component names
    # depend on how they were added: the repository's directory
    # (EXTRA_COMPONENT_DIRS), or "<namespace>__<name>" (component manager).
    # Requirements are resolved before the component list is known, so they
    # are found here and linked below rather than listed in REQUIRES.
    idf_build_get_property(TESSERKIT_BUILD_COMPONENTS BUILD_COMPONENTS)
    set(TESSERKIT_TESSERAPI "")
    set(TESSERKIT_TESSERUI "")
    foreach(c ${TESSERKIT_BUILD_COMPONENTS})
        string(TOLOWER "${c}" c_lower)
        if(c_lower MATCHES "(^|__)tesserapi$")
            set(TESSERKIT_TESSERAPI ${c})
        elseif(c_lower MATCHES "(^|__)tesserui$")
            set(TESSERKIT_TESSERUI ${c})
        endif()
    endforeach()
    if((NOT TESSERKIT_TESSERAPI OR NOT TESSERKIT_TESSERUI) AND NOT CMAKE_BUILD_EARLY_EXPANSION)
        message(FATAL_ERROR "TesserKIT needs TesserAPI (https://github.com/leokeba/TesserAPI) and TesserUI "
                            "(https://github.com/leokeba/TesserUI): add them to EXTRA_COMPONENT_DIRS or as "
                            "component manager dependencies.")
    endif()
    # The temperature sensor, GPIO, SPI, LEDC and GPTimer drivers left "driver" in ESP-IDF 5.3.
    if(IDF_VERSION_MAJOR GREATER 5 OR (IDF_VERSION_MAJOR EQUAL 5 AND IDF_VERSION_MINOR GREATER_EQUAL 3))
        set(TESSERKIT_DRIVER_REQS esp_driver_tsens esp_driver_gpio esp_driver_spi esp_driver_ledc esp_driver_gptimer)
    else()
        set(TESSERKIT_DRIVER_REQS driver)
    endif()
    # One mDNS responder, chosen at build time (DESIGN section 5.2): only the
    # selected file compiles, and only EXPRESSIF needs the mdns component --
    # the light one's socket uses lwIP alone, and TesserAPI's advertise()
    # finds the component through the build's list of components.
    set(TESSERKIT_MDNS_SRC "")
    set(TESSERKIT_MDNS_REQ "")
    if(CONFIG_TESSERKIT_MDNS_EXPRESSIF)
        set(TESSERKIT_MDNS_SRC src/tesserkit/platform/esp/mdns_esp.cpp)
        set(TESSERKIT_MDNS_REQ mdns)
    elseif(CONFIG_TESSERKIT_MDNS_LIGHT)
        set(TESSERKIT_MDNS_SRC src/tesserkit/platform/esp/mdns_light_esp.cpp)
    endif()
    idf_component_register(
        SRCS ${TESSERKIT_CORE_SRCS}
             src/tesserkit/platform/esp/device_esp.cpp
             src/tesserkit/platform/esp/core_esp.cpp
             src/tesserkit/platform/esp/wifi_esp.cpp
             src/tesserkit/platform/esp/eth_esp.cpp
             src/tesserkit/platform/esp/ip_stack_esp.cpp
             ${TESSERKIT_MDNS_SRC}
             src/tesserkit/platform/esp/dns_server.cpp
             src/tesserkit/platform/esp/clock_esp.cpp
             src/tesserkit/platform/esp/ota_esp.cpp
             src/tesserkit/platform/esp/http_client_esp.cpp
             src/tesserkit/platform/esp/coredump_esp.cpp
             src/tesserkit/platform/esp/udp_esp.cpp
             src/tesserkit/platform/esp/udp_groups_esp.cpp
             src/tesserkit/platform/esp/mqtt_esp.cpp
             src/tesserkit/platform/esp/ble_esp.cpp
             src/tesserkit/platform/esp/nowtp_esp.cpp
             src/tesserkit/platform/esp/filesystem_esp.cpp
             src/tesserkit/platform/esp/log_esp.cpp
             src/tesserkit/platform/esp/power_esp.cpp
             src/tesserkit/platform/esp/pins_esp.cpp
             src/tesserkit/platform/esp/adc_esp.cpp
             src/tesserkit/platform/esp/pwm_esp.cpp
             src/tesserkit/platform/esp/pulses_esp.cpp
             src/tesserkit/platform/esp/udp_api_esp.cpp
             src/tesserkit/platform/esp/alarm_esp.cpp
             src/tesserkit/platform/esp/tunnel_esp.cpp
             src/tesserkit/platform/esp/tcp_client_esp.cpp
             src/tesserkit/platform/esp/tailscale_esp.cpp
        INCLUDE_DIRS "src"
        REQUIRES esp_http_server esp_wifi esp_netif nvs_flash
        PRIV_REQUIRES esp_event esp_timer app_update esp_http_client esp-tls vfs mbedtls lwip ${TESSERKIT_MDNS_REQ} mqtt espcoredump joltwallet__littlefs
                      esp_partition spi_flash efuse esp_app_format esp_eth esp_adc bt ${TESSERKIT_DRIVER_REQS})
    if(CONFIG_TESSERKIT_MDNS_NONE)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE TESSERKIT_NO_MDNS=1)
    endif()
    if(CONFIG_TESSERKIT_MDNS_LIGHT)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE TESSERKIT_MDNS_LIGHT=1)
    endif()
    if(NOT CONFIG_TESSERKIT_HOME_ASSISTANT)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE TESSERKIT_NO_HOME_ASSISTANT=1)
    endif()
    # tsesp's engine, for the Tailscale service (DESIGN section 5.28): found
    # among the build's components and linked, as TesserAPI is, since a
    # requirement on a Kconfig option isn't known when requirements resolve.
    if(CONFIG_TESSERKIT_TAILSCALE)
        if(NOT "tsesp" IN_LIST TESSERKIT_BUILD_COMPONENTS)
            message(FATAL_ERROR "CONFIG_TESSERKIT_TAILSCALE needs tsesp (https://github.com/leokeba/tsesp) as a "
                                "component named tsesp: add it to EXTRA_COMPONENT_DIRS.")
        endif()
        idf_component_get_property(TESSERKIT_TSESP_LIB tsesp COMPONENT_LIB)
        target_link_libraries(${COMPONENT_LIB} PRIVATE ${TESSERKIT_TSESP_LIB})
    endif()
    # Public: TesserKIT's headers include TesserAPI's and TesserUI's.
    if(TESSERKIT_TESSERAPI AND TESSERKIT_TESSERUI)
        idf_component_get_property(TESSERKIT_TESSERAPI_LIB ${TESSERKIT_TESSERAPI} COMPONENT_LIB)
        idf_component_get_property(TESSERKIT_TESSERUI_LIB ${TESSERKIT_TESSERUI} COMPONENT_LIB)
        target_link_libraries(${COMPONENT_LIB} PUBLIC ${TESSERKIT_TESSERAPI_LIB} ${TESSERKIT_TESSERUI_LIB})
    endif()
    return()
endif()

cmake_minimum_required(VERSION 3.16)
project(tesserkit CXX)

option(TESSERKIT_BUILD_TESTS "Build host-side tests" ON)
option(TESSERKIT_SANITIZE "Build tests with ASan/UBSan" ON)
set(TESSERAPI_DIR "" CACHE PATH "TesserAPI source tree (default: ../TesserAPI if present, else fetched from GitHub)")
set(NOWTP_DIR "" CACHE PATH "NowTP source tree, for NetworkClock (default: ../NowTP if present, else fetched from GitHub)")

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# TesserAPI, for tesser_core (and ArduinoJson through it). The host build
# needs nothing from TesserUI: WebUi is ESP-only.
# A project that already has TesserAPI (through TesserMotion, say) keeps its own.
if(NOT TARGET tesser_core)
    set(TESSER_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    if(NOT TESSERAPI_DIR AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../TesserAPI/CMakeLists.txt")
        get_filename_component(TESSERAPI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../TesserAPI" ABSOLUTE)
        set(TESSERAPI_DIR "${TESSERAPI_DIR}" CACHE PATH "" FORCE)
    endif()
    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/deps.cmake")
    if(TESSERAPI_DIR)
        message(STATUS "TesserAPI: ${TESSERAPI_DIR}")
        tesserkit_check_sibling(TesserAPI "${TESSERAPI_DIR}")
        add_subdirectory("${TESSERAPI_DIR}" "${CMAKE_BINARY_DIR}/tesserapi")
    else()
        # The commit deps.lock pins, as CI's releases use.
        tesserkit_pinned(TesserAPI TESSERAPI_SHA)
        message(STATUS "TesserAPI: fetching https://github.com/leokeba/TesserAPI.git at ${TESSERAPI_SHA}")
        include(FetchContent)
        FetchContent_Declare(tesserapi
            GIT_REPOSITORY https://github.com/leokeba/TesserAPI.git
            GIT_TAG ${TESSERAPI_SHA})
        FetchContent_MakeAvailable(tesserapi)
    endif()
endif()

set(TESSERKIT_WARNINGS -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror -fno-exceptions -fno-rtti)

# NowTP's portable core (nowtp_core), for NetworkClock's TimeSync.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/deps.cmake")
if(NOT TARGET nowtp_core)
    if(NOT NOWTP_DIR AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../NowTP/CMakeLists.txt")
        get_filename_component(NOWTP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../NowTP" ABSOLUTE)
        set(NOWTP_DIR "${NOWTP_DIR}" CACHE PATH "" FORCE)
    endif()
    set(NOWTP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    if(NOWTP_DIR)
        message(STATUS "NowTP: ${NOWTP_DIR}")
        tesserkit_check_sibling(NowTP "${NOWTP_DIR}")
        add_subdirectory("${NOWTP_DIR}" "${CMAKE_BINARY_DIR}/nowtp")
    else()
        tesserkit_pinned(NowTP NOWTP_SHA)
        message(STATUS "NowTP: fetching https://github.com/leokeba/NowTP.git at ${NOWTP_SHA}")
        include(FetchContent)
        FetchContent_Declare(nowtp
            GIT_REPOSITORY https://github.com/leokeba/NowTP.git
            GIT_TAG ${NOWTP_SHA})
        FetchContent_MakeAvailable(nowtp)
    endif()
endif()

add_library(tesserkit_core ${TESSERKIT_CORE_SRCS})
target_include_directories(tesserkit_core PUBLIC src)
target_link_libraries(tesserkit_core PUBLIC tesser_core nowtp_core)
target_compile_definitions(tesserkit_core PUBLIC TESSERKIT_HAVE_NOWTP=1)
# As TesserKIT: no RTTI or exceptions (UBSan's vptr checks need one rule).
target_compile_options(nowtp_core PRIVATE -fno-exceptions -fno-rtti)
set_target_properties(tesserkit_core PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(tesserkit_core PRIVATE ${TESSERKIT_WARNINGS})

# The fake platform (test/fake_platform.h), also for applications' host tests
# and simulators: link tesserkit_fake and include "fake_platform.h".
add_library(tesserkit_fake test/fake_platform.cpp)
target_include_directories(tesserkit_fake PUBLIC test)
target_link_libraries(tesserkit_fake PUBLIC tesserkit_core)
set_target_properties(tesserkit_fake PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(tesserkit_fake PRIVATE ${TESSERKIT_WARNINGS})

if(TESSERKIT_BUILD_TESTS)
    enable_testing()
    add_executable(tesserkit_tests test/test_main.cpp test/alloc_cap.cpp)
    add_executable(tesserkit_fixtures test/fixtures_main.cpp)
    # A device on the host for working on its interface (not run by ctest).
    add_executable(tesserkit_demo test/demo_main.cpp)
    foreach(t tesserkit_tests tesserkit_fixtures tesserkit_demo)
        target_link_libraries(${t} PRIVATE tesserkit_fake)
        set_target_properties(${t} PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
        target_compile_options(${t} PRIVATE -Wall -Wextra -Werror -fno-exceptions -fno-rtti)
    endforeach()
    # The host tests read the repository's build files (the cabled profiles'
    # mDNS selection, test/mdns_cabled_light_cases.h).
    target_compile_definitions(tesserkit_tests PRIVATE TESSERKIT_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    if(TESSERKIT_SANITIZE)
        # tesser_core too, so the whole binary is instrumented alike.
        foreach(t tesser_core nowtp_core tesserkit_core tesserkit_fake tesserkit_tests tesserkit_fixtures tesserkit_demo)
            target_compile_options(${t} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
            target_link_options(${t} PRIVATE -fsanitize=address,undefined)
        endforeach()
    endif()
    # The allocator cap names where an allocation came from (dladdr).
    if(NOT APPLE)
        target_link_options(tesserkit_tests PRIVATE -rdynamic)
    endif()
    add_test(NAME tesserkit_tests COMMAND tesserkit_tests)
    # Checks that the generator runs cleanly; the committed fixtures are
    # regenerated with `./build/tesserkit_fixtures fixtures`.
    add_test(NAME tesserkit_fixtures COMMAND tesserkit_fixtures ${CMAKE_CURRENT_BINARY_DIR}/fixtures)
    # The e2e scripts' HTTP helpers, against fake devices: no board. One test
    # per module (the fakes live in test/e2e_fakes.py) so each script's cases
    # are timed on their own.
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME perf_tailscale COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/perf_tailscale_test.py)
        add_test(NAME relayed_soak COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/relayed_soak_test.py)
        add_test(NAME e2e_http COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e_http_test.py)
        foreach(s device dmx ethernet files github power secure services transfers udp)
            add_test(NAME e2e_${s} COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e_${s}_test.py)
        endforeach()
        # hil.py's broker probe and its SKIP lines, against fake brokers: no board.
        add_test(NAME hil COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/hil_test.py)
        # tk coredump's ELF search: fake dumps and ELFs, no board, no ESP-IDF.
        add_test(NAME tk COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/tk_test.py)
        # arduino_check.sh's verdict on sibling warnings: a fake PlatformIO
        # in a temporary directory, no download, no ESP32 toolchain, no board.
        add_test(NAME arduino_check COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/arduino_check_test.py)
        # DESIGN.md's section references (§5.2, DESIGN §11, DESIGN 5.9), so a
        # renumbered section doesn't leave a reference pointing at nothing.
        add_test(NAME spec_refs COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/spec_refs.py)
        # scanned_files()'s fallback, when `git ls-files` cannot run, against
        # a checkout-shaped tree with generated directories in it.
        add_test(NAME spec_refs_fallback COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/spec_refs_test.py)
        # Every caller of tesserkit_example_lto() / tesserkit_example_defaults()
        # includes cmake/example.cmake first, so an unbuilt example (the
        # bluetooth one went unnoticed for 17 days) fails here, not at
        # configure time. No ESP-IDF, no board.
        add_test(NAME example_cmake COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/example_cmake_test.py)
        # Every e2e script's --help and no-args answer: the usage, the exit
        # codes, no traceback, no board and no optional module (the contract
        # d74f3ab pinned). The checks live in test/e2e_scripts_test.py so
        # pyflakes and the editors' python tooling see them.
        add_test(NAME e2e_scripts_help COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/e2e_scripts_test.py)
        # size_delta.py's table and warnings, against made-up asset lists:
        # no gh, no release, no board.
        add_test(NAME size_delta COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/size_delta_test.py)
        # The workflow step's bash that picks the previous release, with a
        # fake gh/curl: no gh, no release, no network, no board.
        add_test(NAME firmware_step COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/firmware_step_test.py)
        # wait_for_dependencies.py's CI waits, against a fake GitHub API
        # (and one local HTTP server for the client): no network, no board.
        add_test(NAME wait_dependencies COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test/wait_for_dependencies_test.py)
        # The suite runs in parallel (`ctest -j8`, tk, CI): most of it is
        # scripts waiting on fake devices, on ports the system picks. These
        # two hold Art-Net's UDP 6454, which is one per machine.
        set_tests_properties(e2e_services hil PROPERTIES RESOURCE_LOCK udp_6454)
        # The longest first, so that none is left to run alone at the end.
        set_tests_properties(e2e_power PROPERTIES COST 100)
        set_tests_properties(e2e_services PROPERTIES COST 90)
    endif()
endif()

option(TESSERKIT_FUZZ "Build the libFuzzer harnesses (test/fuzz/README.md)" OFF)
if(TESSERKIT_FUZZ)
    add_subdirectory(test/fuzz)
endif()
