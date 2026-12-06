# Verifies that core SAGE static archives stay free of SDL, C++ exceptions,
# RTTI typeinfo tables, and <iostream> static initializers (relibc / KUMO gate),
# and that examples/sdl3_demo.cpp includes no SDL headers directly.

find_program(NM_EXECUTABLE nm)
if(NOT NM_EXECUTABLE)
    message(STATUS "nm not found; skipping archive symbol inspection")
    return()
endif()

if(DEFINED DEMO_SOURCE AND EXISTS "${DEMO_SOURCE}")
    file(READ "${DEMO_SOURCE}" DEMO_TEXT)
    if(DEMO_TEXT MATCHES "#include[ \t]*[<\"][^>\"]*SDL")
        message(FATAL_ERROR "Portability gate failed: ${DEMO_SOURCE} directly includes an SDL header")
    endif()
    if(DEMO_TEXT MATCHES "#include[ \t]*<fstream>")
        message(FATAL_ERROR "Asset gate failed: ${DEMO_SOURCE} includes <fstream>")
    endif()
    if(DEMO_TEXT MATCHES "[^A-Za-z0-9_]fopen[ \t]*\\(")
        message(FATAL_ERROR "Asset gate failed: ${DEMO_SOURCE} calls fopen() directly instead of SageVfs")
    endif()
endif()

separate_arguments(ARCHIVE_LIST NATIVE_COMMAND "${ARCHIVES}")
foreach(ARCHIVE IN LISTS ARCHIVE_LIST)
    if(NOT EXISTS "${ARCHIVE}")
        message(FATAL_ERROR "Missing expected archive: ${ARCHIVE}")
    endif()

    execute_process(
        COMMAND "${NM_EXECUTABLE}" -g "${ARCHIVE}"
        OUTPUT_VARIABLE SYMBOLS
        ERROR_QUIET
        RESULT_VARIABLE NM_RES
    )
    if(NOT NM_RES EQUAL 0)
        message(FATAL_ERROR "nm failed on ${ARCHIVE}")
    endif()

    if(SYMBOLS MATCHES "SDL_")
        message(FATAL_ERROR "Boundary leak in ${ARCHIVE}: references SDL_ symbol")
    endif()
    if(SYMBOLS MATCHES "__cxa_throw|__cxa_begin_catch|__gxx_personality")
        message(FATAL_ERROR "Portability leak in ${ARCHIVE}: references C++ exception runtime")
    endif()
    if(SYMBOLS MATCHES "(_ZTI|__ZTI)[0-9A-Za-z_]")
        message(FATAL_ERROR "Portability leak in ${ARCHIVE}: contains C++ RTTI typeinfo")
    endif()
    if(SYMBOLS MATCHES "ios_base4Init")
        message(FATAL_ERROR "Portability leak in ${ARCHIVE}: pulls in <iostream> static initializer")
    endif()
    if(ARCHIVE MATCHES "libsage_asset\\.a$" AND SYMBOLS MATCHES "([ \t]U[ \t]+_?fopen)")
        message(FATAL_ERROR "Asset gate failed in ${ARCHIVE}: directly references fopen()")
    endif()
endforeach()

message(STATUS "Boundary check passed across all core archives")
