# The Tailscale service's engine (DESIGN.md 5.28) for an example: adds tsesp
# from TSESP_PATH (default: a checkout beside TesserKIT) to
# EXTRA_COMPONENT_DIRS. ESP-IDF names a component after its directory, which
# must be "tsesp". The service itself is CONFIG_TESSERKIT_TAILSCALE=y.
macro(tesserkit_add_tsesp)
    if(DEFINED ENV{TSESP_PATH})
        get_filename_component(TSESP_PATH "$ENV{TSESP_PATH}" ABSOLUTE)
    else()
        get_filename_component(TSESP_PATH "${TESSERKIT_PATH}/../tsesp" ABSOLUTE)
    endif()
    get_filename_component(tsesp_dir "${TSESP_PATH}" NAME)
    if(NOT EXISTS "${TSESP_PATH}/include/ts_node.h" OR NOT tsesp_dir STREQUAL "tsesp")
        message(FATAL_ERROR "tsesp not found at ${TSESP_PATH} (a directory named tsesp, with "
                            "include/ts_node.h): clone leokeba/tsesp there, or set TSESP_PATH")
    endif()
    list(APPEND EXTRA_COMPONENT_DIRS "${TSESP_PATH}")
endmacro()
