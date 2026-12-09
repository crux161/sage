# Verifies SAGE's portability, asset-VFS, permissive licensing, and one-way
# SDK boundary invariants:
#   1. Top-level permissive LICENSE file exists at repo root.
#   2. Every directory in vendor/ is documented in vendor/README.md with an
#      allow-listed permissive license and carries a non-copyleft license file.
#   3. Zero copyleft license markers (GPL/LGPL/AGPL/MPL) in include/ or src/
#      and zero non-dual copyleft SPDX markers in vendor/.
#   4. Zero reverse-dependency editor symbols (sagelab_, mochibu_, ImGui::)
#      in public headers or core static archives (SAGE-Lab -> SAGE SDK only).
#   5. Core SAGE static archives stay free of SDL, C++ exceptions, RTTI
#      typeinfo tables, <iostream> static initializers (relibc / KUMO gate),
#      and fopen() in libsage_asset.a.

if(DEFINED SOURCE_DIR AND EXISTS "${SOURCE_DIR}")
    # 1. Top-level permissive LICENSE check
    if(NOT EXISTS "${SOURCE_DIR}/LICENSE")
        message(FATAL_ERROR "License gate failed: missing top-level ${SOURCE_DIR}/LICENSE")
    endif()
    file(READ "${SOURCE_DIR}/LICENSE" ROOT_LICENSE_TEXT)
    if(ROOT_LICENSE_TEXT MATCHES "(GNU GENERAL PUBLIC LICENSE|GNU LESSER GENERAL PUBLIC LICENSE|GNU AFFERO GENERAL PUBLIC LICENSE|Mozilla Public License)")
        message(FATAL_ERROR "License gate failed: top-level LICENSE contains a copyleft license")
    endif()
    if(NOT ROOT_LICENSE_TEXT MATCHES "(Apache License|MIT License|Permission is hereby granted, free of charge)")
        message(FATAL_ERROR "License gate failed: top-level LICENSE is not a recognized permissive license (Apache-2.0 / MIT)")
    endif()

    # 2. vendor/README.md manifest & vendor/<dir> license audit
    set(VENDOR_README "${SOURCE_DIR}/vendor/README.md")
    if(NOT EXISTS "${VENDOR_README}")
        message(FATAL_ERROR "License gate failed: missing ${VENDOR_README}")
    endif()
    file(STRINGS "${VENDOR_README}" VENDOR_README_LINES)

    file(GLOB VENDOR_ENTRIES RELATIVE "${SOURCE_DIR}/vendor" "${SOURCE_DIR}/vendor/*")
    foreach(VENTRY IN LISTS VENDOR_ENTRIES)
        if(IS_DIRECTORY "${SOURCE_DIR}/vendor/${VENTRY}")
            set(VFOUND FALSE)
            set(VLICENSE_OK FALSE)
            foreach(VLINE IN LISTS VENDOR_README_LINES)
                if(VLINE MATCHES "\\|[ \t]*`${VENTRY}/`[ \t]*\\|")
                    set(VFOUND TRUE)
                    # Extract the 4th markdown table column (License)
                    if(VLINE MATCHES "^\\|[^|]+\\|[^|]+\\|[^|]+\\|([^|]+)\\|")
                        set(VLIC_COL "${CMAKE_MATCH_1}")
                        if(VLIC_COL MATCHES "(GPL|LGPL|AGPL|MPL)")
                            message(FATAL_ERROR "License gate failed: vendor/${VENTRY} has copyleft license '${VLIC_COL}' in vendor/README.md")
                        endif()
                        if(VLIC_COL MATCHES "(MIT|MIT-0|Apache-2\\.0|BSD-2-Clause|BSD-3-Clause|zlib|Public Domain)")
                            set(VLICENSE_OK TRUE)
                        endif()
                    endif()
                endif()
            endforeach()
            if(NOT VFOUND)
                message(FATAL_ERROR "License gate failed: vendor/${VENTRY}/ is not listed in vendor/README.md")
            endif()
            if(NOT VLICENSE_OK)
                message(FATAL_ERROR "License gate failed: vendor/${VENTRY}/ does not declare an allow-listed permissive license in vendor/README.md")
            endif()

            # Check vendor/<dir> contains a non-copyleft LICENSE file
            file(GLOB VLIC_FILES
                "${SOURCE_DIR}/vendor/${VENTRY}/LICENSE*"
                "${SOURCE_DIR}/vendor/${VENTRY}/COPYING*"
            )
            if(NOT VLIC_FILES)
                message(FATAL_ERROR "License gate failed: vendor/${VENTRY}/ is missing a LICENSE file")
            endif()
            foreach(VLF IN LISTS VLIC_FILES)
                if(NOT IS_DIRECTORY "${VLF}")
                    file(READ "${VLF}" VLF_TEXT)
                    if(VLF_TEXT MATCHES "(GNU GENERAL PUBLIC LICENSE|GNU LESSER GENERAL PUBLIC LICENSE|Mozilla Public License)")
                        message(FATAL_ERROR "License gate failed: ${VLF} contains a copyleft license")
                    endif()
                endif()
            endforeach()
        endif()
    endforeach()

    # 3. Scan include/ and src/ for copyleft markers & reverse-dependency editor symbols
    file(GLOB_RECURSE SAGE_OWN_FILES
        "${SOURCE_DIR}/include/*.h"
        "${SOURCE_DIR}/src/*.c"
        "${SOURCE_DIR}/src/*.cpp"
        "${SOURCE_DIR}/src/*.mm"
        "${SOURCE_DIR}/src/*.h"
    )
    foreach(SFILE IN LISTS SAGE_OWN_FILES)
        file(READ "${SFILE}" STEXT)
        if(STEXT MATCHES "SPDX-License-Identifier:[^\n]*(GPL|LGPL|AGPL|MPL)"
           OR STEXT MATCHES "(GNU General Public License|GNU Lesser General Public License|Mozilla Public License)")
            message(FATAL_ERROR "License gate failed: copyleft marker found in ${SFILE}")
        endif()
        if(STEXT MATCHES "(sagelab_|mochibu_|ImGui::)")
            message(FATAL_ERROR "Boundary gate failed: editor reverse-dependency symbol found in ${SFILE}")
        endif()
    endforeach()

    # 4. Scan public headers for private vendor/ includes
    file(GLOB PUBLIC_HEADERS "${SOURCE_DIR}/include/sage/*.h")
    foreach(PHDR IN LISTS PUBLIC_HEADERS)
        file(READ "${PHDR}" PTEXT)
        if(PTEXT MATCHES "#include[ \t]*[<\"][^>\"]*vendor/")
            message(FATAL_ERROR "Header hygiene failed: ${PHDR} leaks a private vendor/ include")
        endif()
    endforeach()

    # 5. Scan vendor/ SPDX lines for standalone (non-dual) copyleft licenses
    file(GLOB_RECURSE VENDOR_SRC_FILES
        "${SOURCE_DIR}/vendor/*.h"
        "${SOURCE_DIR}/vendor/*.hpp"
        "${SOURCE_DIR}/vendor/*.c"
        "${SOURCE_DIR}/vendor/*.cpp"
    )
    foreach(VSFILE IN LISTS VENDOR_SRC_FILES)
        file(STRINGS "${VSFILE}" SPDX_LINES REGEX "SPDX-License-Identifier:" LIMIT_COUNT 4)
        foreach(SLINE IN LISTS SPDX_LINES)
            if(SLINE MATCHES "(GPL|LGPL|AGPL|MPL)")
                # Allow explicit dual-licensing with an allow-listed permissive OR clause
                if(NOT SLINE MATCHES "(OR[ \t]+(MIT|Apache-2\\.0|BSD-2-Clause|BSD-3-Clause|zlib)|(MIT|Apache-2\\.0|BSD-2-Clause|BSD-3-Clause|zlib)[ \t]+OR)")
                    message(FATAL_ERROR "License gate failed: non-permissive SPDX marker in ${VSFILE}: ${SLINE}")
                endif()
            endif()
        endforeach()
    endforeach()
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

# S6: the standalone player must honor the same portability / asset gates.
if(DEFINED PLAYER_SOURCE AND EXISTS "${PLAYER_SOURCE}")
    file(READ "${PLAYER_SOURCE}" PLAYER_TEXT)
    if(PLAYER_TEXT MATCHES "#include[ \t]*[<\"][^>\"]*SDL")
        message(FATAL_ERROR "Portability gate failed: ${PLAYER_SOURCE} directly includes an SDL header")
    endif()
    if(PLAYER_TEXT MATCHES "#include[ \t]*<fstream>")
        message(FATAL_ERROR "Asset gate failed: ${PLAYER_SOURCE} includes <fstream>")
    endif()
    if(PLAYER_TEXT MATCHES "[^A-Za-z0-9_]fopen[ \t]*\\(")
        message(FATAL_ERROR "Asset gate failed: ${PLAYER_SOURCE} calls fopen() directly instead of SageVfs")
    endif()
    if(PLAYER_TEXT MATCHES "(sagelab_|mochibu_|ImGui)")
        message(FATAL_ERROR "Boundary gate failed: ${PLAYER_SOURCE} references editor symbols")
    endif()
endif()

find_program(NM_EXECUTABLE nm)
if(NOT NM_EXECUTABLE)
    message(STATUS "nm not found; skipping archive symbol inspection")
    return()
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
    if(SYMBOLS MATCHES "(sagelab_|mochibu_|ImGui)")
        message(FATAL_ERROR "Boundary leak in ${ARCHIVE}: references editor symbol")
    endif()
    # S7: libsage_author is host-only; no runtime archive may reference it.
    if(SYMBOLS MATCHES "sage_author_")
        message(FATAL_ERROR "Boundary leak in ${ARCHIVE}: references host-only sage_author symbol")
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

# S7: the standalone player must not link host-only authoring kernels either.
if(DEFINED PLAYER_BINARY AND EXISTS "${PLAYER_BINARY}")
    execute_process(
        COMMAND "${NM_EXECUTABLE}" -g "${PLAYER_BINARY}"
        OUTPUT_VARIABLE PLAYER_SYMBOLS
        ERROR_QUIET
        RESULT_VARIABLE PNM_RES
    )
    if(PNM_RES EQUAL 0 AND PLAYER_SYMBOLS MATCHES "sage_author_")
        message(FATAL_ERROR "Boundary leak in ${PLAYER_BINARY}: references host-only sage_author symbol")
    endif()
endif()

message(STATUS "Boundary & license manifest check passed across all core archives and vendor/ tree")
