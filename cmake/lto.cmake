# Link-time optimisation of TesserKIT, TesserAPI and NowTP (DESIGN.md 15,
# Flash room): -flto on those components' compiles and on the final link.
# Call tesserkit_lto() after project(), when the components' libraries exist;
# it is a no-op off ESP-IDF and for a component that isn't in the build (an
# application without NowTP, say). The examples take it as -DLTO=y through
# cmake/example.cmake; an application includes this file and calls
# tesserkit_lto() after its project(). Off by default until boards have run
# an LTO image (card lto-hil): the size is measured, the runtime isn't yet.

function(tesserkit_lto)
    if(NOT ESP_PLATFORM)
        return()
    endif()
    idf_build_get_property(components BUILD_COMPONENTS)
    set(found "")
    foreach(name tesserkit tesserapi nowtp)
        foreach(c ${components})
            # The component's name is its directory (EXTRA_COMPONENT_DIRS) or
            # "<namespace>__<name>" (the component manager).
            string(TOLOWER "${c}" c_lower)
            if(c_lower MATCHES "(^|__)${name}$")
                idf_component_get_property(lib ${c} COMPONENT_LIB)
                # Bare -flto, never -flto=auto (see the link below).
                target_compile_options(${lib} PRIVATE -flto)
                list(APPEND found ${c})
                break()
            endif()
        endforeach()
    endforeach()
    # The final link runs lto-wrapper over the components' objects. ESP-IDF
    # reads its own LINK_OPTIONS build property during project(), so the flag
    # goes on the executable's target, which project() has created by now.
    # It must be bare -flto: ESP-IDF unconditionally appends -fno-lto to the
    # link (its top-level CMakeLists.txt), and with both on the line this
    # xtensa GCC omits the LTO plugin for -flto=auto, so ld dies with
    # "plugin needed to handle lto object" and every symbol from the
    # components' bitcode-only objects is undefined. Bare -flto after
    # -fno-lto enables LTO (verified 2026-12-04; an October attempt died the
    # same way, docs/review-2026-10-27.md).
    set_property(TARGET ${CMAKE_PROJECT_NAME}.elf APPEND PROPERTY LINK_OPTIONS -flto)
    message(STATUS "LTO: -flto on ${found} and the final link")
endfunction()
