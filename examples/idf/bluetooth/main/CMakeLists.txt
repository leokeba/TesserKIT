idf_component_register(SRCS "main.cpp" INCLUDE_DIRS ".")
# Rollback test (test/e2e_device.py --crash-image): -DCRASH_AT_BOOT=1 builds
# an image that panics before it can confirm itself, as in minimal.
if(DEFINED CRASH_AT_BOOT)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE CRASH_AT_BOOT=${CRASH_AT_BOOT})
endif()
# -DLED_GPIO=n: the LED's pin (default 2).
if(DEFINED LED_GPIO)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE LED_GPIO=${LED_GPIO})
endif()
