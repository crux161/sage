# Out-of-tree SDK install, zip ingestion, CMake consumer & zero-embed dlopen smoke test.
if(NOT DEFINED BUILD_DIR OR NOT DEFINED SOURCE_DIR OR NOT DEFINED SDK_ZIP OR NOT DEFINED DLOPEN_BIN)
    message(FATAL_ERROR "Missing required arguments for run_sdk_smoke_test.cmake")
endif()

set(WORK_DIR "${BUILD_DIR}/sdk_smoke_work")
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}/unzipped_sdk")
file(MAKE_DIRECTORY "${WORK_DIR}/consumer_build")

# 1. Unzip the packaged versioned SDK zip into an isolated directory
if(NOT EXISTS "${SDK_ZIP}")
    message(FATAL_ERROR "Expected packaged SDK zip at ${SDK_ZIP}")
endif()
execute_process(
    COMMAND "${CMAKE_COMMAND}" -E tar xf "${SDK_ZIP}"
    WORKING_DIRECTORY "${WORK_DIR}/unzipped_sdk"
    RESULT_VARIABLE UNZIP_RES
)
if(NOT UNZIP_RES EQUAL 0)
    message(FATAL_ERROR "Failed to extract ${SDK_ZIP}")
endif()

set(SDK_DIR "${WORK_DIR}/unzipped_sdk")

# 2. Verify required SDK files and absence of excluded demo/internal headers
foreach(REQ_FILE
    "sage-sdk.json"
    "LICENSE"
    "share/sage/THIRD_PARTY_NOTICES.md"
    "share/sage/format-spec/ASSET_PACK_V2.md"
    "include/sage/sage_ecs.h"
    "include/sage/sage_gpu.h"
    "include/sage/sage_pack.h"
    "include/sage/sage_trace.h"
    "include/sage/sage_gpu_ext.h"
    "include/sage/sage_render_graph.h"
    "share/sage/qualification/capabilities.json"
    "share/sage/qualification/ledger.schema.json"
    "lib/cmake/SAGE/SAGEConfig.cmake"
    "bin/sage_pack"
)
    if(NOT EXISTS "${SDK_DIR}/${REQ_FILE}")
        message(FATAL_ERROR "SDK pack missing required file: ${REQ_FILE}")
    endif()
endforeach()

foreach(FORBIDDEN_HDR
    "include/sage/kumo_pong_spv.h"
    "include/sage/sage_pong_shaders.h"
    "include/sage/sage_bistro_format.h"
)
    if(EXISTS "${SDK_DIR}/${FORBIDDEN_HDR}")
        message(FATAL_ERROR "SDK pack leaked internal/demo header: ${FORBIDDEN_HDR}")
    endif()
endforeach()

# 2b. Parse sage-sdk.json strictly via CMake string(JSON ...) & verify every file SHA-256
file(READ "${SDK_DIR}/sage-sdk.json" MANIFEST_JSON)
string(JSON GRAPH_ABI GET "${MANIFEST_JSON}" "capabilities" "render_graph" "abi_version")
if(NOT GRAPH_ABI EQUAL 1)
    message(FATAL_ERROR "SDK render graph ABI missing or unsupported")
endif()
string(JSON TRACE_ABI GET "${MANIFEST_JSON}" "capabilities" "diagnostics" "trace_abi_version")
if(NOT TRACE_ABI EQUAL 1)
    message(FATAL_ERROR "SDK diagnostics contract missing or unsupported")
endif()
string(JSON M_ENGINE ERROR_VARIABLE JSON_ERR GET "${MANIFEST_JSON}" "engine")
if(JSON_ERR OR NOT M_ENGINE STREQUAL "sage")
    message(FATAL_ERROR "Invalid sage-sdk.json (engine='${M_ENGINE}', err='${JSON_ERR}')")
endif()
string(JSON FILE_COUNT ERROR_VARIABLE JSON_ERR LENGTH "${MANIFEST_JSON}" "files")
if(JSON_ERR OR FILE_COUNT LESS 30)
    message(FATAL_ERROR "Invalid sage-sdk.json files array (count=${FILE_COUNT}, err='${JSON_ERR}')")
endif()
math(EXPR LAST_FILE "${FILE_COUNT} - 1")
foreach(FI RANGE 0 ${LAST_FILE})
    string(JSON FPATH GET "${MANIFEST_JSON}" "files" ${FI} "path")
    string(JSON FSHA GET "${MANIFEST_JSON}" "files" ${FI} "sha256")
    if(NOT EXISTS "${SDK_DIR}/${FPATH}")
        message(FATAL_ERROR "Manifest file missing from zip: ${FPATH}")
    endif()
    file(SHA256 "${SDK_DIR}/${FPATH}" ACTUAL_SHA)
    if(NOT ACTUAL_SHA STREQUAL FSHA)
        message(FATAL_ERROR "SHA-256 mismatch for ${FPATH}: expected ${FSHA}, got ${ACTUAL_SHA}")
    endif()
endforeach()

# 3. Verify zero source-tree / vendor paths leaked into SAGETargets.cmake
file(READ "${SDK_DIR}/lib/cmake/SAGE/SAGETargets.cmake" TARGETS_TEXT)
if(TARGETS_TEXT MATCHES "${SOURCE_DIR}")
    message(FATAL_ERROR "SAGETargets.cmake leaked build/source tree path: ${SOURCE_DIR}")
endif()

# 4. Verify zero-embed runtime dlopen() ingestion against the unzipped SDK
execute_process(
    COMMAND "${DLOPEN_BIN}" "${SDK_DIR}"
    RESULT_VARIABLE DLOPEN_RES
)
if(NOT DLOPEN_RES EQUAL 0)
    message(FATAL_ERROR "Zero-embed dlopen consumer failed against ${SDK_DIR}")
endif()

# 5. Build and run standalone out-of-tree CMake C++17 consumer against ONLY the unzipped SDK
execute_process(
    COMMAND "${CMAKE_COMMAND}"
        -S "${SOURCE_DIR}/tests/sdk_consumer_cmake"
        -B "${WORK_DIR}/consumer_build"
        "-DCMAKE_PREFIX_PATH=${SDK_DIR}"
    RESULT_VARIABLE CFG_RES
)
if(NOT CFG_RES EQUAL 0)
    message(FATAL_ERROR "Out-of-tree CMake SDK consumer configure failed")
endif()

execute_process(
    COMMAND "${CMAKE_COMMAND}" --build "${WORK_DIR}/consumer_build" -j4
    RESULT_VARIABLE BLD_RES
)
if(NOT BLD_RES EQUAL 0)
    message(FATAL_ERROR "Out-of-tree CMake SDK consumer build failed")
endif()

execute_process(
    COMMAND "${WORK_DIR}/consumer_build/sdk_consumer"
    RESULT_VARIABLE RUN_RES
)
if(NOT RUN_RES EQUAL 0)
    message(FATAL_ERROR "Out-of-tree CMake SDK consumer execution failed")
endif()

file(REMOVE_RECURSE "${WORK_DIR}")
message(STATUS "SAGE SDK zip ingestion, zero-embed dlopen, and out-of-tree CMake consumer smoke test PASSED")
