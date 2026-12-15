cmake_minimum_required(VERSION 3.20)
project(SAGE VERSION 0.14.0 LANGUAGES C CXX)

set(SAGE_SDK_ABI_VERSION 1)

# Derive git SHA and canonical target triple for sage_build_info & sage-sdk.json
set(SAGE_GIT_SHA "unknown")
find_package(Git QUIET)
if(Git_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git")
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --short=12 HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE _sage_git_sha
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE _sage_git_res
    )
    if(_sage_git_res EQUAL 0 AND _sage_git_sha)
        set(SAGE_GIT_SHA "${_sage_git_sha}")
    endif()
endif()

if(DEFINED NIMBUS_SDK AND EXISTS "${NIMBUS_SDK}")
    set(SAGE_TARGET_TRIPLE "aarch64-unknown-kumo")
elseif(APPLE)
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _sage_arch)
    if(_sage_arch STREQUAL "aarch64" OR _sage_arch STREQUAL "arm64")
        set(SAGE_TARGET_TRIPLE "arm64-apple-darwin")
    else()
        set(SAGE_TARGET_TRIPLE "${_sage_arch}-apple-darwin")
    endif()
elseif(WIN32)
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _sage_arch)
    set(SAGE_TARGET_TRIPLE "${_sage_arch}-pc-windows-msvc")
else()
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _sage_arch)
    string(TOLOWER "${CMAKE_SYSTEM_NAME}" _sage_sys)
    set(SAGE_TARGET_TRIPLE "${_sage_arch}-unknown-${_sage_sys}")
endif()

# Unoptimized builds make CPU Ink rendering ~5x slower; default to an
# optimized build with debug info unless the caller picks a build type.
get_property(SAGE_MULTI_CONFIG GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT SAGE_MULTI_CONFIG AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
    message(STATUS "SAGE: CMAKE_BUILD_TYPE not set, defaulting to RelWithDebInfo")
endif()

# Build PIC archives on desktop host builds so dynamically loadable SDK shared
# libraries (libsage_sdk.dylib / libsage_pack_shared.dylib) can be linked for
# zero-embed runtime ingestion by external tools like SAGE-Lab.
if(NOT CMAKE_CROSSCOMPILING)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

option(SAGE_ENABLE_PTHREADS "Enable POSIX pthread worker pool in sage_jobs" ON)
option(SAGE_USE_OPENMP "Parallelize Eshi's fallback Ink loop with OpenMP when available" OFF)
option(SAGE_ESHI_RUNTIME_TRANSPILE "Include Eshi's std::regex runtime shader transpiler" OFF)
option(SAGE_CXX_NO_EXCEPTIONS_RTTI "Build C++ targets with -fno-exceptions -fno-rtti (relibc/KUMO safe)" ON)
set(SAGE_PHYSICS_BACKEND "JOLT" CACHE STRING "Physics backend to build (JOLT or BULLET)")
set_property(CACHE SAGE_PHYSICS_BACKEND PROPERTY STRINGS JOLT BULLET)
if(CMAKE_SYSTEM_NAME STREQUAL "Generic")
    set(SAGE_MINIAUDIO_NO_DEVICE_IO_DEFAULT ON)
else()
    set(SAGE_MINIAUDIO_NO_DEVICE_IO_DEFAULT OFF)
endif()
option(SAGE_MINIAUDIO_NO_DEVICE_IO
    "Build vendored miniaudio without OS audio device I/O (custom sink / KUMO / NIMBUS mode)"
    ${SAGE_MINIAUDIO_NO_DEVICE_IO_DEFAULT})
option(SAGE_BUILD_TESTS "Build SAGE unit and boundary tests" ON)
option(SAGE_BUILD_SDL3_DEMO "Build the SDL3 reference host" OFF)
option(SAGE_BUILD_SDL3_AUDIO "Build the SDL3 audio and platform adapters" OFF)

# M31 sanitizer builds are explicit and separate from device/performance qualification.
set(SAGE_SANITIZER "none" CACHE STRING "Diagnostic sanitizer: none, address, undefined, address,undefined or thread")
if(NOT SAGE_SANITIZER STREQUAL "none")
    if(MSVC OR CMAKE_CROSSCOMPILING OR NOT SAGE_SANITIZER MATCHES "^(address|undefined|address,undefined|thread)$")
        message(FATAL_ERROR "Requested sanitizer configuration is unsupported")
    endif()
    add_compile_options("-fsanitize=${SAGE_SANITIZER}" -fno-omit-frame-pointer -g)
    add_link_options("-fsanitize=${SAGE_SANITIZER}")
endif()
option(SAGE_BUILD_FUZZERS "Build Clang/libFuzzer format-parser harness" OFF)
if(SAGE_BUILD_FUZZERS)
    if(CMAKE_CROSSCOMPILING OR NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang" OR NOT SAGE_SANITIZER STREQUAL "address,undefined")
        message(FATAL_ERROR "Format fuzzing requires native Clang and SAGE_SANITIZER=address,undefined")
    endif()
    add_compile_options(-fsanitize=fuzzer-no-link)
endif()

function(sage_apply_cxx_portability target_name)
    target_compile_definitions(${target_name} PRIVATE SUMI_NO_IOSTREAM=1)
    if(SAGE_CXX_NO_EXCEPTIONS_RTTI)
        if(MSVC)
            target_compile_options(${target_name} PRIVATE /GR- /EHs-c-)
            target_compile_definitions(${target_name} PRIVATE _HAS_EXCEPTIONS=0)
        else()
            target_compile_options(${target_name} PRIVATE -fno-exceptions -fno-rtti)
        endif()
    endif()
endfunction()

# ---------------------------------------------------------------------------
# NIMBUS SDK version / build-id provenance (stamped ONLY for NIMBUS SDK builds)
# ---------------------------------------------------------------------------
set(SAGE_BUILT_WITH_NIMBUS_SDK 0)
set(SAGE_NIMBUS_SDK_VERSION "")
set(SAGE_NIMBUS_SDK_BUILD_ID "")
set(SAGE_NIMBUS_SDK_TARGET "")
set(SAGE_NIMBUS_SDK_MANIFEST_SHA256 "")
if(DEFINED NIMBUS_SDK AND EXISTS "${NIMBUS_SDK}")
    set(SAGE_BUILT_WITH_NIMBUS_SDK 1)
    file(REAL_PATH "${NIMBUS_SDK}" SAGE_NIMBUS_SDK_REALPATH)
    get_filename_component(SAGE_NIMBUS_SDK_BUILD_ID "${SAGE_NIMBUS_SDK_REALPATH}" NAME)
    if(SAGE_NIMBUS_SDK_BUILD_ID MATCHES "^nimbus-sdk-([0-9]+\\.[0-9]+\\.[0-9]+(\\+abi[0-9]+)?)")
        set(SAGE_NIMBUS_SDK_VERSION "${CMAKE_MATCH_1}")
    else()
        set(SAGE_NIMBUS_SDK_VERSION "${SAGE_NIMBUS_SDK_BUILD_ID}")
    endif()
    if(EXISTS "${NIMBUS_SDK}/versions.json")
        file(READ "${NIMBUS_SDK}/versions.json" _nimbus_versions_json)
        if(_nimbus_versions_json MATCHES "\"target\"[ \t]*:[ \t]*\"([^\"]+)\"")
            set(SAGE_NIMBUS_SDK_TARGET "${CMAKE_MATCH_1}")
        endif()
    endif()
    if(NOT SAGE_NIMBUS_SDK_TARGET)
        set(SAGE_NIMBUS_SDK_TARGET "aarch64-unknown-kumo")
    endif()
    if(EXISTS "${NIMBUS_SDK}/NIMBUS-SDK.json")
        file(SHA256 "${NIMBUS_SDK}/NIMBUS-SDK.json" SAGE_NIMBUS_SDK_MANIFEST_SHA256)
    endif()
    message(STATUS "SAGE: stamping NIMBUS SDK build-id = ${SAGE_NIMBUS_SDK_BUILD_ID} (version=${SAGE_NIMBUS_SDK_VERSION}, target=${SAGE_NIMBUS_SDK_TARGET})")
endif()

# ---------------------------------------------------------------------------
# Pure C99 core libraries (zero OS / SDL / C++ runtime dependencies)
# ---------------------------------------------------------------------------
add_library(sage_ecs STATIC src/sage_ecs.c src/sage_guid.c src/sage_alloc.c src/sage_build_info.c)
target_include_directories(sage_ecs
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/vendor/xxhash
)
target_compile_features(sage_ecs PUBLIC c_std_99)
set_target_properties(sage_ecs PROPERTIES C_EXTENSIONS OFF)
string(TOLOWER "${SAGE_PHYSICS_BACKEND}" SAGE_PHYSICS_BACKEND_LOWER)
target_compile_definitions(sage_ecs PRIVATE
    SAGE_BUILT_WITH_NIMBUS_SDK=${SAGE_BUILT_WITH_NIMBUS_SDK}
    SAGE_NIMBUS_SDK_VERSION="${SAGE_NIMBUS_SDK_VERSION}"
    SAGE_NIMBUS_SDK_BUILD_ID="${SAGE_NIMBUS_SDK_BUILD_ID}"
    SAGE_NIMBUS_SDK_TARGET="${SAGE_NIMBUS_SDK_TARGET}"
    SAGE_NIMBUS_SDK_MANIFEST_SHA256="${SAGE_NIMBUS_SDK_MANIFEST_SHA256}"
    SAGE_PHYSICS_BACKEND_NAME="${SAGE_PHYSICS_BACKEND_LOWER}"
    SAGE_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}u
    SAGE_VERSION_MINOR=${PROJECT_VERSION_MINOR}u
    SAGE_VERSION_PATCH=${PROJECT_VERSION_PATCH}u
    SAGE_VERSION_STRING="${PROJECT_VERSION}"
    SAGE_SDK_ABI_VERSION=${SAGE_SDK_ABI_VERSION}u
    SAGE_GIT_SHA="${SAGE_GIT_SHA}"
    SAGE_TARGET_TRIPLE="${SAGE_TARGET_TRIPLE}"
)
if(NOT MSVC)
    find_library(SAGE_MATH_LIBRARY m)
    if(SAGE_MATH_LIBRARY)
        target_link_libraries(sage_ecs PUBLIC "${SAGE_MATH_LIBRARY}")
    endif()
endif()

# M31 correlated tracing is optional at runtime and uses bounded owned storage.
add_library(sage_trace STATIC src/sage_trace.c)
target_include_directories(sage_trace PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_trace PUBLIC c_std_99)
set_target_properties(sage_trace PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_trace PUBLIC sage_ecs)

add_library(sage_render_graph STATIC src/sage_render_graph.c src/sage_gpu_upload.c)
target_include_directories(sage_render_graph PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_render_graph PUBLIC c_std_99)
set_target_properties(sage_render_graph PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_render_graph PUBLIC sage_gpu sage_trace sage_platform)

add_library(sage_jobs STATIC src/sage_jobs.c)
target_include_directories(sage_jobs PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_jobs PUBLIC c_std_99)
set_target_properties(sage_jobs PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_jobs PUBLIC sage_ecs sage_trace)
if(SAGE_ENABLE_PTHREADS AND NOT WIN32)
    set(THREADS_PREFER_PTHREAD_FLAG ON)
    find_package(Threads)
    if(Threads_FOUND)
        target_compile_definitions(sage_trace PRIVATE SAGE_TRACE_PTHREADS=1)
        target_link_libraries(sage_trace PRIVATE Threads::Threads)
        target_compile_definitions(sage_jobs PRIVATE SAGE_ENABLE_PTHREADS=1)
        target_link_libraries(sage_jobs PRIVATE Threads::Threads)
    endif()
endif()

add_library(sage_profile STATIC src/sage_profile.c)
target_include_directories(sage_profile PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_profile PUBLIC c_std_99)
set_target_properties(sage_profile PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_profile PUBLIC sage_ecs sage_trace)

# ---------------------------------------------------------------------------
# Scoped C++11 backend adapters (-fno-exceptions -fno-rtti, SUMI_NO_IOSTREAM)
# ---------------------------------------------------------------------------
set(ESHI_CORE_SOURCES
    vendor/eshi/core/src/abi.cpp
    vendor/eshi/core/src/world.cpp
    vendor/eshi/core/src/scene.cpp
    vendor/eshi/core/src/render/registry.cpp
    vendor/eshi/core/src/render/ink.cpp
)
if(SAGE_ESHI_RUNTIME_TRANSPILE)
    list(APPEND ESHI_CORE_SOURCES vendor/eshi/core/src/render/transpile.cpp)
endif()

add_library(eshi_core STATIC ${ESHI_CORE_SOURCES})
target_include_directories(eshi_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/vendor/eshi/core/include>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/vendor/libsumi/include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/vendor/eshi/core/src
)
target_compile_features(eshi_core PUBLIC cxx_std_11)
set_target_properties(eshi_core PROPERTIES CXX_EXTENSIONS OFF)
if(NOT SAGE_ESHI_RUNTIME_TRANSPILE)
    sage_apply_cxx_portability(eshi_core)
endif()
if(SAGE_USE_OPENMP)
    if(APPLE AND NOT OpenMP_ROOT AND EXISTS "/opt/homebrew/opt/libomp")
        set(OpenMP_ROOT "/opt/homebrew/opt/libomp")
    elseif(APPLE AND NOT OpenMP_ROOT AND EXISTS "/usr/local/opt/libomp")
        set(OpenMP_ROOT "/usr/local/opt/libomp")
    endif()
    find_package(OpenMP COMPONENTS CXX)
    if(OpenMP_CXX_FOUND)
        target_link_libraries(eshi_core PRIVATE OpenMP::OpenMP_CXX)
        message(STATUS "SAGE: Eshi Ink fallback uses OpenMP")
    endif()
endif()

add_library(sage_renderer STATIC src/sage_renderer.cpp)
target_include_directories(sage_renderer PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_renderer PUBLIC cxx_std_11)
set_target_properties(sage_renderer PROPERTIES CXX_EXTENSIONS OFF)
sage_apply_cxx_portability(sage_renderer)
target_link_libraries(sage_renderer PUBLIC sage_ecs sage_jobs PRIVATE eshi_core)

string(TOUPPER "${SAGE_PHYSICS_BACKEND}" SAGE_PHYSICS_BACKEND_UPPER)
if(SAGE_PHYSICS_BACKEND_UPPER STREQUAL "JOLT")
    message(STATUS "SAGE: physics backend = Jolt")
    set(USE_ASSERTS OFF CACHE BOOL "" FORCE)
    set(DOUBLE_PRECISION OFF CACHE BOOL "" FORCE)
    set(GENERATE_DEBUG_SYMBOLS OFF CACHE BOOL "" FORCE)
    set(OVERRIDE_CXX_FLAGS OFF CACHE BOOL "" FORCE)
    set(INTERPROCEDURAL_OPTIMIZATION OFF CACHE BOOL "" FORCE)
    set(FLOATING_POINT_EXCEPTIONS_ENABLED OFF CACHE BOOL "" FORCE)
    if(SAGE_CXX_NO_EXCEPTIONS_RTTI)
        set(CPP_EXCEPTIONS_ENABLED OFF CACHE BOOL "" FORCE)
        set(CPP_RTTI_ENABLED OFF CACHE BOOL "" FORCE)
    else()
        set(CPP_EXCEPTIONS_ENABLED ON CACHE BOOL "" FORCE)
        set(CPP_RTTI_ENABLED ON CACHE BOOL "" FORCE)
    endif()
    set(ENABLE_ALL_WARNINGS OFF CACHE BOOL "" FORCE)
    set(DEBUG_RENDERER_IN_DEBUG_AND_RELEASE OFF CACHE BOOL "" FORCE)
    set(DEBUG_RENDERER_IN_DISTRIBUTION OFF CACHE BOOL "" FORCE)
    set(PROFILER_IN_DEBUG_AND_RELEASE OFF CACHE BOOL "" FORCE)
    set(PROFILER_IN_DISTRIBUTION OFF CACHE BOOL "" FORCE)
    set(ENABLE_OBJECT_STREAM OFF CACHE BOOL "" FORCE)
    set(ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    set(JPH_USE_DX12 OFF CACHE BOOL "" FORCE)
    set(JPH_USE_VK OFF CACHE BOOL "" FORCE)
    set(JPH_USE_MTL OFF CACHE BOOL "" FORCE)
    set(JPH_USE_WGPU OFF CACHE BOOL "" FORCE)
    set(JPH_USE_CPU_COMPUTE OFF CACHE BOOL "" FORCE)

    add_subdirectory(vendor/Jolt/Build EXCLUDE_FROM_ALL)
    if(CMAKE_SYSTEM_NAME STREQUAL "Generic")
        target_compile_definitions(Jolt PUBLIC JPH_PLATFORM_BSD)
        target_compile_options(Jolt PUBLIC -include alloca.h)
    endif()

    add_library(sage_phys STATIC src/sage_phys_jolt.cpp src/sage_phys_mesh.c src/sage_character.c)
    target_include_directories(sage_phys PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
    target_compile_features(sage_phys PRIVATE c_std_99 cxx_std_17)
    set_target_properties(sage_phys PROPERTIES C_EXTENSIONS OFF CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_phys)
    target_link_libraries(sage_phys PUBLIC sage_ecs PRIVATE Jolt)
elseif(SAGE_PHYSICS_BACKEND_UPPER STREQUAL "BULLET")
    message(STATUS "SAGE: physics backend = Bullet3")
    file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/vendor/bullet3/VERSION" BULLET_VERSION)
    set(BULLET_PHYSICS_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/bullet3")
    set(INSTALL_LIBS OFF)
    add_subdirectory(vendor/bullet3/src/LinearMath)
    add_subdirectory(vendor/bullet3/src/BulletCollision)
    add_subdirectory(vendor/bullet3/src/BulletDynamics)
    foreach(bullet_target LinearMath BulletCollision BulletDynamics)
        sage_apply_cxx_portability(${bullet_target})
    endforeach()

    add_library(sage_phys STATIC src/sage_phys_bullet.cpp src/sage_phys_mesh.c src/sage_character.c)
    target_include_directories(sage_phys
        PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vendor/bullet3/src
    )
    target_compile_features(sage_phys PUBLIC cxx_std_11 PRIVATE c_std_99)
    set_target_properties(sage_phys PROPERTIES C_EXTENSIONS OFF CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_phys)
    target_link_libraries(sage_phys PUBLIC sage_ecs PRIVATE
        BulletDynamics BulletCollision LinearMath)
else()
    message(FATAL_ERROR
        "SAGE: unsupported SAGE_PHYSICS_BACKEND='${SAGE_PHYSICS_BACKEND}' (expected JOLT or BULLET)")
endif()

add_library(miniaudio STATIC vendor/miniaudio/miniaudio.c)
target_include_directories(miniaudio PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/vendor/miniaudio>)
target_compile_features(miniaudio PUBLIC c_std_99)
if(SAGE_MINIAUDIO_NO_DEVICE_IO)
    target_compile_definitions(miniaudio PUBLIC
        MA_NO_DEVICE_IO
        MA_NO_RUNTIME_LINKING
        MA_NO_THREADING)
else()
    if(APPLE)
        target_link_libraries(miniaudio PUBLIC
            "-framework CoreAudio"
            "-framework AudioToolbox"
            "-framework CoreFoundation")
    elseif(UNIX)
        find_package(Threads)
        if(Threads_FOUND)
            target_link_libraries(miniaudio PUBLIC Threads::Threads)
        endif()
        target_link_libraries(miniaudio PUBLIC dl)
    endif()
endif()
if(NOT MSVC AND SAGE_MATH_LIBRARY)
    target_link_libraries(miniaudio PUBLIC "${SAGE_MATH_LIBRARY}")
endif()

add_library(sage_audio STATIC src/sage_audio.c)
target_include_directories(sage_audio PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_audio PUBLIC c_std_99)
set_target_properties(sage_audio PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_audio PUBLIC sage_phys sage_ecs)

add_library(sage_gpu STATIC
    src/sage_gpu.c
    src/sage_gpu_vk.c
    src/sage_gpu_gl.c
    src/sage_gpu_ink.c
)
target_include_directories(sage_gpu PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_gpu PUBLIC c_std_99)
set_target_properties(sage_gpu PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_gpu PUBLIC sage_ecs sage_jobs)
if(UNIX AND NOT APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "Generic")
    target_link_libraries(sage_gpu PRIVATE ${CMAKE_DL_LIBS})
endif()

# ---------------------------------------------------------------------------
# OS-independent Platform HAL + sage_app loop (pure C99, zero SDL dependency)
# ---------------------------------------------------------------------------
add_library(sage_platform STATIC src/sage_platform.c src/sage_app.c src/sage_platform_kumo.c src/sage_platform_console.c)
target_include_directories(sage_platform PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_platform PUBLIC c_std_99)
set_target_properties(sage_platform PROPERTIES C_EXTENSIONS OFF)
if(DEFINED NIMBUS_SDK AND EXISTS "${NIMBUS_SDK}/include/nimbus/gpu.h")
    target_compile_definitions(sage_platform PRIVATE SAGE_HAVE_NIMBUS_GPU=1)
    message(STATUS "SAGE: detected NIMBUS GPU contract header <nimbus/gpu.h>")
endif()
target_link_libraries(sage_platform PUBLIC
    sage_ecs sage_jobs sage_profile sage_renderer sage_gpu sage_phys sage_audio)

# ---------------------------------------------------------------------------
# Vendored asset-pack v2 runtime codecs (relibc / KUMO safe, zero OS deps)
# ---------------------------------------------------------------------------
add_library(sage_lz4 STATIC vendor/lz4/lz4.c)
target_include_directories(sage_lz4 PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/vendor/lz4>)
target_compile_features(sage_lz4 PUBLIC c_std_99)

add_library(sage_zstd_dec STATIC vendor/zstd/zstddeclib.c)
target_include_directories(sage_zstd_dec PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/vendor/zstd>)
target_compile_features(sage_zstd_dec PUBLIC c_std_99)
target_compile_definitions(sage_zstd_dec PRIVATE ZSTD_DISABLE_ASM=1)

add_library(sage_meshopt_dec STATIC
    vendor/meshoptimizer/src/allocator.cpp
    vendor/meshoptimizer/src/indexcodec.cpp
    vendor/meshoptimizer/src/meshletcodec.cpp
    vendor/meshoptimizer/src/vertexcodec.cpp
    vendor/meshoptimizer/src/vertexfilter.cpp
)
target_include_directories(sage_meshopt_dec PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/vendor/meshoptimizer/src>)
target_compile_features(sage_meshopt_dec PRIVATE cxx_std_11)
set_target_properties(sage_meshopt_dec PROPERTIES CXX_EXTENSIONS OFF)
sage_apply_cxx_portability(sage_meshopt_dec)

add_library(sage_material STATIC src/sage_material.c)
target_include_directories(sage_material
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/vendor/xxhash
)
target_compile_features(sage_material PUBLIC c_std_99)
set_target_properties(sage_material PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_material PUBLIC sage_platform sage_ecs)

add_library(sage_asset STATIC src/sage_asset.c src/sage_scene_io.c src/sage_schema_editor.c src/sage_schema_reflect.c)
target_include_directories(sage_asset
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/vendor/xxhash
        ${CMAKE_CURRENT_SOURCE_DIR}/vendor/qoa
)
target_compile_features(sage_asset PUBLIC c_std_99)
set_target_properties(sage_asset PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_asset PUBLIC sage_material sage_platform PRIVATE sage_lz4 sage_zstd_dec sage_meshopt_dec)

add_library(sage_sky STATIC src/sage_sky.c)
target_include_directories(sage_sky PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_sky PUBLIC c_std_99)
set_target_properties(sage_sky PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_sky PUBLIC sage_field sage_asset sage_audio sage_ecs)

add_library(sage_render3d STATIC src/sage_render3d.c src/sage_r3d_quality.c src/sage_r3d_temporal.c src/sage_r3d_cinematic.c)
target_include_directories(sage_render3d PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_render3d PUBLIC c_std_99)
set_target_properties(sage_render3d PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_render3d PUBLIC sage_field sage_material sage_sky sage_asset sage_gpu sage_phys sage_ecs)

add_library(sage_vehicle STATIC src/sage_vehicle.c)
target_include_directories(sage_vehicle PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_vehicle PUBLIC c_std_99)
set_target_properties(sage_vehicle PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_vehicle PUBLIC sage_render3d sage_sky sage_phys sage_audio sage_platform sage_ecs)

add_library(sage_anim STATIC src/sage_anim.c src/sage_ragdoll.c)
target_include_directories(sage_anim PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_anim PUBLIC c_std_99)
set_target_properties(sage_anim PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_anim PUBLIC sage_render3d sage_phys sage_platform sage_ecs)

add_library(sage_radio STATIC src/sage_radio.c)
target_include_directories(sage_radio PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_radio PUBLIC c_std_99)
set_target_properties(sage_radio PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_radio PUBLIC sage_audio sage_sky sage_asset sage_platform PRIVATE miniaudio)

add_library(sage_rt STATIC
    src/sage_rt.c
    src/sage_denoise.c
    src/sage_rt_vk_hw.c
    src/sage_rt_cuda.c
    src/sage_denoise_npu.c
)
target_include_directories(sage_rt PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_rt PUBLIC c_std_99)
set_target_properties(sage_rt PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_rt PUBLIC sage_render3d sage_asset sage_gpu sage_jobs sage_platform sage_ecs)

# M24 Baked Probe GI & Local Reflection Probes (SAGEPRB1)
add_library(sage_probe STATIC src/sage_probe.c)
target_include_directories(sage_probe PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_probe PUBLIC c_std_99)
set_target_properties(sage_probe PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_probe PUBLIC sage_rt sage_material sage_asset sage_jobs sage_platform)

# Optional Apple Silicon Metal 3 Hardware RT host plugin (stubbed on non-Apple/KUMO)
if(APPLE AND NOT CMAKE_CROSSCOMPILING)
    enable_language(OBJCXX)
    add_library(sage_rt_metal STATIC src/sage_rt_metal.mm)
    target_include_directories(sage_rt_metal PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
    # Single source of truth: shaders/sage_rt_metal.metal (also packed as shaders/rt_metal.msl)
    # is embedded verbatim into the plugin as a raw string, so the two can never drift.
    set(SAGE_RT_METAL_SHADER "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_rt_metal.metal")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${SAGE_RT_METAL_SHADER}")
    file(READ "${SAGE_RT_METAL_SHADER}" SAGE_RT_METAL_SOURCE)
    string(FIND "${SAGE_RT_METAL_SOURCE}" ")MSL\"" _sage_msl_delim)
    if(NOT _sage_msl_delim EQUAL -1)
        message(FATAL_ERROR "sage_rt_metal.metal must not contain the raw-string delimiter )MSL\"")
    endif()
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/sage_rt_metal_source.h.tmp"
         "/* Generated from shaders/sage_rt_metal.metal by CMake. Do not edit. */\n"
         "static const char* kEmbeddedMetalRtSource = R\"MSL(${SAGE_RT_METAL_SOURCE})MSL\";\n")
    configure_file("${CMAKE_CURRENT_BINARY_DIR}/generated/sage_rt_metal_source.h.tmp"
                   "${CMAKE_CURRENT_BINARY_DIR}/generated/sage_rt_metal_source.h" COPYONLY)
    target_include_directories(sage_rt_metal PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
    target_compile_options(sage_rt_metal PRIVATE -fobjc-arc -fno-exceptions -fno-rtti)
    target_link_libraries(sage_rt_metal PUBLIC sage_rt "-framework Metal" "-framework Foundation")
else()
    add_library(sage_rt_metal STATIC src/sage_rt_metal_stub.c)
    target_include_directories(sage_rt_metal PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
    target_compile_features(sage_rt_metal PUBLIC c_std_99)
    set_target_properties(sage_rt_metal PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(sage_rt_metal PUBLIC sage_rt)
endif()

add_library(sage_stream STATIC src/sage_stream.c src/sage_terrain.c)
target_include_directories(sage_stream PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_stream PUBLIC c_std_99)
set_target_properties(sage_stream PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_stream PUBLIC sage_swe sage_rt sage_probe sage_render3d sage_asset sage_phys sage_jobs sage_platform sage_ecs)

add_library(sage_ai STATIC src/sage_nav.c src/sage_ai.c)
target_include_directories(sage_ai PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_ai PUBLIC c_std_99)
set_target_properties(sage_ai PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_ai PUBLIC sage_stream sage_sky sage_render3d sage_phys sage_platform sage_ecs)

add_library(sage_script STATIC src/sage_script.c)
target_include_directories(sage_script
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vendor/xxhash
)
target_compile_features(sage_script PUBLIC c_std_99)
set_target_properties(sage_script PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_script PUBLIC sage_platform sage_ecs)

# ---------------------------------------------------------------------------
# M36 / Waka: Luau-based gameplay scripting runtime (waka_rt) + host tools
# ---------------------------------------------------------------------------
# Runtime targets (Luau.Common, Luau.VM, waka_rt) obey DR-W-0016:
#   -fno-exceptions -fno-rtti, LUA_USE_LONGJMP=1, -ffp-contract=off.
# Desktop host-only targets (Luau.Analysis/Compiler, sage_waka_shared, fude)
#   build only when NOT CMAKE_CROSSCOMPILING behind C99 exception guards.
set(LUAU_BUILD_CLI OFF CACHE BOOL "" FORCE)
set(LUAU_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LUAU_BUILD_WEB OFF CACHE BOOL "" FORCE)
set(LUAU_WERROR OFF CACHE BOOL "" FORCE)
set(LUAU_EXTERN_C ON CACHE BOOL "" FORCE)
add_subdirectory(vendor/waka/vendor/luau EXCLUDE_FROM_ALL)
set_property(TARGET Luau.VM PROPERTY INTERFACE_COMPILE_DEFINITIONS
    "LUA_USE_LONGJMP=1"
    "LUA_API=$<IF:$<COMPILE_LANGUAGE:CXX>,extern \"C\",extern>")
foreach(_luau_rt Luau.VM Luau.Common)
    target_compile_definitions(${_luau_rt} PRIVATE LUA_USE_LONGJMP=1)
    if(NOT MSVC)
        target_compile_options(${_luau_rt} PRIVATE -fno-exceptions -fno-rtti -ffp-contract=off)
    else()
        target_compile_options(${_luau_rt} PRIVATE /GR- /EHs-c-)
    endif()
    get_target_property(_luau_inc ${_luau_rt} INTERFACE_INCLUDE_DIRECTORIES)
    if(_luau_inc)
        set(_luau_wrapped "")
        foreach(_d IN LISTS _luau_inc)
            list(APPEND _luau_wrapped "$<BUILD_INTERFACE:${_d}>")
        endforeach()
        set_target_properties(${_luau_rt} PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "${_luau_wrapped}")
    endif()
endforeach()

add_library(waka_rt STATIC
    vendor/waka/runtime/vm.c
    vendor/waka/runtime/component.c
    vendor/waka/runtime/transaction.c
    vendor/waka/runtime/container.c
    vendor/waka/runtime/pack.c
    vendor/waka/runtime/sha256.c
)
target_include_directories(waka_rt
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/vendor/waka/include>
)
target_compile_features(waka_rt PUBLIC c_std_11)
set_target_properties(waka_rt PROPERTIES C_EXTENSIONS OFF)
if(NOT MSVC)
    target_compile_options(waka_rt PRIVATE -ffp-contract=off)
endif()
target_link_libraries(waka_rt PRIVATE Luau.VM)

if(NOT CMAKE_CROSSCOMPILING)
    foreach(_luau_host Luau.Ast Luau.Bytecode Luau.Compiler Luau.Config Luau.Analysis)
        if(NOT MSVC)
            target_compile_options(${_luau_host} PRIVATE -fexceptions -fno-rtti -ffp-contract=off)
        endif()
    endforeach()
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 20)
        target_compile_options(Luau.Analysis PRIVATE -Wno-unused-but-set-variable)
    endif()

    add_library(sage_waka_shared SHARED
        vendor/waka/host/services.cpp
        vendor/waka/host/assets_digest.cpp
        vendor/waka/query/query.cpp
        vendor/waka/query/dialect.cpp
        vendor/waka/bind/wakabind.cpp
    )
    set_target_properties(sage_waka_shared PROPERTIES
        OUTPUT_NAME sage_waka_shared
        CXX_STANDARD 17
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
        CXX_VISIBILITY_PRESET hidden
        C_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        INSTALL_RPATH "@loader_path"
        BUILD_WITH_INSTALL_RPATH ON
    )
    target_include_directories(sage_waka_shared
        PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/vendor/waka/include>
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vendor/waka/host
    )
    if(NOT MSVC)
        target_compile_options(sage_waka_shared PRIVATE -fexceptions -fno-rtti -ffp-contract=off)
    endif()
    target_link_libraries(sage_waka_shared PRIVATE Luau.Analysis Luau.Compiler waka_rt)
    if(APPLE)
        target_link_options(sage_waka_shared PRIVATE
            -Wl,-exported_symbol,_waka_host_compile
            -Wl,-exported_symbol,_waka_host_analyze
            -Wl,-exported_symbol,_waka_host_free
            -Wl,-exported_symbol,_waka_query_create
            -Wl,-exported_symbol,_waka_query_add_alias
            -Wl,-exported_symbol,_waka_query_destroy
            -Wl,-exported_symbol,_waka_query_check
            -Wl,-exported_symbol,_waka_query_build
            -Wl,-exported_symbol,_waka_bind_generate
            -Wl,-exported_symbol,_waka_bind_output_free
            -Wl,-exported_symbol,_waka_assets_generate_digest
            -Wl,-exported_symbol,_waka_assets_output_free)
    elseif(UNIX)
        set_target_properties(sage_waka_shared PROPERTIES INSTALL_RPATH "\$ORIGIN")
        target_link_options(sage_waka_shared PRIVATE
            "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/vendor/waka/host/exports.map")
        set_property(TARGET sage_waka_shared APPEND PROPERTY LINK_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/vendor/waka/host/exports.map")
    endif()

    add_executable(fude vendor/waka/fude/main.cpp)
    set_target_properties(fude PROPERTIES
        CXX_STANDARD 17
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
        INSTALL_RPATH "@executable_path/../lib"
    )
    if(NOT MSVC)
        target_compile_options(fude PRIVATE -fexceptions -fno-rtti -ffp-contract=off)
    endif()
    target_link_libraries(fude PRIVATE sage_waka_shared waka_rt)

    add_executable(waka-lsp vendor/waka/tools/waka_lsp.cpp)
    set_target_properties(waka-lsp PROPERTIES
        CXX_STANDARD 17
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
        INSTALL_RPATH "@executable_path/../lib"
    )
    if(NOT MSVC)
        target_compile_options(waka-lsp PRIVATE -fexceptions -fno-rtti -ffp-contract=off)
    endif()
    target_link_libraries(waka-lsp PRIVATE sage_waka_shared waka_rt)
    if(UNIX AND NOT APPLE)
        set_target_properties(fude waka-lsp PROPERTIES INSTALL_RPATH "\$ORIGIN/../lib")
    endif()
endif()

add_library(sage_ui STATIC src/sage_ui.c)
target_include_directories(sage_ui PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_ui PUBLIC c_std_99)
set_target_properties(sage_ui PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_ui PUBLIC sage_asset sage_gpu sage_platform sage_ecs)

# ---------------------------------------------------------------------------
# M36 / W2 + W3 + W4 + W6: First-party Waka bindings codegen & sage_waka runtime
# ---------------------------------------------------------------------------
set(SAGE_WAKA_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/waka")
set(SAGE_WAKA_GEN_THUNKS "${SAGE_WAKA_GEN_DIR}/sage_thunks.c")
set(SAGE_WAKA_GEN_CONFORMANCE "${SAGE_WAKA_GEN_DIR}/sage_conformance.c")
set(SAGE_WAKA_GEN_DIGEST "${SAGE_WAKA_GEN_DIR}/sage.digest.waka")
set(SAGE_WAKA_GEN_SYMBOLS "${SAGE_WAKA_GEN_DIR}/sage.symbols.json")
file(GLOB SAGE_WAKA_BINDING_FILES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/bindings/*.wakabind")
list(SORT SAGE_WAKA_BINDING_FILES)

set(SAGE_FUDE_EXECUTABLE "" CACHE FILEPATH "Optional host fude executable for cross-compilation")
if(TARGET fude)
    set(_sage_fude_cmd "$<TARGET_FILE:fude>")
    set(_sage_fude_dep fude)
elseif(SAGE_FUDE_EXECUTABLE)
    set(_sage_fude_cmd "${SAGE_FUDE_EXECUTABLE}")
    set(_sage_fude_dep "${SAGE_FUDE_EXECUTABLE}")
else()
    set(_sage_fude_cmd "")
    set(_sage_fude_dep "")
endif()

if(_sage_fude_cmd)
    add_custom_command(
        OUTPUT
            "${SAGE_WAKA_GEN_THUNKS}"
            "${SAGE_WAKA_GEN_CONFORMANCE}"
            "${SAGE_WAKA_GEN_DIGEST}"
            "${SAGE_WAKA_GEN_SYMBOLS}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${SAGE_WAKA_GEN_DIR}"
        COMMAND "${_sage_fude_cmd}" bind ${SAGE_WAKA_BINDING_FILES}
            --out-thunks "${SAGE_WAKA_GEN_THUNKS}"
            --out-conformance "${SAGE_WAKA_GEN_CONFORMANCE}"
            --out-digest "${SAGE_WAKA_GEN_DIGEST}"
            --out-symbols "${SAGE_WAKA_GEN_SYMBOLS}"
        DEPENDS ${_sage_fude_dep} ${SAGE_WAKA_BINDING_FILES}
        COMMENT "Generating SAGE first-party Waka bindings via fude bind"
    )
    add_custom_target(sage_waka_digests ALL
        DEPENDS "${SAGE_WAKA_GEN_DIGEST}" "${SAGE_WAKA_GEN_SYMBOLS}")

    add_library(sage_waka STATIC
        src/sage_waka.c
        "${SAGE_WAKA_GEN_THUNKS}"
        "${SAGE_WAKA_GEN_CONFORMANCE}"
    )
    target_include_directories(sage_waka
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/bindings
            ${CMAKE_CURRENT_SOURCE_DIR}/vendor/waka/include
    )
    target_compile_features(sage_waka PUBLIC c_std_99)
    set_target_properties(sage_waka PROPERTIES C_EXTENSIONS OFF)
    if(NOT MSVC)
        set_source_files_properties(
            "${SAGE_WAKA_GEN_THUNKS}"
            "${SAGE_WAKA_GEN_CONFORMANCE}"
            PROPERTIES COMPILE_OPTIONS "-Wall;-Werror;-ffp-contract=off"
        )
        target_compile_options(sage_waka PRIVATE -ffp-contract=off)
    endif()
    target_link_libraries(sage_waka
        PUBLIC sage_asset sage_audio sage_phys sage_ui sage_profile sage_platform sage_ecs
        PRIVATE waka_rt
    )
endif()

# The catalog is generated by the same parser as the compiled binding thunks.
# It is also checked into docs/reference for language implementers without a build.
if(NOT CMAKE_CROSSCOMPILING)
    find_package(Python3 COMPONENTS Interpreter QUIET)
endif()
if(TARGET sage_waka_digests AND Python3_Interpreter_FOUND AND NOT CMAKE_CROSSCOMPILING)
    set(SAGE_BINDING_CATALOG "${SAGE_WAKA_GEN_DIR}/SAGE_BINDINGS.json")
    set(SAGE_BINDING_REFERENCE "${SAGE_WAKA_GEN_DIR}/SAGE_BINDINGS.md")
    set(SAGE_ODIN_BINDINGS "${SAGE_WAKA_GEN_DIR}/sage.odin")
    add_custom_command(OUTPUT "${SAGE_BINDING_CATALOG}" "${SAGE_BINDING_REFERENCE}" "${SAGE_ODIN_BINDINGS}"
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tools/sage_bindings.py"
            "${SAGE_WAKA_GEN_SYMBOLS}" --json "${SAGE_BINDING_CATALOG}" --markdown "${SAGE_BINDING_REFERENCE}"
            --odin "${SAGE_ODIN_BINDINGS}"
        DEPENDS sage_waka_digests "${SAGE_WAKA_GEN_SYMBOLS}" tools/sage_bindings.py
        COMMENT "Publishing the SAGE language-neutral scripting catalog")
    add_custom_target(sage_scripting_docs ALL DEPENDS "${SAGE_BINDING_CATALOG}" "${SAGE_BINDING_REFERENCE}" "${SAGE_ODIN_BINDINGS}")
    if(SAGE_BUILD_TESTS)
        add_test(NAME sage_m36_binding_reference COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/sage_bindings.py" "${SAGE_WAKA_GEN_SYMBOLS}"
            --json "${CMAKE_CURRENT_SOURCE_DIR}/docs/reference/SAGE_BINDINGS.json"
            --markdown "${CMAKE_CURRENT_SOURCE_DIR}/docs/reference/SAGE_BINDINGS.md"
            --odin "${CMAKE_CURRENT_SOURCE_DIR}/bindings/odin/sage.odin" --check)
        add_executable(sage_m36_runner tests/sage_m36_runner.c)
        target_compile_features(sage_m36_runner PRIVATE c_std_99)
        target_link_libraries(sage_m36_runner PRIVATE sage_waka)
        add_test(NAME sage_m36_graph_test COMMAND "${CMAKE_COMMAND}" -E env
            "SAGE_FUDE=$<TARGET_FILE:fude>" "SAGE_M36_RUNNER=$<TARGET_FILE:sage_m36_runner>"
            "SAGE_DIGEST=${SAGE_WAKA_GEN_DIGEST}" "SAGE_SYMBOLS=${SAGE_WAKA_GEN_SYMBOLS}"
            "${Python3_EXECUTABLE}" -B -m unittest discover -s "${CMAKE_CURRENT_SOURCE_DIR}/tests" -p test_sage_graph.py)
        set_tests_properties(sage_m36_graph_test PROPERTIES TIMEOUT 120)
        find_program(SAGE_ODIN_EXECUTABLE NAMES odin DOC "Optional Odin compiler for native ABI qualification")
        if(SAGE_ODIN_EXECUTABLE)
            add_library(sage_m36_odin_fixture SHARED tests/sage_m36_odin_fixture.c)
            target_include_directories(sage_m36_odin_fixture PRIVATE bindings vendor/waka/include)
            target_link_libraries(sage_m36_odin_fixture PRIVATE sage_waka)
            set(_sage_odin_env "SAGE_ODIN=${SAGE_ODIN_EXECUTABLE}" "SAGE_ODIN_FIXTURE=$<TARGET_FILE:sage_m36_odin_fixture>")
        else()
            set(_sage_odin_env "SAGE_ODIN=" "SAGE_ODIN_FIXTURE=")
        endif()
        add_test(NAME sage_m36_odin_test COMMAND "${CMAKE_COMMAND}" -E env ${_sage_odin_env}
            "${Python3_EXECUTABLE}" -B -m unittest discover -s "${CMAKE_CURRENT_SOURCE_DIR}/tests" -p test_sage_odin.py)
        set_tests_properties(sage_m36_odin_test PROPERTIES TIMEOUT 120)
    endif()
endif()

# ---------------------------------------------------------------------------
# M37 / MarbleCourse slice: SAGE 3D gameplay host core + S3 scene cooker
# ---------------------------------------------------------------------------
if(TARGET sage_waka)
    add_library(sage_host3d STATIC src/sage_host3d.c)
    target_include_directories(sage_host3d
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )
    target_compile_features(sage_host3d PUBLIC c_std_99)
    set_target_properties(sage_host3d PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(sage_host3d
        PUBLIC sage_asset sage_ecs sage_phys sage_platform sage_waka
    )
endif()

if(NOT CMAKE_CROSSCOMPILING)
    add_executable(sage_scene_cook tools/sage_scene_cook.cpp)
    target_compile_features(sage_scene_cook PRIVATE cxx_std_17)
    set_target_properties(sage_scene_cook PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_scene_cook)
    target_link_libraries(sage_scene_cook PRIVATE sage_asset sage_ecs sage_platform)
endif()

# ---------------------------------------------------------------------------
# M20.5: optional Vibrant (.vbr / VBR1) tier-3 cinematic volume backend.
#
# Apache-2.0 sibling snapshot in vendor/vibrant (override -DSAGE_VIBRANT_DIR=...).
# The C99 public boundary never sees Vulkan or C++ types; vibrant::vk is gated
# to desktop Vulkan 1.2+/MoltenVK builds. KUMO (aarch64-unknown-kumo), OpenGL and
# CPU Ink builds compile src/sage_volume_vibrant_stub.c instead and .vbr opens
# report unavailable so playback stays on SAGEVDB1 with zero broken symbols.
# ---------------------------------------------------------------------------
option(SAGE_ENABLE_VIBRANT "Build the Apache-2.0 Vibrant .vbr tier-3 volume backend (Vulkan 1.2+)" ON)
if(SAGE_ENABLE_VIBRANT AND CMAKE_CROSSCOMPILING)
    message(STATUS "Vibrant: disabled for cross-compiling builds (SAGEVDB1 fallback)")
    set(SAGE_ENABLE_VIBRANT OFF)
endif()
if(SAGE_ENABLE_VIBRANT)
    find_package(Vulkan QUIET)
    if(NOT Vulkan_FOUND)
        message(STATUS "Vibrant: Vulkan loader not found; building the SAGEVDB1 fallback stub")
        set(SAGE_ENABLE_VIBRANT OFF)
    endif()
endif()
if(SAGE_ENABLE_VIBRANT)
    set(SAGE_VIBRANT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/vibrant"
        CACHE PATH "Vibrant (Apache-2.0) source directory for the .vbr tier-3 backend")
    add_library(sage_vibrant_runtime STATIC
        src/sage_volume_vibrant.cpp
        ${SAGE_VIBRANT_DIR}/core/src/haar.cpp
        ${SAGE_VIBRANT_DIR}/core/src/quantize.cpp
        ${SAGE_VIBRANT_DIR}/core/src/slot_cache.cpp
        ${SAGE_VIBRANT_DIR}/vk/src/context.cpp
        ${SAGE_VIBRANT_DIR}/vk/src/atlas.cpp
        ${SAGE_VIBRANT_DIR}/vk/src/haar_decoder.cpp
        ${SAGE_VIBRANT_DIR}/vk/src/streamer.cpp
        ${SAGE_VIBRANT_DIR}/vk/src/renderer.cpp
    )
    target_include_directories(sage_vibrant_runtime
        PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
                ${SAGE_VIBRANT_DIR}/core/include
                ${SAGE_VIBRANT_DIR}/vk/include
                ${SAGE_VIBRANT_DIR}/external/pnanovdb)
    target_compile_features(sage_vibrant_runtime PRIVATE cxx_std_20)
    set_target_properties(sage_vibrant_runtime PROPERTIES CXX_EXTENSIONS OFF)
    target_compile_definitions(sage_vibrant_runtime PRIVATE
        VIBRANT_EMBEDDED_ONLY=1
        VIBRANT_SHADER_DIR="")
    sage_apply_cxx_portability(sage_vibrant_runtime)
    target_link_libraries(sage_vibrant_runtime PUBLIC Vulkan::Vulkan PRIVATE sage_gpu)
    message(STATUS "Vibrant: .vbr tier-3 backend enabled (${SAGE_VIBRANT_DIR})")
endif()

add_library(sage_volume STATIC src/sage_volume.c)
target_include_directories(sage_volume PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include> PRIVATE vendor/xxhash ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(sage_volume PUBLIC c_std_99)
set_target_properties(sage_volume PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_volume PUBLIC sage_field sage_asset sage_platform PRIVATE sage_lz4)
if(SAGE_ENABLE_VIBRANT)
    target_link_libraries(sage_volume PUBLIC sage_vibrant_runtime)
else()
    target_sources(sage_volume PRIVATE src/sage_volume_vibrant_stub.c)
endif()

add_library(sage_fluid STATIC src/sage_fluid.c src/sage_fluid_vk.c src/sage_fluid_gas.c
    src/sage_fluid_flip.c)
target_include_directories(sage_fluid PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_fluid PUBLIC c_std_99)
set_target_properties(sage_fluid PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_fluid PUBLIC sage_field sage_jobs sage_material sage_phys sage_sky sage_pressure)

add_library(sage_fluid_render STATIC src/sage_fluid_render.c)
target_include_directories(sage_fluid_render PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_fluid_render PUBLIC c_std_99)
set_target_properties(sage_fluid_render PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_fluid_render PUBLIC sage_fluid sage_volume sage_gpu sage_material)

# M26: incompressible flow CPU reference (staggered MAC, Chorin projection).
add_library(sage_pressure STATIC src/sage_pressure.c)
target_include_directories(sage_pressure PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_pressure PUBLIC c_std_99)
set_target_properties(sage_pressure PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_pressure PUBLIC sage_platform sage_gpu)

add_library(sage_flow STATIC src/sage_flow.c)
target_include_directories(sage_flow PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_flow PUBLIC c_std_99)
set_target_properties(sage_flow PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_flow PUBLIC sage_field sage_platform sage_pressure)

# M29: conservative tiled shallow water; portable C99, no graphics dependency.
add_library(sage_swe STATIC src/sage_swe.c)
target_include_directories(sage_swe PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_swe PUBLIC c_std_99)
set_target_properties(sage_swe PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_swe PUBLIC sage_ecs)

target_link_libraries(sage_phys PUBLIC sage_field)

# M30 shared field kernels and versioned CPU/Vulkan distance construction.
add_library(sage_field STATIC src/sage_field.c)
target_include_directories(sage_field PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_field PUBLIC c_std_99)
set_target_properties(sage_field PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_field PUBLIC sage_ecs)
add_library(sage_distance STATIC src/sage_distance.c)
target_include_directories(sage_distance PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_distance PUBLIC c_std_99)
set_target_properties(sage_distance PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_distance PUBLIC sage_field sage_gpu)

add_library(sage_seq STATIC src/sage_seq.c)
target_include_directories(sage_seq
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vendor/xxhash
)
target_compile_features(sage_seq PUBLIC c_std_99)
set_target_properties(sage_seq PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_seq PUBLIC sage_volume sage_script sage_render3d sage_sky sage_audio sage_asset sage_platform sage_ecs)

add_library(sage_vfx STATIC src/sage_vfx.c)
target_include_directories(sage_vfx PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_vfx PUBLIC c_std_99)
set_target_properties(sage_vfx PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_vfx PUBLIC sage_swe sage_render3d sage_sky sage_phys sage_asset sage_gpu sage_platform sage_ecs)

# S5: play-in-editor deterministic timeline scrubbing (keyframe + input ring).
add_library(sage_replay STATIC src/sage_replay.c)
target_include_directories(sage_replay PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_replay PUBLIC c_std_99)
set_target_properties(sage_replay PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_replay PUBLIC sage_seq sage_script sage_sky sage_phys sage_platform sage_ecs)

# S6: permissive standalone player boot seam (runtime-core only, KUMO safe).
add_library(sage_player_main STATIC src/sage_player_main.c)
target_include_directories(sage_player_main PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_compile_features(sage_player_main PUBLIC c_std_99)
set_target_properties(sage_player_main PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_player_main PUBLIC sage_asset sage_script sage_renderer sage_phys sage_platform sage_ecs)
if(TARGET sage_waka)
    target_compile_definitions(sage_player_main PRIVATE SAGE_PLAYER_WITH_WAKA=1)
    target_link_libraries(sage_player_main PUBLIC sage_waka)
endif()

# ---------------------------------------------------------------------------
# Offline asset compiler & .sagepack archive builder (host tool)
# ---------------------------------------------------------------------------
if(NOT CMAKE_CROSSCOMPILING)
    add_library(sage_lz4_hc STATIC vendor/lz4/lz4hc.c)
    target_include_directories(sage_lz4_hc PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/vendor/lz4>)
    target_compile_features(sage_lz4_hc PUBLIC c_std_99)
    target_link_libraries(sage_lz4_hc PUBLIC sage_lz4)

    # Isolated host-only Zstd codec (localizes internal ZSTD/FSE/HUF symbols so
    # libsage_pack links cleanly alongside runtime libsage_asset / libsage_zstd_dec)
    add_library(sage_zstd_host_obj OBJECT tools/sage_zstd_host.c)
    target_include_directories(sage_zstd_host_obj PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vendor/zstd)
    target_compile_features(sage_zstd_host_obj PRIVATE c_std_99)
    set_target_properties(sage_zstd_host_obj PROPERTIES POSITION_INDEPENDENT_CODE ON)

    if(APPLE)
        set(SAGE_ZSTD_HOST_OBJ "${CMAKE_CURRENT_BINARY_DIR}/sage_zstd_host_isolated.o")
        add_custom_command(
            OUTPUT "${SAGE_ZSTD_HOST_OBJ}"
            COMMAND "${CMAKE_LINKER}" -r
                -exported_symbol _sage_zstd_host_compress_bound
                -exported_symbol _sage_zstd_host_compress
                -exported_symbol _sage_zstd_host_decompress
                -exported_symbol _sage_zstd_host_is_error
                $<TARGET_OBJECTS:sage_zstd_host_obj>
                -o "${SAGE_ZSTD_HOST_OBJ}"
            DEPENDS sage_zstd_host_obj
            COMMENT "Localizing host Zstd codec symbols for collision-free libsage_pack"
        )
        add_library(sage_zstd_host STATIC "${SAGE_ZSTD_HOST_OBJ}")
        set_target_properties(sage_zstd_host PROPERTIES LINKER_LANGUAGE C)
    elseif(UNIX)
        find_program(SAGE_OBJCOPY_BIN objcopy)
        if(SAGE_OBJCOPY_BIN)
            set(SAGE_ZSTD_HOST_OBJ "${CMAKE_CURRENT_BINARY_DIR}/sage_zstd_host_isolated.o")
            add_custom_command(
                OUTPUT "${SAGE_ZSTD_HOST_OBJ}"
                COMMAND "${SAGE_OBJCOPY_BIN}"
                    --keep-global-symbol=sage_zstd_host_compress_bound
                    --keep-global-symbol=sage_zstd_host_compress
                    --keep-global-symbol=sage_zstd_host_decompress
                    --keep-global-symbol=sage_zstd_host_is_error
                    $<TARGET_OBJECTS:sage_zstd_host_obj>
                    "${SAGE_ZSTD_HOST_OBJ}"
                DEPENDS sage_zstd_host_obj
                COMMENT "Localizing host Zstd codec symbols for collision-free libsage_pack"
            )
            add_library(sage_zstd_host STATIC "${SAGE_ZSTD_HOST_OBJ}")
            set_target_properties(sage_zstd_host PROPERTIES LINKER_LANGUAGE C)
        else()
            add_library(sage_zstd_host STATIC $<TARGET_OBJECTS:sage_zstd_host_obj>)
            set_target_properties(sage_zstd_host PROPERTIES LINKER_LANGUAGE C)
        endif()
    else()
        add_library(sage_zstd_host STATIC $<TARGET_OBJECTS:sage_zstd_host_obj>)
        set_target_properties(sage_zstd_host PROPERTIES LINKER_LANGUAGE C)
    endif()

    # Deduplicated meshoptimizer encoder target (strictly disjoint from runtime sage_meshopt_dec)
    file(GLOB SAGE_MESHOPT_ENC_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/vendor/meshoptimizer/src/*.cpp")
    list(REMOVE_ITEM SAGE_MESHOPT_ENC_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/meshoptimizer/src/allocator.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/meshoptimizer/src/indexcodec.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/meshoptimizer/src/meshletcodec.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/meshoptimizer/src/vertexcodec.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/meshoptimizer/src/vertexfilter.cpp"
    )
    add_library(sage_meshopt_enc STATIC ${SAGE_MESHOPT_ENC_SOURCES})
    target_include_directories(sage_meshopt_enc PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/vendor/meshoptimizer/src>)
    target_compile_features(sage_meshopt_enc PRIVATE cxx_std_11)
    set_target_properties(sage_meshopt_enc PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_meshopt_enc)
    target_link_libraries(sage_meshopt_enc PUBLIC sage_meshopt_dec)

    add_library(sage_bc7enc STATIC
        vendor/bc7enc_rdo/bc7enc.cpp
        vendor/bc7enc_rdo/bc7decomp.cpp
        vendor/bc7enc_rdo/rgbcx.cpp
        vendor/bc7enc_rdo/rdo_bc_encoder.cpp
        vendor/bc7enc_rdo/ert.cpp
        vendor/bc7enc_rdo/utils.cpp
        vendor/bc7enc_rdo/lodepng.cpp
    )
    target_include_directories(sage_bc7enc PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/vendor/bc7enc_rdo>)
    target_compile_features(sage_bc7enc PRIVATE cxx_std_14)

    file(GLOB SAGE_ASTCENC_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/vendor/astc-encoder/Source/astcenc_*.cpp")
    add_library(sage_astcenc STATIC ${SAGE_ASTCENC_SOURCES})
    target_include_directories(sage_astcenc PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/vendor/astc-encoder/Source>)
    target_compile_features(sage_astcenc PRIVATE cxx_std_20)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64|ARM64)$")
        target_compile_definitions(sage_astcenc PRIVATE
            ASTCENC_NEON=1 ASTCENC_SSE=0 ASTCENC_AVX=0 ASTCENC_SVE=0 ASTCENC_POPCNT=0 ASTCENC_F16C=0)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
        target_compile_definitions(sage_astcenc PRIVATE
            ASTCENC_NEON=0 ASTCENC_SSE=41 ASTCENC_AVX=0 ASTCENC_SVE=0 ASTCENC_POPCNT=0 ASTCENC_F16C=0)
    else()
        target_compile_definitions(sage_astcenc PRIVATE
            ASTCENC_NEON=0 ASTCENC_SSE=0 ASTCENC_AVX=0 ASTCENC_SVE=0 ASTCENC_POPCNT=0 ASTCENC_F16C=0)
    endif()


    # SSE4.1 supernag
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
	    target_compile_options(sage_astcenc PRIVATE -msse4.1 -mpopcnt)
	    target_compile_options(sage_bc7enc PRIVATE -msse4.1 -mpopcnt)
    endif()


    # Embeddable host-only incremental build library (libsage_pack.a)
    add_library(sage_pack_lib STATIC src/sage_pack_lib.cpp src/sage_volume_pack.c)
    set_target_properties(sage_pack_lib PROPERTIES OUTPUT_NAME sage_pack)
    target_include_directories(sage_pack_lib
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/vendor/eshi
            ${CMAKE_CURRENT_SOURCE_DIR}/vendor/cgltf
            ${CMAKE_CURRENT_SOURCE_DIR}/vendor/xxhash
            ${CMAKE_CURRENT_SOURCE_DIR}/vendor/qoa
            ${CMAKE_CURRENT_SOURCE_DIR}/vendor/waka/include
    )
    target_compile_features(sage_pack_lib PRIVATE cxx_std_17)
    target_link_libraries(sage_pack_lib
        PUBLIC
            sage_asset
            sage_volume
            sage_platform
            sage_probe
        PRIVATE
            miniaudio
            sage_lz4_hc
            sage_zstd_host
            sage_meshopt_enc
            sage_bc7enc
            sage_astcenc
            sage_waka_shared
    )

    # Host-only rainforest baker: deterministic eshi rainforest.cpp (libsumi)
    # -> streamable SAGEPAK2 world. rainforest.cpp / libsumi / packing code
    # never enter runtime core archives (sage_boundary_check enforced).
    add_executable(sage_rainforest_bake tools/sage_rainforest_bake.cpp)
    target_compile_features(sage_rainforest_bake PRIVATE cxx_std_17)
    set_target_properties(sage_rainforest_bake PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_rainforest_bake)
    target_include_directories(sage_rainforest_bake PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/tools
        ${CMAKE_CURRENT_SOURCE_DIR}/vendor/eshi
        ${CMAKE_CURRENT_SOURCE_DIR}/vendor/libsumi/include
    )
    target_compile_definitions(sage_rainforest_bake PRIVATE
        SUMI_NO_IOSTREAM=1
        SAGE_RAINFOREST_AUDIO_DIR="${CMAKE_CURRENT_SOURCE_DIR}/resources/audio"
        SAGE_RAINFOREST_SHADER_DIR="${CMAKE_CURRENT_SOURCE_DIR}/shaders")
    target_link_libraries(sage_rainforest_bake PRIVATE sage_pack_lib sage_rt)

    # Baked explorable rainforest world (64 x 128 m cells, 1024 m region).
    set(SAGE_RAINFOREST_PACK_FILE "${CMAKE_CURRENT_BINARY_DIR}/rainforest.sagepack")
    file(GLOB SAGE_RAINFOREST_SHADER_DEPS
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_*"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sky_*")
    add_custom_command(
        OUTPUT "${SAGE_RAINFOREST_PACK_FILE}"
        COMMAND sage_rainforest_bake
            "--size=1024" "--cell-size=128"
            "--out=${SAGE_RAINFOREST_PACK_FILE}" "--budget"
        DEPENDS sage_rainforest_bake
            "${CMAKE_CURRENT_SOURCE_DIR}/vendor/eshi/examples/rainforest.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/sage_rainforest_field.h"
            ${SAGE_RAINFOREST_SHADER_DEPS}
        COMMENT "Baking rainforest.sagepack [SAGEPAK2] (deterministic rainforest, 64 streamed cells)"
        VERBATIM
    )
    add_custom_target(sage_rainforest_pack DEPENDS "${SAGE_RAINFOREST_PACK_FILE}")

    # S7: host-only authoring kernels (libsage_author.a). Desktop hosts only —
    # never linked into the KUMO runtime / sage_player / exported games.
    add_library(sage_author STATIC
        src/sage_author_mesh.c
        src/sage_author_sculpt.c
        src/sage_author_paint.c
        src/sage_author_vector.c
        src/sage_author_bake.c)
    target_include_directories(sage_author
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )
    target_compile_features(sage_author PUBLIC c_std_99)
    set_target_properties(sage_author PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(sage_author PUBLIC sage_jobs sage_ecs)

    # Thin CLI wrapper over libsage_pack
    add_executable(sage_pack tools/sage_pack.cpp)
    target_compile_features(sage_pack PRIVATE cxx_std_17)
    target_link_libraries(sage_pack PRIVATE sage_pack_lib)
    # The host cooker now carries Waka's shared digest/query host library.
    # Installed tools must resolve sibling SDK libraries after zip relocation.
    if(APPLE)
        set_target_properties(sage_pack PROPERTIES INSTALL_RPATH "@loader_path/../lib")
    elseif(UNIX)
        set_target_properties(sage_pack PROPERTIES INSTALL_RPATH "\$ORIGIN/../lib")
    endif()

    # Optional offline Amazon Lumberyard Bistro FBX/DDS -> SAGEBST1 baker (requires Assimp on host)
    find_path(SAGE_ASSIMP_INCLUDE_DIR assimp/Importer.hpp HINTS /opt/homebrew/include /usr/local/include)
    find_library(SAGE_ASSIMP_LIBRARY assimp HINTS /opt/homebrew/lib /usr/local/lib)
    if(SAGE_ASSIMP_INCLUDE_DIR AND SAGE_ASSIMP_LIBRARY)
        add_executable(sage_bistro_bake tools/sage_bistro_bake.cpp)
        target_include_directories(sage_bistro_bake PRIVATE
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
            ${SAGE_ASSIMP_INCLUDE_DIR}
        )
        target_compile_features(sage_bistro_bake PRIVATE cxx_std_17)
        target_link_libraries(sage_bistro_bake PRIVATE sage_material sage_lz4_hc sage_meshopt_enc ${SAGE_ASSIMP_LIBRARY})
    endif()

    set(SAGE_SPRITES_SUBPACK_FILE "${CMAKE_CURRENT_BINARY_DIR}/sprites.sagepack")
    add_custom_command(
        OUTPUT "${SAGE_SPRITES_SUBPACK_FILE}"
        COMMAND sage_pack
            --output "${SAGE_SPRITES_SUBPACK_FILE}"
            --texture textures/spritesheet "${CMAKE_CURRENT_SOURCE_DIR}/resources/cursor/spritesheet.png"
            --texture textures/cheese "${CMAKE_CURRENT_SOURCE_DIR}/resources/image/cheese-001.png"
            --texture textures/neko "${CMAKE_CURRENT_SOURCE_DIR}/resources/image/neko-001.png"
            --blob sprites/cursor.json "${CMAKE_CURRENT_SOURCE_DIR}/resources/cursor/spritesheet.json"
        DEPENDS
            sage_pack
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/cursor/spritesheet.png"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/cursor/spritesheet.json"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/image/cheese-001.png"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/image/neko-001.png"
        COMMENT "Packing nested sprites.sagepack (SAGETEX1 real ASTC 4x4 + BC7 + RGBA8 mip-tail)"
        VERBATIM
    )

    set(SAGE_CELL00_SUBPACK_FILE "${CMAKE_CURRENT_BINARY_DIR}/cell_0_0.sagepack")
    add_custom_command(
        OUTPUT "${SAGE_CELL00_SUBPACK_FILE}"
        COMMAND sage_pack
            --output "${SAGE_CELL00_SUBPACK_FILE}"
            --texture textures/terrain_splat "${CMAKE_CURRENT_SOURCE_DIR}/resources/image/terrain_splat.png"
            --texture textures/spot "${CMAKE_CURRENT_SOURCE_DIR}/resources/models/spot/spot_texture.png"
            --mesh meshes/cell00_prop "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/cube.gltf"
        DEPENDS
            sage_pack
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/image/terrain_splat.png"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/cube.gltf"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/pbr_showcase.gltf"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/models/suzanne/suzanne.obj"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/torus.gltf"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/hollow_bowl.gltf"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/chain_link.gltf"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/l_bracket.gltf"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/materials/demo_materials.mat.ini"
        COMMENT "Packing nested cell_0_0.sagepack (ASTC 4x4 terrain splat + SAGEMSH2 cell LODs)"
        VERBATIM
    )

    set(SAGE_DEMO_COLLIDER_ARGS "")
    if(SAGE_PHYSICS_BACKEND_UPPER STREQUAL "JOLT")
        set(SAGE_DEMO_COLLIDER_ARGS
            --collider-mesh colliders/arena_cube "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/cube.gltf"
            --collider-hull colliders/arena_cube_hull "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/cube.gltf"
            --collider-dynamic colliders/suzanne_hulls "${CMAKE_CURRENT_SOURCE_DIR}/resources/models/suzanne/suzanne.obj" 16
            --collider-dynamic colliders/hollow_bowl_hulls "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/hollow_bowl.gltf" 16
            --collider-dynamic colliders/torus_hulls "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/torus.gltf" 16)
    endif()

    set(SAGE_DEMO_PACK_FILE "${CMAKE_CURRENT_BINARY_DIR}/demo.sagepack")
    add_custom_command(
        OUTPUT "${SAGE_DEMO_PACK_FILE}"
        COMMAND sage_pack
            --output "${SAGE_DEMO_PACK_FILE}"
            --shader shaders/pong.vert vert
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/kumo_pong.vert"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/kumo_pong.vert.glsl330"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/kumo_pong.vert.essl310"
            --shader shaders/pong.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/kumo_pong.frag"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/kumo_pong.frag.glsl330"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/kumo_pong.frag.essl310"
            --shader shaders/sprite.vert vert
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sprite.vert"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sprite.vert.glsl330"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sprite.vert.essl310"
            --shader shaders/sprite.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sprite.frag"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sprite.frag.glsl330"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sprite.frag.essl310"
            --shader shaders/r3d_shadow.vert vert
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_shadow.vert"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_shadow.vert.glsl330"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_shadow.vert.essl310"
            --shader shaders/r3d_shadow.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_shadow.frag"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_shadow.frag.glsl330"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_shadow.frag.essl310"
            --s2l shaders/r3d_pbr.vert vert
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_pbr.vert.s2l"
            --s2l shaders/r3d_pbr.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_pbr.frag.s2l"
            --s2l shaders/r3d_pbr_cutout.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_pbr.frag.s2l"
                "S2L_ALPHA_CUTOUT=1"
            --s2l shaders/r3d_pbr_trans.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_pbr.frag.s2l"
                "S2L_TRANSMISSION=1"
            --s2l shaders/r3d_pbr_sss_diff.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_pbr.frag.s2l"
                "S2L_SSS_DIFFUSE_ONLY=1"
            --s2l shaders/r3d_pbr_sss_spec.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_pbr.frag.s2l"
                "S2L_SSS_SPECULAR_ONLY=1"
            --s2l shaders/r3d_ssss.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_ssss.frag.s2l"
            --s2l shaders/r3d_taa.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_taa.frag.s2l"
            --s2l shaders/r3d_velocity.vert vert
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_velocity.vert.s2l"
            --s2l shaders/r3d_velocity.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_velocity.frag.s2l"
            --s2l shaders/r3d_dof.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_dof.frag.s2l"
            --s2l shaders/r3d_mblur.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_mblur.frag.s2l"
            --s2l shaders/r3d_blur.vert vert
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_blur.vert.s2l"
            --s2l shaders/r3d_blur.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_blur.frag.s2l"
            --shader shaders/r3d_depth.vert vert
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_depth.vert"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_depth.vert.glsl330"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_depth.vert.essl310"
            --shader shaders/r3d_debug.vert vert
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_debug.vert"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_debug.vert.glsl330"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_debug.vert.essl310"
            --shader shaders/r3d_debug.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_debug.frag"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_debug.frag.glsl330"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_debug.frag.essl310"
            --shader shaders/r3d_post.vert vert
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_post.vert"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_post.vert.glsl330"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_post.vert.essl310"
            --s2l shaders/r3d_post.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_post.frag.s2l"
            --shader shaders/sky_vol.vert vert
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sky_vol.vert"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sky_vol.vert.glsl330"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sky_vol.vert.essl310"
            --shader shaders/sky_vol.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sky_vol.frag"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sky_vol.frag.glsl330"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sky_vol.frag.essl310"
            --shader shaders/sky_comp.vert vert
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sky_comp.vert"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sky_comp.vert.glsl330"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sky_comp.vert.essl310"
            --shader shaders/sky_comp.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sky_comp.frag"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sky_comp.frag.glsl330"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sky_comp.frag.essl310"
            --shader shaders/rt_trace comp
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_rt_trace.comp"
                "-"
                "-"
            --shader shaders/rt_svgf comp
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_rt_svgf.comp"
                "-"
                "-"
            --shader shaders/ui.vert vert
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_ui.vert"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_ui.vert.glsl330"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_ui.vert.essl310"
            --shader shaders/ui.frag frag
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_ui.frag"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_ui.frag.glsl330"
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_ui.frag.essl310"
            --shader shaders/vfx_particles.comp comp
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_vfx_particles.comp"
                "-"
                "-"
            --shader shaders/rt_rayquery comp_rq
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_rt_rayquery.comp"
                "-"
                "-"
            --blob shaders/rt_metal.msl "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_rt_metal.metal"
            --texture textures/cloud_map "${CMAKE_CURRENT_SOURCE_DIR}/resources/image/cloud_map.png"
            --texture textures/terrain_splat "${CMAKE_CURRENT_SOURCE_DIR}/resources/image/terrain_splat.png"
            --subpack subpacks/sprites.sagepack "${SAGE_SPRITES_SUBPACK_FILE}"
            --subpack subpacks/cell_0_0.sagepack "${SAGE_CELL00_SUBPACK_FILE}"
            --mesh meshes/arena_cube "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/cube.gltf"
            --mesh meshes/pbr_showcase "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/pbr_showcase.gltf"
            --mesh meshes/suzanne "${CMAKE_CURRENT_SOURCE_DIR}/resources/models/suzanne/suzanne.obj"
            --mesh meshes/spot "${CMAKE_CURRENT_SOURCE_DIR}/resources/models/spot/spot_triangulated.obj"
            --mesh meshes/torus "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/torus.gltf"
            --mesh meshes/hollow_bowl "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/hollow_bowl.gltf"
            --mesh meshes/chain_link "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/chain_link.gltf"
            --mesh meshes/l_bracket "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/l_bracket.gltf"
            --material materials/demo_materials "${CMAKE_CURRENT_SOURCE_DIR}/resources/materials/demo_materials.mat.ini"
            --material materials/pbr_showcase "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/pbr_showcase.gltf"
            --bsdf-lut luts/bsdf_ggx_sheen
            --sss-lut luts/bssrdf_preintegrated
            --ibl ibl/studio procedural:studio
            ${SAGE_DEMO_COLLIDER_ARGS}
            --audio-bank audio/demo_bank
                "impact=${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/impact.wav"
                "munch=${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/munch.wav"
                "pounce=${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/pounce.wav"
                "wind=${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/wind_loop.wav"
                "rain=${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/rain_loop.wav"
                "thunder=${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/thunder.wav"
                "engine=${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/engine_loop.wav"
                "skid=${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/skid_loop.wav"
                "music_cruise=${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/music_cruise.wav"
                "music_pursuit=${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/music_pursuit.wav"
                "stinger_hit=${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/stinger_hit.wav"
                "beacon_loop=${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/beacon_loop.wav"
                "radio_synth_a=${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/radio_synth_a.wav"
                "radio_lofi_a=${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/radio_lofi_a.wav"
                "radio_ident=${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/radio_ident.wav"
                "radio_dj_day=${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/radio_dj_day.wav"
                "radio_dj_night=${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/radio_dj_night.wav"
                "radio_dj_storm=${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/radio_dj_storm.wav"
            --blob audio/stinger_raw "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/stinger_hit.wav"
            --schema config/demo_chase "${CMAKE_CURRENT_SOURCE_DIR}/resources/config/demo_chase.ini"
            --schema config/timecycle "${CMAKE_CURRENT_SOURCE_DIR}/resources/config/timecycle.ini"
            --schema config/radio "${CMAKE_CURRENT_SOURCE_DIR}/resources/config/radio.ini"
            --pong-scene scenes/pong
        COMMAND sage_pack --budget "${SAGE_DEMO_PACK_FILE}"
        DEPENDS
            sage_pack
            "${SAGE_SPRITES_SUBPACK_FILE}"
            "${SAGE_CELL00_SUBPACK_FILE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/image/terrain_splat.png"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/kumo_pong.vert"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/kumo_pong.vert.glsl330"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/kumo_pong.vert.essl310"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/kumo_pong.frag"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/kumo_pong.frag.glsl330"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/kumo_pong.frag.essl310"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sprite.vert"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sprite.vert.glsl330"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sprite.vert.essl310"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sprite.frag"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sprite.frag.glsl330"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sprite.frag.essl310"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_shadow.vert"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_shadow.frag"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_pbr.vert.s2l"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_pbr.frag.s2l"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_ssss.frag.s2l"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_blur.vert.s2l"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_blur.frag.s2l"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_taa.frag.s2l"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_velocity.vert.s2l"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_velocity.frag.s2l"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_dof.frag.s2l"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_mblur.frag.s2l"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_depth.vert"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_debug.vert"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_debug.frag"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_post.vert"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_r3d_post.frag.s2l"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sky_vol.vert"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sky_vol.frag"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sky_comp.vert"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_sky_comp.frag"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_rt_trace.comp"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_rt_svgf.comp"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_ui.vert"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_ui.vert.glsl330"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_ui.vert.essl310"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_ui.frag"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_ui.frag.glsl330"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_ui.frag.essl310"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_vfx_particles.comp"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_rt_rayquery.comp"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/sage_rt_metal.metal"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/image/cloud_map.png"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/cube.gltf"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/pbr_showcase.gltf"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/models/suzanne/suzanne.obj"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/torus.gltf"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/hollow_bowl.gltf"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/chain_link.gltf"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/meshes/l_bracket.gltf"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/materials/demo_materials.mat.ini"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/impact.wav"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/munch.wav"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/pounce.wav"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/wind_loop.wav"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/rain_loop.wav"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/thunder.wav"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/engine_loop.wav"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/skid_loop.wav"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/music_cruise.wav"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/music_pursuit.wav"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/stinger_hit.wav"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/beacon_loop.wav"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/radio_synth_a.wav"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/radio_lofi_a.wav"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/radio_ident.wav"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/radio_dj_day.wav"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/radio_dj_night.wav"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/audio/radio_dj_storm.wav"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/config/demo_chase.ini"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/config/timecycle.ini"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/config/radio.ini"
        COMMENT "Packing demo.sagepack [SAGEPAK2] (SPIR-V/ESSL310, nested sprites subpack, SAGEMSH2, SAGEAUD1 QOA bank, SAGEBIN1 config, scene)"
        VERBATIM
    )
    add_custom_target(sage_demo_pack ALL DEPENDS "${SAGE_DEMO_PACK_FILE}")

    # Shared demo kit (proposal Phase 2): CC0 / public-domain reference models
    # every demo harness user loads through examples/raylib/common/sage_demo_kit.h.
    set(SAGE_DEMO_KIT_PACK_FILE "${CMAKE_CURRENT_BINARY_DIR}/demo_kit.sagepack")
    add_custom_command(
        OUTPUT "${SAGE_DEMO_KIT_PACK_FILE}"
        COMMAND sage_pack
            --output "${SAGE_DEMO_KIT_PACK_FILE}"
            --mesh meshes/suzanne "${CMAKE_CURRENT_SOURCE_DIR}/resources/models/suzanne/suzanne.obj"
            --mesh meshes/spot "${CMAKE_CURRENT_SOURCE_DIR}/resources/models/spot/spot_triangulated.obj"
            --texture textures/spot "${CMAKE_CURRENT_SOURCE_DIR}/resources/models/spot/spot_texture.png"
        DEPENDS
            sage_pack
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/models/suzanne/suzanne.obj"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/models/spot/spot_triangulated.obj"
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/models/spot/spot_texture.png"
        COMMENT "Packing demo_kit.sagepack (CC0 Suzanne, public-domain Spot)"
        VERBATIM
    )
    add_custom_target(sage_demo_kit_pack ALL DEPENDS "${SAGE_DEMO_KIT_PACK_FILE}")
endif()

# ---------------------------------------------------------------------------
# Shared demo harness (examples only; never installed or linked into the SDK).
# Damped rcamera rig, reasings curves, raygui-over-sage_ui and the demo kit.
# The raylib headers in vendor/raylib are used unmodified; rlgl/rcore are not.
# ---------------------------------------------------------------------------
add_library(sage_demo_harness STATIC
    examples/raylib/common/sage_demo_camera.c
    examples/raylib/common/sage_demo_easing.c
    examples/raylib/common/sage_demo_gui.c
    examples/raylib/common/sage_demo_hud.c
    examples/raylib/common/sage_demo_kit.c)
target_include_directories(sage_demo_harness
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/raylib/common"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/raylib")
target_compile_features(sage_demo_harness PUBLIC c_std_99)
set_target_properties(sage_demo_harness PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_demo_harness PUBLIC sage_platform sage_ui sage_asset sage_render3d)
if(NOT MSVC AND SAGE_MATH_LIBRARY)
    target_link_libraries(sage_demo_harness PUBLIC "${SAGE_MATH_LIBRARY}")
endif()

if(SAGE_BUILD_FUZZERS)
    add_executable(sage_formats_fuzz tests/fuzz/sage_formats_fuzz.cpp)
    target_compile_features(sage_formats_fuzz PRIVATE cxx_std_17)
    sage_apply_cxx_portability(sage_formats_fuzz)
    target_compile_options(sage_formats_fuzz PRIVATE -fsanitize=fuzzer)
    target_link_options(sage_formats_fuzz PRIVATE -fsanitize=fuzzer)
    target_link_libraries(sage_formats_fuzz PRIVATE sage_trace sage_asset sage_volume sage_swe sage_field)
endif()

# M29 asset-free, headless river-to-floodplain reference and timing tiers.
if(NOT CMAKE_CROSSCOMPILING)
    add_executable(sage_swe_demo examples/shallow_water_demo.cpp)
    target_compile_features(sage_swe_demo PRIVATE cxx_std_17)
    sage_apply_cxx_portability(sage_swe_demo)
    target_link_libraries(sage_swe_demo PRIVATE sage_swe sage_stream)
    if(SAGE_BUILD_TESTS)
        add_test(NAME sage_swe_demo_smoke COMMAND sage_swe_demo --seconds=60)
        set_tests_properties(sage_swe_demo_smoke PROPERTIES TIMEOUT 60)
    endif()
endif()

# ---------------------------------------------------------------------------
# Optional Desktop SDL3 host adapters
# ---------------------------------------------------------------------------
if(SAGE_BUILD_SDL3_DEMO OR SAGE_BUILD_SDL3_AUDIO)
    find_package(SDL3 CONFIG REQUIRED)

    add_library(sage_audio_sdl3 STATIC src/sage_audio_sdl3.c)
    target_include_directories(sage_audio_sdl3 PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
    target_compile_features(sage_audio_sdl3 PUBLIC c_std_99)
    set_target_properties(sage_audio_sdl3 PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(sage_audio_sdl3 PUBLIC sage_audio SDL3::SDL3)

    add_library(sage_platform_sdl3 STATIC src/sage_platform_sdl3.c)
    target_include_directories(sage_platform_sdl3 PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
    target_compile_features(sage_platform_sdl3 PUBLIC c_std_99)
    set_target_properties(sage_platform_sdl3 PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(sage_platform_sdl3 PUBLIC sage_platform sage_audio_sdl3 SDL3::SDL3)
endif()

# S6: permissive standalone player CLI (desktop SDL3 or headless golden mode).
if(NOT CMAKE_CROSSCOMPILING)
    add_executable(sage_player tools/sage_player.cpp)
    target_compile_features(sage_player PRIVATE cxx_std_17)
    set_target_properties(sage_player PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_player)
    target_link_libraries(sage_player PRIVATE sage_player_main sage_platform)
    if(TARGET sage_platform_sdl3)
        target_compile_definitions(sage_player PRIVATE SAGE_PLAYER_WITH_SDL3=1)
        target_link_libraries(sage_player PRIVATE sage_platform_sdl3)
    endif()
endif()

if(SAGE_BUILD_SDL3_DEMO)
    add_executable(sage_sdl3_demo examples/sdl3_demo.cpp)
    target_compile_features(sage_sdl3_demo PRIVATE cxx_std_11)
    set_target_properties(sage_sdl3_demo PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_sdl3_demo)
    target_compile_definitions(sage_sdl3_demo PRIVATE
        SAGE_DEFAULT_PACK_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(sage_sdl3_demo PRIVATE sage_platform_sdl3 sage_asset)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_sdl3_demo sage_demo_pack)
    endif()

    add_executable(sage_arena3d_demo examples/arena3d_demo.cpp)
    target_compile_features(sage_arena3d_demo PRIVATE cxx_std_11)
    set_target_properties(sage_arena3d_demo PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_arena3d_demo)
    target_compile_definitions(sage_arena3d_demo PRIVATE
        SAGE_DEFAULT_PACK_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(sage_arena3d_demo PRIVATE sage_platform_sdl3 sage_render3d sage_asset)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_arena3d_demo sage_demo_pack)
    endif()

    if(TARGET sage_host3d)
        add_executable(sage_player3d tools/sage_player3d.cpp)
        target_compile_features(sage_player3d PRIVATE cxx_std_17)
        set_target_properties(sage_player3d PROPERTIES CXX_EXTENSIONS OFF)
        sage_apply_cxx_portability(sage_player3d)
        target_link_libraries(sage_player3d PRIVATE
            sage_host3d sage_platform_sdl3 sage_render3d sage_asset sage_ui sage_audio sage_platform)
    endif()

    add_executable(sage_sky_demo examples/raylib/sky_demo.cpp)
    target_compile_features(sage_sky_demo PRIVATE cxx_std_11)
    set_target_properties(sage_sky_demo PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_sky_demo)
    target_compile_definitions(sage_sky_demo PRIVATE
        SAGE_DEFAULT_PACK_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(sage_sky_demo PRIVATE sage_platform_sdl3 sage_render3d sage_sky sage_asset sage_demo_harness)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_sky_demo sage_demo_pack)
    endif()

    add_executable(sage_vehicle_demo examples/vehicle_demo.cpp)
    target_compile_features(sage_vehicle_demo PRIVATE cxx_std_11)
    set_target_properties(sage_vehicle_demo PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_vehicle_demo)
    target_compile_definitions(sage_vehicle_demo PRIVATE
        SAGE_DEFAULT_PACK_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(sage_vehicle_demo PRIVATE sage_platform_sdl3 sage_vehicle sage_asset)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_vehicle_demo sage_demo_pack)
    endif()

    add_executable(sage_ragdoll_demo examples/ragdoll_demo.cpp)
    target_compile_features(sage_ragdoll_demo PRIVATE cxx_std_11)
    set_target_properties(sage_ragdoll_demo PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_ragdoll_demo)
    target_compile_definitions(sage_ragdoll_demo PRIVATE
        SAGE_DEFAULT_PACK_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(sage_ragdoll_demo PRIVATE sage_platform_sdl3 sage_anim sage_sky sage_asset)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_ragdoll_demo sage_demo_pack)
    endif()

    add_executable(sage_audio_demo examples/audio_demo.cpp)
    target_compile_features(sage_audio_demo PRIVATE cxx_std_11)
    set_target_properties(sage_audio_demo PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_audio_demo)
    target_compile_definitions(sage_audio_demo PRIVATE
        SAGE_DEFAULT_PACK_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(sage_audio_demo PRIVATE sage_platform_sdl3 sage_vehicle sage_radio sage_sky sage_asset)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_audio_demo sage_demo_pack)
    endif()

    add_executable(sage_rt_demo examples/rt_demo.cpp)
    target_compile_features(sage_rt_demo PRIVATE cxx_std_11)
    set_target_properties(sage_rt_demo PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_rt_demo)
    target_compile_definitions(sage_rt_demo PRIVATE
        SAGE_DEFAULT_PACK_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(sage_rt_demo PRIVATE sage_platform_sdl3 sage_rt_metal sage_rt sage_asset)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_rt_demo sage_demo_pack)
    endif()

    add_executable(sage_openworld_demo examples/openworld_demo.cpp)
    target_compile_features(sage_openworld_demo PRIVATE cxx_std_11)
    set_target_properties(sage_openworld_demo PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_openworld_demo)
    target_compile_definitions(sage_openworld_demo PRIVATE
        SAGE_DEFAULT_PACK_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(sage_openworld_demo PRIVATE sage_platform_sdl3 sage_stream sage_vehicle sage_sky sage_asset)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_openworld_demo sage_demo_pack)
    endif()

    # Explorable baked rainforest (sage_rainforest_bake -> rainforest.sagepack).
    add_executable(sage_rainforest_demo examples/rainforest_demo.cpp)
    target_compile_features(sage_rainforest_demo PRIVATE cxx_std_11)
    set_target_properties(sage_rainforest_demo PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_rainforest_demo)
    target_compile_definitions(sage_rainforest_demo PRIVATE
        SAGE_DEFAULT_PACK_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(sage_rainforest_demo PRIVATE sage_platform_sdl3 sage_stream sage_sky sage_asset)
    if(TARGET sage_rainforest_pack)
        add_dependencies(sage_rainforest_demo sage_rainforest_pack)
        if(SAGE_BUILD_TESTS)
            add_test(NAME sage_rainforest_demo_bench_vulkan
                COMMAND sage_rainforest_demo --backend=vulkan --bench-seconds=5
                        "--pack=${SAGE_RAINFOREST_PACK_FILE}")
            add_test(NAME sage_rainforest_demo_bench_gl
                COMMAND sage_rainforest_demo --backend=gl --bench-seconds=5
                        "--pack=${SAGE_RAINFOREST_PACK_FILE}")
            add_test(NAME sage_rainforest_demo_bench_ink
                COMMAND sage_rainforest_demo --backend=ink --bench-seconds=5
                        "--pack=${SAGE_RAINFOREST_PACK_FILE}")
            set_tests_properties(sage_rainforest_demo_bench_vulkan sage_rainforest_demo_bench_gl
                                 sage_rainforest_demo_bench_ink
                                 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 240)
        endif()
    endif()

    add_executable(sage_city_demo examples/city_demo.cpp)
    target_compile_features(sage_city_demo PRIVATE cxx_std_11)
    set_target_properties(sage_city_demo PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_city_demo)
    target_compile_definitions(sage_city_demo PRIVATE
        SAGE_DEFAULT_PACK_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(sage_city_demo PRIVATE sage_platform_sdl3 sage_ai sage_sky sage_asset)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_city_demo sage_demo_pack)
    endif()

    add_executable(sage_mission_demo examples/mission_demo.cpp)
    target_compile_features(sage_mission_demo PRIVATE cxx_std_11)
    set_target_properties(sage_mission_demo PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_mission_demo)
    target_compile_definitions(sage_mission_demo PRIVATE
        SAGE_DEFAULT_PACK_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(sage_mission_demo PRIVATE sage_platform_sdl3 sage_seq sage_ui sage_script sage_ai sage_sky sage_asset)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_mission_demo sage_demo_pack)
    endif()

    add_executable(sage_sandbox_demo examples/sandbox_demo.cpp)
    target_compile_features(sage_sandbox_demo PRIVATE cxx_std_11)
    set_target_properties(sage_sandbox_demo PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_sandbox_demo)
    target_compile_definitions(sage_sandbox_demo PRIVATE
        SAGE_DEFAULT_PACK_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(sage_sandbox_demo PRIVATE sage_platform_sdl3 sage_vfx sage_vehicle sage_seq sage_ui sage_script sage_ai sage_sky sage_asset)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_sandbox_demo sage_demo_pack)
    endif()

    add_executable(sage_bistro_demo examples/bistro_demo.cpp)
    target_compile_features(sage_bistro_demo PRIVATE cxx_std_11)
    set_target_properties(sage_bistro_demo PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_bistro_demo)
    target_compile_definitions(sage_bistro_demo PRIVATE
        SAGE_DEFAULT_PACK_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(sage_bistro_demo PRIVATE sage_platform_sdl3 sage_render3d sage_probe sage_vfx sage_ui sage_sky sage_asset)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_bistro_demo sage_demo_pack)
    endif()

    add_executable(sage_material_demo examples/raylib/material_demo.cpp)
    target_compile_features(sage_material_demo PRIVATE cxx_std_11)
    set_target_properties(sage_material_demo PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_material_demo)
    target_compile_definitions(sage_material_demo PRIVATE
        SAGE_DEFAULT_PACK_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(sage_material_demo PRIVATE sage_platform_sdl3 sage_render3d sage_material sage_ui sage_sky sage_asset sage_demo_harness)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_material_demo sage_demo_pack sage_demo_kit_pack)
    endif()

    add_executable(sage_mesh_phys_demo examples/raylib/mesh_phys_demo.cpp)
    target_compile_features(sage_mesh_phys_demo PRIVATE cxx_std_17)
    set_target_properties(sage_mesh_phys_demo PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_mesh_phys_demo)
    target_compile_definitions(sage_mesh_phys_demo PRIVATE
        SAGE_DEFAULT_PACK_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(sage_mesh_phys_demo PRIVATE sage_platform_sdl3 sage_render3d sage_material sage_phys sage_ui sage_sky sage_asset sage_demo_harness)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_mesh_phys_demo sage_demo_pack)
    endif()

    add_executable(sage_fluid_demo examples/raylib/fluid_demo.cpp)
    target_compile_features(sage_fluid_demo PRIVATE cxx_std_17)
    set_target_properties(sage_fluid_demo PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_fluid_demo)
    target_compile_definitions(sage_fluid_demo PRIVATE
        SAGE_DEFAULT_PACK_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(sage_fluid_demo PRIVATE
        sage_platform_sdl3 sage_render3d sage_material sage_phys sage_ui sage_sky sage_asset
        sage_fluid sage_fluid_render sage_volume sage_seq sage_pack_lib sage_demo_harness)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_fluid_demo sage_demo_pack)
    endif()
    if(SAGE_BUILD_TESTS)
        add_test(NAME sage_fluid_demo_bench
            COMMAND sage_fluid_demo --bench "${CMAKE_CURRENT_BINARY_DIR}" demo.sagepack 30)
        set_tests_properties(sage_fluid_demo_bench PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
    endif()

    # M20.5 showcase (not a numbered milestone): real CC0 JangaFX "Ground
    # Explosion" VDB sequence cooked to VBR1 and rendered through the Vibrant
    # tier-3 path. Cook with scripts/cook_ground_explosion.sh, then point the
    # ctest at it with -DSAGE_EXPLOSION_VBR=/path/ground_explosion.vbr.
    if(TARGET sage_vibrant_runtime)
        add_executable(sage_explosion_demo examples/raylib/explosion_demo.cpp)
        target_compile_features(sage_explosion_demo PRIVATE cxx_std_17)
        set_target_properties(sage_explosion_demo PROPERTIES CXX_EXTENSIONS OFF)
        sage_apply_cxx_portability(sage_explosion_demo)
        target_compile_definitions(sage_explosion_demo PRIVATE
            SAGE_DEFAULT_PACK_DIR="${CMAKE_CURRENT_BINARY_DIR}")
        target_link_libraries(sage_explosion_demo PRIVATE
            sage_platform_sdl3 sage_render3d sage_material sage_ui sage_sky sage_asset
            sage_fluid sage_fluid_render sage_volume sage_seq sage_demo_harness)
        if(TARGET sage_demo_pack)
            add_dependencies(sage_explosion_demo sage_demo_pack)
        endif()
        set(SAGE_EXPLOSION_VBR "" CACHE FILEPATH
            "Pre-cooked Vibrant ground explosion .vbr used by sage_explosion_demo_bench")
        if(SAGE_BUILD_TESTS AND SAGE_EXPLOSION_VBR AND EXISTS "${SAGE_EXPLOSION_VBR}")
            add_test(NAME sage_explosion_demo_bench
                COMMAND sage_explosion_demo "--volume=${SAGE_EXPLOSION_VBR}" --bench --frames 30
                        --width 640 --height 360)
            set_tests_properties(sage_explosion_demo_bench PROPERTIES
                SKIP_RETURN_CODE 77 TIMEOUT 600)
        endif()
    endif()
endif()

# Unified KUMO / RK3588 Custom-OS Reference Sandbox (zero SDL, pure C99)
add_executable(sage_sandbox_kumo examples/sandbox_kumo.c)
target_compile_features(sage_sandbox_kumo PRIVATE c_std_99)
set_target_properties(sage_sandbox_kumo PROPERTIES C_EXTENSIONS OFF)
target_link_libraries(sage_sandbox_kumo PRIVATE sage_vfx sage_seq sage_ui sage_script sage_ai sage_sky sage_audio sage_phys sage_platform sage_ecs)

# ---------------------------------------------------------------------------
# Unit tests & ABI/symbol portability gate
# ---------------------------------------------------------------------------
if(SAGE_BUILD_TESTS)
    enable_testing()

    # Shared demo harness: damped camera modes, easing, raygui on the Ink raster.
    add_executable(sage_demo_harness_test tests/sage_demo_harness_test.c)
    target_compile_features(sage_demo_harness_test PRIVATE c_std_99)
    target_link_libraries(sage_demo_harness_test PRIVATE sage_demo_harness)
    add_test(NAME sage_demo_harness_test COMMAND sage_demo_harness_test)

    add_executable(sage_ecs_test tests/sage_ecs_test.c)
    target_compile_features(sage_ecs_test PRIVATE c_std_99)
    target_link_libraries(sage_ecs_test PRIVATE sage_ecs)
    add_test(NAME sage_ecs_test COMMAND sage_ecs_test)

    # S3/W4.8 exit gate: GUID identity, hierarchy, SAGEBIN1 round-trips, Waka components + S4 editor, leak check.
    add_executable(sage_scene_test tests/sage_scene_test.c)
    target_compile_features(sage_scene_test PRIVATE c_std_99)
    target_link_libraries(sage_scene_test PRIVATE sage_asset sage_phys sage_ecs)
    if(TARGET sage_waka AND TARGET sage_waka_shared)
        target_compile_definitions(sage_scene_test PRIVATE SAGE_SCENE_WITH_WAKA=1)
        target_include_directories(sage_scene_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vendor/waka/include)
        target_link_libraries(sage_scene_test PRIVATE sage_waka sage_waka_shared)
    endif()
    add_test(NAME sage_scene_test COMMAND sage_scene_test)

    # S4 exit gate: reflective META schemas, validation, editor round-trips.
    add_executable(sage_schema_test tests/sage_schema_test.c)
    target_compile_features(sage_schema_test PRIVATE c_std_99)
    target_link_libraries(sage_schema_test PRIVATE sage_asset sage_ecs)
    add_test(NAME sage_schema_test COMMAND sage_schema_test)

    # S5 exit gate: 300-tick replay rewind/resume determinism + PIE controls.
    add_executable(sage_replay_test tests/sage_replay_test.c)
    target_compile_features(sage_replay_test PRIVATE c_std_99)
    target_link_libraries(sage_replay_test PRIVATE sage_replay sage_asset sage_radio sage_render3d)
    add_test(NAME sage_replay_test COMMAND sage_replay_test)

    # S6 exit gate (part 1): versioned console vtable registration + dispatch.
    add_executable(sage_console_ops_test tests/sage_console_ops_test.c)
    target_compile_features(sage_console_ops_test PRIVATE c_std_99)
    target_link_libraries(sage_console_ops_test PRIVATE sage_platform)
    add_test(NAME sage_console_ops_test COMMAND sage_console_ops_test)

    # S6/W5 exit gate (part 2): standalone player boots packed scene + M11 & Waka SAGEWAK1 scripts.
    if(TARGET sage_pack_lib)
        add_executable(sage_player_test tests/sage_player_test.cpp)
        target_compile_features(sage_player_test PRIVATE cxx_std_17)
        set_target_properties(sage_player_test PROPERTIES CXX_EXTENSIONS OFF)
        sage_apply_cxx_portability(sage_player_test)
        target_link_libraries(sage_player_test PRIVATE sage_player_main sage_pack_lib sage_platform)
        if(TARGET sage_waka AND TARGET sage_waka_shared)
            target_compile_definitions(sage_player_test PRIVATE SAGE_PLAYER_TEST_WITH_WAKA=1)
            target_include_directories(sage_player_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vendor/waka/include)
            target_link_libraries(sage_player_test PRIVATE sage_waka_shared)
            add_dependencies(sage_player_test sage_waka_digests)
            add_test(NAME sage_player_test COMMAND sage_player_test "${SAGE_WAKA_GEN_DIGEST}")
        else()
            add_test(NAME sage_player_test COMMAND sage_player_test)
        endif()
    endif()

    # S7 exit gate: authoring kernels + 1M-tri 60 Hz / 8K touched-tile budgets.
    if(TARGET sage_author)
        add_executable(sage_author_test tests/sage_author_test.c)
        target_compile_features(sage_author_test PRIVATE c_std_99)
        target_link_libraries(sage_author_test PRIVATE sage_author sage_jobs)
        add_test(NAME sage_author_test COMMAND sage_author_test)
    endif()

    # S7 exit gate: sculpted+painted prop round-trips libsage_pack -> sage_player.
    if(TARGET sage_author AND TARGET sage_pack_lib AND TARGET sage_player_main)
        add_executable(sage_author_roundtrip_test tests/sage_author_roundtrip_test.cpp)
        target_compile_features(sage_author_roundtrip_test PRIVATE cxx_std_17)
        set_target_properties(sage_author_roundtrip_test PROPERTIES CXX_EXTENSIONS OFF)
        sage_apply_cxx_portability(sage_author_roundtrip_test)
        target_link_libraries(sage_author_roundtrip_test PRIVATE
            sage_author sage_pack_lib sage_player_main sage_asset sage_platform sage_ecs)
        add_test(NAME sage_author_roundtrip_test COMMAND sage_author_roundtrip_test)
    endif()

    add_executable(sage_platform_test tests/sage_platform_test.c)
    target_compile_features(sage_platform_test PRIVATE c_std_99)
    target_link_libraries(sage_platform_test PRIVATE sage_platform)
    add_test(NAME sage_platform_test
             COMMAND sage_platform_test "${CMAKE_CURRENT_SOURCE_DIR}")

    add_executable(sage_phys_audio_test tests/sage_phys_audio_test.c)
    target_compile_features(sage_phys_audio_test PRIVATE c_std_99)
    target_link_libraries(sage_phys_audio_test PRIVATE sage_audio sage_phys sage_ecs)
    add_test(NAME sage_phys_audio_test COMMAND sage_phys_audio_test)

    add_executable(sage_gpu_test tests/sage_gpu_test.c)
    target_compile_features(sage_gpu_test PRIVATE c_std_99)
    if(SAGE_BUILD_SDL3_DEMO OR SAGE_BUILD_SDL3_AUDIO)
        target_compile_definitions(sage_gpu_test PRIVATE SAGE_TEST_WITH_SDL3_GL=1)
        target_link_libraries(sage_gpu_test PRIVATE sage_platform_sdl3 sage_gpu)
    else()
        target_link_libraries(sage_gpu_test PRIVATE sage_platform sage_gpu)
    endif()
    add_test(NAME sage_gpu_test COMMAND sage_gpu_test)

    add_executable(sage_asset_test tests/sage_asset_test.c)
    target_compile_features(sage_asset_test PRIVATE c_std_99)
    target_link_libraries(sage_asset_test PRIVATE sage_asset)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_asset_test sage_demo_pack)
        add_test(NAME sage_asset_test
                 COMMAND sage_asset_test "${CMAKE_CURRENT_BINARY_DIR}" "demo.sagepack")
    else()
        add_test(NAME sage_asset_test COMMAND sage_asset_test)
    endif()

    add_executable(sage_render3d_test tests/sage_render3d_test.c)
    target_compile_features(sage_render3d_test PRIVATE c_std_99)
    target_link_libraries(sage_render3d_test PRIVATE sage_render3d sage_asset)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_render3d_test sage_demo_pack)
        add_test(NAME sage_render3d_test
                 COMMAND sage_render3d_test "${CMAKE_CURRENT_BINARY_DIR}" "demo.sagepack")
    else()
        add_test(NAME sage_render3d_test COMMAND sage_render3d_test)
    endif()

    add_executable(sage_sky_test tests/sage_sky_test.c)
    target_compile_features(sage_sky_test PRIVATE c_std_99)
    target_link_libraries(sage_sky_test PRIVATE sage_render3d sage_sky sage_audio sage_asset)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_sky_test sage_demo_pack)
        add_test(NAME sage_sky_test
                 COMMAND sage_sky_test "${CMAKE_CURRENT_BINARY_DIR}" "demo.sagepack")
    else()
        add_test(NAME sage_sky_test COMMAND sage_sky_test)
    endif()

    add_executable(sage_vehicle_test tests/sage_vehicle_test.c)
    target_compile_features(sage_vehicle_test PRIVATE c_std_99)
    target_link_libraries(sage_vehicle_test PRIVATE sage_vehicle sage_asset)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_vehicle_test sage_demo_pack)
        add_test(NAME sage_vehicle_test
                 COMMAND sage_vehicle_test "${CMAKE_CURRENT_BINARY_DIR}" "demo.sagepack")
    else()
        add_test(NAME sage_vehicle_test COMMAND sage_vehicle_test)
    endif()

    add_executable(sage_anim_test tests/sage_anim_test.c)
    target_compile_features(sage_anim_test PRIVATE c_std_99)
    target_link_libraries(sage_anim_test PRIVATE sage_anim sage_phys sage_ecs)
    add_test(NAME sage_anim_test COMMAND sage_anim_test)

    add_executable(sage_audio_test tests/sage_audio_test.c)
    target_compile_features(sage_audio_test PRIVATE c_std_99)
    target_link_libraries(sage_audio_test PRIVATE sage_radio sage_audio sage_sky sage_phys sage_asset sage_ecs)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_audio_test sage_demo_pack)
        add_test(NAME sage_audio_test
                 COMMAND sage_audio_test "${CMAKE_CURRENT_BINARY_DIR}" "demo.sagepack")
    else()
        add_test(NAME sage_audio_test COMMAND sage_audio_test)
    endif()

    add_executable(sage_rt_test tests/sage_rt_test.c)
    target_compile_features(sage_rt_test PRIVATE c_std_99)
    target_link_libraries(sage_rt_test PRIVATE sage_rt sage_asset sage_gpu sage_jobs sage_ecs)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_rt_test sage_demo_pack)
        add_test(NAME sage_rt_test
                 COMMAND sage_rt_test "${CMAKE_CURRENT_BINARY_DIR}" "demo.sagepack")
    else()
        add_test(NAME sage_rt_test COMMAND sage_rt_test)
    endif()

    # M32 scheduling, ECS scale and streaming. Cross-builds for KUMO; the
    # combined workload's volume asset needs the host packer.
    add_executable(sage_m32_test tests/sage_m32_test.cpp)
    target_compile_features(sage_m32_test PRIVATE cxx_std_17)
    sage_apply_cxx_portability(sage_m32_test)
    target_link_libraries(sage_m32_test PRIVATE sage_jobs sage_ecs sage_stream sage_volume sage_anim sage_phys)
    if(TARGET sage_pack_lib)
        target_link_libraries(sage_m32_test PRIVATE sage_pack_lib)
        target_compile_definitions(sage_m32_test PRIVATE SAGE_M32_WITH_VOLUME_PACK=1)
    endif()
    add_test(NAME sage_m32_test COMMAND sage_m32_test --quick)
    set_tests_properties(sage_m32_test PROPERTIES TIMEOUT 300)
    add_executable(sage_m32_bench tests/sage_m32_bench.cpp)
    target_compile_features(sage_m32_bench PRIVATE cxx_std_17)
    sage_apply_cxx_portability(sage_m32_bench)
    target_link_libraries(sage_m32_bench PRIVATE sage_jobs sage_ecs sage_stream)
    add_test(NAME sage_m32_bench_smoke COMMAND sage_m32_bench --smoke)
    set_tests_properties(sage_m32_bench_smoke PROPERTIES TIMEOUT 120)

    add_executable(sage_stream_test tests/sage_stream_test.c)
    target_compile_features(sage_stream_test PRIVATE c_std_99)
    target_link_libraries(sage_stream_test PRIVATE sage_stream sage_asset sage_phys sage_jobs sage_ecs)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_stream_test sage_demo_pack)
        add_test(NAME sage_stream_test
                 COMMAND sage_stream_test "${CMAKE_CURRENT_BINARY_DIR}" "demo.sagepack")
    else()
        add_test(NAME sage_stream_test COMMAND sage_stream_test)
    endif()

    # Rainforest exit gate: deterministic instances, heightfield raycasts,
    # character grounding, provider seam + SageVfs-only loading. Host-side
    # reference extraction shares the baker's field header (never in core).
    if(TARGET sage_rainforest_bake)
        add_executable(sage_rainforest_test tests/sage_rainforest_test.cpp)
        target_compile_features(sage_rainforest_test PRIVATE cxx_std_17)
        set_target_properties(sage_rainforest_test PROPERTIES CXX_EXTENSIONS OFF)
        sage_apply_cxx_portability(sage_rainforest_test)
        target_include_directories(sage_rainforest_test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/tools
            ${CMAKE_CURRENT_SOURCE_DIR}/vendor/eshi
            ${CMAKE_CURRENT_SOURCE_DIR}/vendor/libsumi/include
        )
        target_compile_definitions(sage_rainforest_test PRIVATE SUMI_NO_IOSTREAM=1)
        target_link_libraries(sage_rainforest_test PRIVATE sage_stream sage_asset sage_phys sage_ecs sage_render3d)
        if(TARGET sage_rainforest_pack)
            add_dependencies(sage_rainforest_test sage_rainforest_pack)
            add_test(NAME sage_rainforest_test
                     COMMAND sage_rainforest_test "${SAGE_RAINFOREST_PACK_FILE}")
            set_tests_properties(sage_rainforest_test PROPERTIES TIMEOUT 300)
        endif()
    endif()

    add_executable(sage_ai_test tests/sage_ai_test.c)
    target_compile_features(sage_ai_test PRIVATE c_std_99)
    target_link_libraries(sage_ai_test PRIVATE sage_ai sage_stream sage_sky sage_phys sage_ecs)
    add_test(NAME sage_ai_test COMMAND sage_ai_test)

    if(NOT CMAKE_CROSSCOMPILING)
        add_executable(sage_volume_test tests/sage_volume_test.c)
        target_link_libraries(sage_volume_test PRIVATE sage_volume sage_pack_lib sage_seq)
        if(SAGE_ENABLE_PTHREADS AND NOT WIN32 AND Threads_FOUND)
            target_compile_definitions(sage_volume_test PRIVATE SAGE_TEST_PTHREADS=1)
            target_link_libraries(sage_volume_test PRIVATE Threads::Threads)
        endif()
        add_test(NAME sage_volume_test COMMAND sage_volume_test)
        set_tests_properties(sage_volume_test PROPERTIES TIMEOUT 30)
    endif()
    if(NOT CMAKE_CROSSCOMPILING)
        add_executable(sage_fluid_gpu_test tests/sage_fluid_gpu_test.cpp)
        target_compile_features(sage_fluid_gpu_test PRIVATE cxx_std_17)
        sage_apply_cxx_portability(sage_fluid_gpu_test)
        target_link_libraries(sage_fluid_gpu_test PRIVATE sage_fluid sage_gpu)
        add_test(NAME sage_fluid_gpu_test COMMAND sage_fluid_gpu_test)
        set_tests_properties(sage_fluid_gpu_test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    endif()
    add_executable(sage_fluid_test tests/sage_fluid_test.c)
    target_link_libraries(sage_fluid_test PRIVATE sage_fluid)
    add_test(NAME sage_fluid_test COMMAND sage_fluid_test)

    add_executable(sage_fluid_gas_test tests/sage_fluid_gas_test.c)
    target_link_libraries(sage_fluid_gas_test PRIVATE sage_fluid)
    add_test(NAME sage_fluid_gas_test COMMAND sage_fluid_gas_test)
    set_tests_properties(sage_fluid_gas_test PROPERTIES TIMEOUT 60)

    if(NOT CMAKE_CROSSCOMPILING)
        add_executable(sage_fluid_render_test tests/sage_fluid_render_test.c)
        target_link_libraries(sage_fluid_render_test PRIVATE
            sage_fluid_render sage_fluid sage_volume sage_render3d sage_pack_lib)
        add_test(NAME sage_fluid_render_test COMMAND sage_fluid_render_test)
        set_tests_properties(sage_fluid_render_test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    endif()

    add_executable(sage_m11_test tests/sage_m11_test.c)
    target_compile_features(sage_m11_test PRIVATE c_std_99)
    target_link_libraries(sage_m11_test PRIVATE sage_seq sage_ui sage_script sage_sky sage_audio sage_asset sage_ecs)
    add_test(NAME sage_m11_test COMMAND sage_m11_test)

    add_executable(sage_ui_o17_test tests/sage_ui_o17_test.c)
    target_compile_features(sage_ui_o17_test PRIVATE c_std_99)
    target_link_libraries(sage_ui_o17_test PRIVATE sage_ui)
    add_test(NAME sage_ui_o17_test COMMAND sage_ui_o17_test)

    if(TARGET sage_waka AND TARGET sage_waka_shared)
        add_executable(sage_waka_test tests/sage_waka_test.c)
        target_compile_features(sage_waka_test PRIVATE c_std_99)
        set_target_properties(sage_waka_test PROPERTIES C_EXTENSIONS OFF)
        target_include_directories(sage_waka_test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/bindings
            ${CMAKE_CURRENT_SOURCE_DIR}/vendor/waka/include
        )
        target_link_libraries(sage_waka_test PRIVATE sage_waka sage_waka_shared sage_phys sage_ecs sage_platform)
        add_dependencies(sage_waka_test sage_waka_digests)
        add_test(NAME sage_waka_test COMMAND sage_waka_test "${SAGE_WAKA_GEN_DIGEST}")

        if(TARGET sage_host3d)
            add_executable(sage_marble_slice_test tests/sage_marble_slice_test.c)
            target_compile_features(sage_marble_slice_test PRIVATE c_std_99)
            set_target_properties(sage_marble_slice_test PROPERTIES C_EXTENSIONS OFF)
            target_include_directories(sage_marble_slice_test PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/bindings
                ${CMAKE_CURRENT_SOURCE_DIR}/vendor/waka/include
            )
            target_link_libraries(sage_marble_slice_test PRIVATE
                sage_host3d sage_waka sage_waka_shared sage_phys sage_ecs sage_platform)
            add_dependencies(sage_marble_slice_test sage_waka_digests)
            add_test(NAME sage_marble_slice_test COMMAND sage_marble_slice_test "${SAGE_WAKA_GEN_DIGEST}")
            set_tests_properties(sage_marble_slice_test PROPERTIES TIMEOUT 120)

            add_executable(sage_marble_game_test tests/sage_marble_game_test.c)
            target_compile_features(sage_marble_game_test PRIVATE c_std_99)
            set_target_properties(sage_marble_game_test PROPERTIES C_EXTENSIONS OFF)
            target_include_directories(sage_marble_game_test PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/bindings
                ${CMAKE_CURRENT_SOURCE_DIR}/vendor/waka/include
            )
            target_link_libraries(sage_marble_game_test PRIVATE
                sage_host3d sage_waka sage_waka_shared sage_phys sage_ecs sage_platform sage_audio sage_ui)
            add_dependencies(sage_marble_game_test sage_waka_digests)
            if(Python3_Interpreter_FOUND)
                if(TARGET sage_player3d)
                    set(_sage_marble_player "${CMAKE_BINARY_DIR}/sage_player3d")
                else()
                    set(_sage_marble_player "")
                endif()
                if(TARGET sage_scene_cook AND TARGET sage_pack AND TARGET fude)
                    add_test(NAME sage_marble_course_test COMMAND "${CMAKE_COMMAND}" -E env
                        "SAGE_BUILD=${CMAKE_CURRENT_BINARY_DIR}"
                        "SAGE_SLICE_TEST=$<TARGET_FILE:sage_marble_slice_test>"
                        "SAGE_GAME_TEST=$<TARGET_FILE:sage_marble_game_test>"
                        "SAGE_PLAYER3D=${_sage_marble_player}"
                        "SAGE_MARBLE_PROJECT=${CMAKE_CURRENT_SOURCE_DIR}/MarbleCourse"
                        "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_marble_course.py")
                    set_tests_properties(sage_marble_course_test PROPERTIES TIMEOUT 300)
                endif()
            endif()
        endif()

        add_executable(sage_react_ui_test tests/sage_react_ui_test.cpp)
        target_compile_features(sage_react_ui_test PRIVATE cxx_std_17)
        target_include_directories(sage_react_ui_test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/vendor/waka/include
        )
        target_compile_definitions(sage_react_ui_test PRIVATE
            SAGE_WAKA_VENDOR_DIR="${CMAKE_CURRENT_SOURCE_DIR}/vendor/waka"
        )
        target_link_libraries(sage_react_ui_test PRIVATE sage_waka sage_waka_shared sage_ui sage_ecs sage_platform)
        add_dependencies(sage_react_ui_test sage_waka_digests)
        add_test(NAME sage_react_ui_test COMMAND sage_react_ui_test "${SAGE_WAKA_GEN_DIGEST}")

        add_executable(sage_vault_l4_ui_test tests/sage_vault_l4_ui_test.cpp)
        target_compile_features(sage_vault_l4_ui_test PRIVATE cxx_std_17)
        target_include_directories(sage_vault_l4_ui_test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/vendor/waka/include
        )
        target_compile_definitions(sage_vault_l4_ui_test PRIVATE
            SAGE_WAKA_VENDOR_DIR="${CMAKE_CURRENT_SOURCE_DIR}/vendor/waka"
        )
        target_link_libraries(sage_vault_l4_ui_test PRIVATE sage_waka sage_waka_shared sage_ui sage_audio sage_ecs sage_platform)
        add_dependencies(sage_vault_l4_ui_test sage_waka_digests)
        add_test(NAME sage_vault_l4_ui_test COMMAND sage_vault_l4_ui_test "${SAGE_WAKA_GEN_DIGEST}")
        set_tests_properties(sage_vault_l4_ui_test PROPERTIES SKIP_RETURN_CODE 77)
    endif()

    add_executable(sage_vfx_test tests/sage_vfx_test.c)
    target_compile_features(sage_vfx_test PRIVATE c_std_99)
    target_link_libraries(sage_vfx_test PRIVATE sage_vfx sage_sky sage_phys sage_gpu sage_platform sage_ecs)
    add_test(NAME sage_vfx_test COMMAND sage_vfx_test)
    add_test(NAME sage_sandbox_kumo_test COMMAND sage_sandbox_kumo)

    add_executable(sage_m18_test tests/sage_m18_test.cpp)
    target_compile_features(sage_m18_test PRIVATE cxx_std_17)
    target_link_libraries(sage_m18_test PRIVATE sage_rt_metal sage_rt sage_asset sage_material sage_gpu)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_m18_test sage_demo_pack)
        add_test(NAME sage_m18_test COMMAND sage_m18_test "${CMAKE_CURRENT_BINARY_DIR}" "demo.sagepack")
    else()
        add_test(NAME sage_m18_test COMMAND sage_m18_test)
    endif()

    add_executable(sage_rt_hw_test tests/sage_rt_hw_test.c)
    target_compile_features(sage_rt_hw_test PRIVATE c_std_99)
    target_link_libraries(sage_rt_hw_test PRIVATE sage_rt_metal sage_rt sage_asset sage_gpu sage_jobs sage_ecs)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_rt_hw_test sage_demo_pack)
        add_test(NAME sage_rt_hw_test
                 COMMAND sage_rt_hw_test "${CMAKE_CURRENT_BINARY_DIR}" "demo.sagepack")
    else()
        add_test(NAME sage_rt_hw_test COMMAND sage_rt_hw_test)
    endif()

    # M18: full-spectrum BSDF/BTDF/random-walk BSSRDF across RT tiers (Cornell exit scene).
    add_executable(sage_m18_cornell_test tests/sage_m18_cornell_test.c)
    target_compile_features(sage_m18_cornell_test PRIVATE c_std_99)
    set_target_properties(sage_m18_cornell_test PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(sage_m18_cornell_test PRIVATE sage_rt_metal sage_rt sage_material sage_asset sage_gpu sage_jobs sage_ecs)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_m18_cornell_test sage_demo_pack)
        add_test(NAME sage_m18_cornell_test
                 COMMAND sage_m18_cornell_test "${CMAKE_CURRENT_BINARY_DIR}" "demo.sagepack")
    else()
        add_test(NAME sage_m18_cornell_test COMMAND sage_m18_cornell_test)
    endif()

    add_executable(sage_material_test tests/sage_material_test.c)
    target_compile_features(sage_material_test PRIVATE c_std_99)
    set_target_properties(sage_material_test PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(sage_material_test PRIVATE sage_render3d sage_material sage_platform sage_ecs)
    add_test(NAME sage_material_test COMMAND sage_material_test)

    add_executable(sage_headers_c99_test tests/sage_headers_c99_test.c)
    target_compile_features(sage_headers_c99_test PRIVATE c_std_99)
    set_target_properties(sage_headers_c99_test PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(sage_headers_c99_test PRIVATE sage_ecs)
    add_test(NAME sage_headers_c99_test COMMAND sage_headers_c99_test)

    add_executable(sage_headers_cxx17_test tests/sage_headers_cxx17_test.cpp)
    target_compile_features(sage_headers_cxx17_test PRIVATE cxx_std_17)
    set_target_properties(sage_headers_cxx17_test PROPERTIES CXX_EXTENSIONS OFF)
    sage_apply_cxx_portability(sage_headers_cxx17_test)
    target_link_libraries(sage_headers_cxx17_test PRIVATE sage_ecs)
    add_test(NAME sage_headers_cxx17_test COMMAND sage_headers_cxx17_test)

    add_executable(sage_gpu_interop_test tests/sage_gpu_interop_test.c)
    target_compile_features(sage_gpu_interop_test PRIVATE c_std_99)
    set_target_properties(sage_gpu_interop_test PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(sage_gpu_interop_test PRIVATE sage_render3d sage_asset sage_gpu sage_platform sage_ecs)
    if(TARGET sage_demo_pack)
        add_dependencies(sage_gpu_interop_test sage_demo_pack)
        add_test(NAME sage_gpu_interop_test
                 COMMAND sage_gpu_interop_test "${CMAKE_CURRENT_BINARY_DIR}" "demo.sagepack")
    else()
        add_test(NAME sage_gpu_interop_test COMMAND sage_gpu_interop_test)
    endif()

    if(TARGET sage_pack_lib)
        add_executable(sage_m34_test tests/sage_m34_test.cpp)
        target_compile_features(sage_m34_test PRIVATE cxx_std_17)
        target_link_libraries(sage_m34_test PRIVATE sage_pack_lib sage_asset)
        add_test(NAME sage_m34_test COMMAND sage_m34_test "${CMAKE_CURRENT_BINARY_DIR}")
        add_executable(sage_pack_lib_test tests/sage_pack_lib_test.cpp)
        target_compile_features(sage_pack_lib_test PRIVATE cxx_std_17)
        target_link_libraries(sage_pack_lib_test PRIVATE sage_pack_lib sage_asset)
        if(TARGET sage_demo_pack)
            add_dependencies(sage_pack_lib_test sage_demo_pack)
        endif()
        add_test(NAME sage_pack_lib_test
                 COMMAND sage_pack_lib_test
                     "${CMAKE_CURRENT_SOURCE_DIR}"
                     "${CMAKE_CURRENT_BINARY_DIR}"
                     "demo.sagepack")

        add_executable(sage_m15_test tests/sage_m15_test.cpp)
        target_compile_features(sage_m15_test PRIVATE cxx_std_17)
        target_link_libraries(sage_m15_test PRIVATE sage_pack_lib sage_asset sage_material)
        if(TARGET sage_demo_pack)
            add_dependencies(sage_m15_test sage_demo_pack)
        endif()
        add_test(NAME sage_m15_test
                 COMMAND sage_m15_test
                     "${CMAKE_CURRENT_SOURCE_DIR}"
                     "${CMAKE_CURRENT_BINARY_DIR}"
                     "demo.sagepack")

        add_executable(sage_m16_test tests/sage_m16_test.cpp)
        target_compile_features(sage_m16_test PRIVATE cxx_std_17)
        target_link_libraries(sage_m16_test PRIVATE sage_render3d sage_pack_lib sage_asset sage_material sage_gpu sage_platform sage_ecs)
        if(TARGET sage_demo_pack)
            add_dependencies(sage_m16_test sage_demo_pack)
        endif()
        add_test(NAME sage_m16_test
                 COMMAND sage_m16_test
                     "${CMAKE_CURRENT_SOURCE_DIR}"
                     "${CMAKE_CURRENT_BINARY_DIR}"
                     "demo.sagepack")

        add_executable(sage_m17_test tests/sage_m17_test.cpp)
        target_compile_features(sage_m17_test PRIVATE cxx_std_17)
        target_link_libraries(sage_m17_test PRIVATE sage_render3d sage_pack_lib sage_asset sage_material sage_gpu sage_platform sage_ecs)
        if(TARGET sage_demo_pack)
            add_dependencies(sage_m17_test sage_demo_pack)
        endif()
        add_test(NAME sage_m17_test
                 COMMAND sage_m17_test
                     "${CMAKE_CURRENT_SOURCE_DIR}"
                     "${CMAKE_CURRENT_BINARY_DIR}"
                     "demo.sagepack")

        add_executable(sage_m21_test tests/sage_m21_test.cpp)
        target_compile_features(sage_m21_test PRIVATE cxx_std_17)
        target_link_libraries(sage_m21_test PRIVATE sage_seq sage_render3d sage_sky sage_pack_lib sage_asset sage_material sage_gpu sage_platform sage_ecs)
        if(TARGET sage_demo_pack)
            add_dependencies(sage_m21_test sage_demo_pack)
        endif()
        add_test(NAME sage_m21_test
                 COMMAND sage_m21_test
                     "${CMAKE_CURRENT_SOURCE_DIR}"
                     "${CMAKE_CURRENT_BINARY_DIR}"
                     "demo.sagepack")

        add_executable(sage_m22_test tests/sage_m22_test.cpp)
        target_compile_features(sage_m22_test PRIVATE cxx_std_17)
        target_link_libraries(sage_m22_test PRIVATE sage_render3d sage_sky sage_rt sage_pack_lib sage_asset sage_material sage_gpu sage_platform)
        if(TARGET sage_demo_pack)
            add_dependencies(sage_m22_test sage_demo_pack)
        endif()
        add_test(NAME sage_m22_test
                 COMMAND sage_m22_test
                     "${CMAKE_CURRENT_SOURCE_DIR}"
                     "${CMAKE_CURRENT_BINARY_DIR}"
                     "demo.sagepack")

        add_executable(sage_m23_test tests/sage_m23_test.cpp)
        target_compile_features(sage_m23_test PRIVATE cxx_std_17)
        target_link_libraries(sage_m23_test PRIVATE sage_seq sage_render3d sage_sky sage_pack_lib sage_asset sage_material sage_gpu sage_platform)
        if(TARGET sage_demo_pack)
            add_dependencies(sage_m23_test sage_demo_pack)
        endif()
        add_test(NAME sage_m23_test
                 COMMAND sage_m23_test
                     "${CMAKE_CURRENT_SOURCE_DIR}"
                     "${CMAKE_CURRENT_BINARY_DIR}"
                     "demo.sagepack")

        add_executable(sage_m24_test tests/sage_m24_test.cpp)
        target_compile_features(sage_m24_test PRIVATE cxx_std_17)
        target_link_libraries(sage_m24_test PRIVATE sage_probe sage_render3d sage_sky sage_rt sage_pack_lib sage_asset sage_material sage_gpu sage_platform sage_stream sage_ecs sage_jobs)
        if(TARGET sage_demo_pack)
            add_dependencies(sage_m24_test sage_demo_pack)
        endif()
        add_test(NAME sage_m24_test
                 COMMAND sage_m24_test
                     "${CMAKE_CURRENT_BINARY_DIR}"
                     "demo.sagepack")

        add_executable(sage_m25_test tests/sage_m25_test.cpp)
        target_compile_features(sage_m25_test PRIVATE cxx_std_17)
        target_link_libraries(sage_m25_test PRIVATE sage_vfx sage_render3d sage_sky sage_pack_lib sage_asset sage_material sage_gpu sage_ecs sage_jobs)
        if(SAGE_BUILD_SDL3_DEMO OR SAGE_BUILD_SDL3_AUDIO)
            target_compile_definitions(sage_m25_test PRIVATE SAGE_TEST_WITH_SDL3_GL=1)
            target_link_libraries(sage_m25_test PRIVATE sage_platform_sdl3)
        else()
            target_link_libraries(sage_m25_test PRIVATE sage_platform)
        endif()
        if(TARGET sage_demo_pack)
            add_dependencies(sage_m25_test sage_demo_pack)
        endif()
        add_test(NAME sage_m25_test
                 COMMAND sage_m25_test
                     "${CMAKE_CURRENT_BINARY_DIR}"
                     "demo.sagepack")

        add_executable(sage_m26_test tests/sage_m26_test.cpp)
        target_compile_features(sage_m26_test PRIVATE cxx_std_17)
        target_link_libraries(sage_m26_test PRIVATE sage_flow sage_fluid)
        add_test(NAME sage_m26_test COMMAND sage_m26_test)
        set_tests_properties(sage_m26_test PROPERTIES TIMEOUT 300)

        find_package(Python3 COMPONENTS Interpreter QUIET)
        if(Python3_Interpreter_FOUND)
            add_test(NAME sage_m34_build_test
                COMMAND "${CMAKE_COMMAND}" -E env "SAGE_PACK_EXE=$<TARGET_FILE:sage_pack>"
                    "${Python3_EXECUTABLE}" -B -m unittest discover -s "${CMAKE_CURRENT_SOURCE_DIR}/tests" -p test_sage_build.py)
            set_tests_properties(sage_m34_build_test PROPERTIES TIMEOUT 180)
            add_test(NAME sage_qualification_policy_test
                COMMAND "${Python3_EXECUTABLE}" -m unittest discover -s "${CMAKE_CURRENT_SOURCE_DIR}/tests" -p test_sage_qualify.py)
        endif()
        add_executable(sage_qualify_probe tools/sage_qualify_probe.cpp)
        target_compile_features(sage_qualify_probe PRIVATE cxx_std_17)
        sage_apply_cxx_portability(sage_qualify_probe)
        target_compile_definitions(sage_qualify_probe PRIVATE SAGE_DIAGNOSTIC_SANITIZER="${SAGE_SANITIZER}")
        target_link_libraries(sage_qualify_probe PRIVATE sage_trace sage_asset sage_gpu sage_swe sage_field sage_pack_lib)
        if(APPLE)
            get_filename_component(_sage_compiler_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
            find_program(SAGE_DSYMUTIL NAMES dsymutil HINTS "${_sage_compiler_dir}")
            if(SAGE_DSYMUTIL)
                add_custom_command(TARGET sage_qualify_probe POST_BUILD
                    COMMAND "${SAGE_DSYMUTIL}" "$<TARGET_FILE:sage_qualify_probe>"
                        -o "$<TARGET_FILE:sage_qualify_probe>.dSYM"
                    COMMENT "Retaining source-line crash symbols for qualification" VERBATIM)
            endif()
        endif()

        add_executable(sage_m33_test tests/sage_m33_test.cpp)
        target_compile_features(sage_m33_test PRIVATE cxx_std_17)
        sage_apply_cxx_portability(sage_m33_test)
        target_link_libraries(sage_m33_test PRIVATE sage_render_graph)
        add_test(NAME sage_m33_test COMMAND sage_m33_test)
        add_test(NAME sage_m33_vulkan_test COMMAND sage_m33_test --vulkan "${CMAKE_CURRENT_BINARY_DIR}/m33-artifacts")
        set_tests_properties(sage_m33_test sage_m33_vulkan_test PROPERTIES TIMEOUT 120)
        set_tests_properties(sage_m33_vulkan_test PROPERTIES SKIP_RETURN_CODE 77
            FAIL_REGULAR_EXPRESSION "Validation Error;VUID-;SYNC-HAZARD")

        add_executable(sage_m31_test tests/sage_m31_test.cpp)
        target_compile_features(sage_m31_test PRIVATE cxx_std_17)
        sage_apply_cxx_portability(sage_m31_test)
        target_link_libraries(sage_m31_test PRIVATE sage_trace sage_platform sage_asset sage_gpu)
        add_test(NAME sage_m31_test COMMAND sage_m31_test)
        set_tests_properties(sage_m31_test PROPERTIES TIMEOUT 60)

        add_executable(sage_m30_test tests/sage_m30_test.cpp)
        target_compile_features(sage_m30_test PRIVATE cxx_std_17)
        sage_apply_cxx_portability(sage_m30_test)
        target_link_libraries(sage_m30_test PRIVATE sage_field sage_distance sage_flow sage_fluid sage_sky sage_render3d sage_volume sage_phys sage_pack_lib)
        add_test(NAME sage_m30_test COMMAND sage_m30_test)
        set_tests_properties(sage_m30_test PROPERTIES TIMEOUT 300)

        add_executable(sage_m29_test tests/sage_m29_test.cpp)
        target_compile_features(sage_m29_test PRIVATE cxx_std_17)
        sage_apply_cxx_portability(sage_m29_test)
        target_link_libraries(sage_m29_test PRIVATE sage_swe sage_stream sage_vfx sage_fluid)
        add_test(NAME sage_m29_test COMMAND sage_m29_test)
        set_tests_properties(sage_m29_test PROPERTIES TIMEOUT 300)

        add_executable(sage_m27_test tests/sage_m27_test.cpp)
        target_compile_features(sage_m27_test PRIVATE cxx_std_17)
        target_link_libraries(sage_m27_test PRIVATE sage_flow sage_pressure)
        add_test(NAME sage_m27_test COMMAND sage_m27_test)
        set_tests_properties(sage_m27_test PROPERTIES TIMEOUT 300)
        add_executable(sage_m27_bench tests/sage_m27_bench.cpp)
        target_compile_features(sage_m27_bench PRIVATE cxx_std_17)
        target_link_libraries(sage_m27_bench PRIVATE sage_flow sage_pressure)
        add_test(NAME sage_m27_bench_smoke COMMAND sage_m27_bench --quick)
        set_tests_properties(sage_m27_bench_smoke PROPERTIES TIMEOUT 300)
        add_executable(sage_m28_test tests/sage_m28_test.cpp)
        target_compile_features(sage_m28_test PRIVATE cxx_std_17)
        target_link_libraries(sage_m28_test PRIVATE sage_fluid)
        add_test(NAME sage_m28_test COMMAND sage_m28_test)
        set_tests_properties(sage_m28_test PROPERTIES TIMEOUT 600)
        add_executable(sage_m28_bench tests/sage_m28_bench.cpp)
        target_compile_features(sage_m28_bench PRIVATE cxx_std_17)
        target_link_libraries(sage_m28_bench PRIVATE sage_fluid)
        add_test(NAME sage_m28_bench_smoke COMMAND sage_m28_bench --quick)
        set_tests_properties(sage_m28_bench_smoke PROPERTIES TIMEOUT 300)

        add_executable(sage_fluid_mesh_test tests/sage_fluid_mesh_test.cpp)
        target_compile_features(sage_fluid_mesh_test PRIVATE cxx_std_17)
        sage_apply_cxx_portability(sage_fluid_mesh_test)
        target_link_libraries(sage_fluid_mesh_test PRIVATE sage_fluid sage_asset)
        if(TARGET sage_demo_pack)
            add_dependencies(sage_fluid_mesh_test sage_demo_pack)
        endif()
        add_test(NAME sage_fluid_mesh_test COMMAND sage_fluid_mesh_test "${CMAKE_CURRENT_BINARY_DIR}")

        add_executable(sage_m19_test tests/sage_m19_test.cpp)
        target_compile_features(sage_m19_test PRIVATE cxx_std_17)
        sage_apply_cxx_portability(sage_m19_test)
        target_link_libraries(sage_m19_test PRIVATE sage_phys sage_asset sage_ecs)
        if(TARGET sage_demo_pack)
            add_dependencies(sage_m19_test sage_demo_pack)
        endif()
        add_test(NAME sage_m19_test
                 COMMAND sage_m19_test
                     "${CMAKE_CURRENT_BINARY_DIR}"
                     "demo.sagepack")
    endif()

    set(SAGE_CORE_ARCHIVE_FILES
        "$<TARGET_FILE:sage_ecs>"
        "$<TARGET_FILE:sage_jobs>"
        "$<TARGET_FILE:sage_trace>"
        "$<TARGET_FILE:sage_render_graph>"
        "$<TARGET_FILE:sage_profile>"
        "$<TARGET_FILE:eshi_core>"
        "$<TARGET_FILE:sage_renderer>"
        "$<TARGET_FILE:sage_gpu>"
        "$<TARGET_FILE:sage_phys>"
        "$<TARGET_FILE:miniaudio>"
        "$<TARGET_FILE:sage_audio>"
        "$<TARGET_FILE:sage_platform>"
        "$<TARGET_FILE:sage_material>"
        "$<TARGET_FILE:sage_lz4>"
        "$<TARGET_FILE:sage_zstd_dec>"
        "$<TARGET_FILE:sage_meshopt_dec>"
        "$<TARGET_FILE:sage_asset>"
        "$<TARGET_FILE:sage_sky>"
        "$<TARGET_FILE:sage_render3d>"
        "$<TARGET_FILE:sage_vehicle>"
        "$<TARGET_FILE:sage_anim>"
        "$<TARGET_FILE:sage_radio>"
        "$<TARGET_FILE:sage_rt>"
        "$<TARGET_FILE:sage_probe>"
        "$<TARGET_FILE:sage_stream>"
        "$<TARGET_FILE:sage_ai>"
        "$<TARGET_FILE:sage_script>"
        "$<TARGET_FILE:waka_rt>"
        "$<TARGET_FILE:Luau.VM>"
        "$<TARGET_FILE:Luau.Common>"
        "$<TARGET_FILE:sage_waka>"
        "$<TARGET_FILE:sage_ui>"
        "$<TARGET_FILE:sage_seq>"
        "$<TARGET_FILE:sage_vfx>"
        "$<TARGET_FILE:sage_field>"
        "$<TARGET_FILE:sage_distance>"
        "$<TARGET_FILE:sage_swe>"
        "$<TARGET_FILE:sage_fluid>"
        "$<TARGET_FILE:sage_fluid_render>"
        "$<TARGET_FILE:sage_volume>"
        "$<TARGET_FILE:sage_flow>"
        "$<TARGET_FILE:sage_pressure>"
        "$<TARGET_FILE:sage_replay>"
        "$<TARGET_FILE:sage_player_main>"
    )
    if(TARGET sage_vibrant_runtime)
        list(APPEND SAGE_CORE_ARCHIVE_FILES "$<TARGET_FILE:sage_vibrant_runtime>")
    endif()
    string(JOIN " " SAGE_CORE_ARCHIVES_ARG ${SAGE_CORE_ARCHIVE_FILES})
    add_test(
        NAME sage_boundary_check
        COMMAND "${CMAKE_COMMAND}"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DARCHIVES=${SAGE_CORE_ARCHIVES_ARG}"
            "-DDEMO_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/examples/sdl3_demo.cpp"
            "-DPLAYER_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/tools/sage_player.cpp"
            "-DPLAYER_BINARY=$<$<TARGET_EXISTS:sage_player>:$<TARGET_FILE:sage_player>>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_boundaries.cmake"
    )
endif()

# ---------------------------------------------------------------------------
# S0/S2: Dynamically loadable SDK shared libraries (host-only, zero-embed)
# ---------------------------------------------------------------------------
# External editors (such as SAGE-Lab) NEVER embed SAGE statically; they ingest
# versioned sage-sdk-*.zip bundles via Settings/Preferences and dlopen() these
# shared libraries at runtime alongside the installed static archives + CMake
# package used by game builds and cross-toolchains (e.g. NIMBUS/KUMO).
set(SAGE_SDK_ENGINE_DYLIB_REL "")
set(SAGE_SDK_PACK_DYLIB_REL "")
set(SAGE_SDK_PACK_CLI_REL "")
set(SAGE_SDK_CONTENT_BUILD_CLI_REL "")
set(SAGE_SDK_HAS_CONTENT_BUILD_BOOL "false")
if(TARGET sage_pack)
    set(SAGE_SDK_CONTENT_BUILD_CLI_REL "bin/sage_build.py")
    set(SAGE_SDK_HAS_CONTENT_BUILD_BOOL "true")
endif()
set(SAGE_SDK_WAKA_DYLIB_REL "")
set(SAGE_SDK_FUDE_CLI_REL "")
set(SAGE_SDK_WAKA_LSP_CLI_REL "")
if(TARGET sage_waka_shared)
    set(SAGE_SDK_HAS_WAKA_BOOL "true")
else()
    set(SAGE_SDK_HAS_WAKA_BOOL "false")
endif()
if(APPLE AND NOT CMAKE_CROSSCOMPILING)
    set(SAGE_SDK_HAS_METAL_RT "true")
else()
    set(SAGE_SDK_HAS_METAL_RT "false")
endif()
if(SAGE_ENABLE_VIBRANT)
    set(SAGE_SDK_HAS_VIBRANT_BOOL "true")
else()
    set(SAGE_SDK_HAS_VIBRANT_BOOL "false")
endif()
if(SAGE_BUILT_WITH_NIMBUS_SDK)
    set(SAGE_SDK_BUILT_WITH_NIMBUS_BOOL "true")
else()
    set(SAGE_SDK_BUILT_WITH_NIMBUS_BOOL "false")
endif()

# M35 portable scene/save services; filesystem durability stays host-only.
add_library(sage_scenes STATIC src/sage_scenes.c src/sage_save.c)
target_compile_features(sage_scenes PUBLIC c_std_99)
set_target_properties(sage_scenes PROPERTIES C_EXTENSIONS OFF)
target_include_directories(sage_scenes PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
target_link_libraries(sage_scenes PUBLIC sage_asset sage_ecs)
if(NOT CMAKE_CROSSCOMPILING)
    add_library(sage_save_file STATIC src/sage_save_file.c)
    target_compile_features(sage_save_file PUBLIC c_std_99)
    set_target_properties(sage_save_file PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(sage_save_file PUBLIC sage_scenes)
    if(SAGE_BUILD_TESTS)
        add_executable(sage_m35_test tests/sage_m35_test.cpp)
        target_compile_features(sage_m35_test PRIVATE cxx_std_17)
        target_link_libraries(sage_m35_test PRIVATE sage_scenes sage_save_file)
        add_test(NAME sage_m35_test COMMAND sage_m35_test "${CMAKE_CURRENT_BINARY_DIR}")
        if(Python3_Interpreter_FOUND)
            add_test(NAME sage_m35_prefab_test COMMAND "${CMAKE_COMMAND}" -E env
                "SAGE_M35_EXE=$<TARGET_FILE:sage_m35_test>" "SAGE_PACK_EXE=$<TARGET_FILE:sage_pack>"
                "${Python3_EXECUTABLE}" -B -m unittest discover -s "${CMAKE_CURRENT_SOURCE_DIR}/tests" -p test_sage_scene.py)
            set_tests_properties(sage_m35_prefab_test PROPERTIES TIMEOUT 120)
        endif()
    endif()
endif()

set(SAGE_RUNTIME_CORE_TARGETS
    sage_scenes
    sage_ecs sage_jobs sage_profile sage_renderer sage_gpu sage_phys
    sage_audio sage_platform sage_material sage_asset sage_sky sage_render3d
    sage_vehicle sage_anim sage_radio sage_rt sage_rt_metal sage_stream
    sage_ai sage_script sage_ui sage_seq sage_vfx sage_fluid sage_fluid_render sage_volume sage_flow sage_pressure sage_swe
    sage_replay sage_player_main sage_probe sage_field sage_distance sage_trace sage_render_graph
)
if(TARGET sage_waka)
    list(APPEND SAGE_RUNTIME_CORE_TARGETS sage_waka)
endif()

if(NOT CMAKE_CROSSCOMPILING)
    add_library(sage_sdk_shared SHARED src/sage_sdk_shared_anchor.c)
    set_target_properties(sage_sdk_shared PROPERTIES
        OUTPUT_NAME sage_sdk
        INSTALL_RPATH "@loader_path"
        BUILD_WITH_INSTALL_RPATH ON
    )
    target_include_directories(sage_sdk_shared
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )
    if(APPLE)
        foreach(_t IN LISTS SAGE_RUNTIME_CORE_TARGETS)
            target_link_libraries(sage_sdk_shared PRIVATE "-Wl,-force_load,$<TARGET_FILE:${_t}>")
        endforeach()
        target_link_libraries(sage_sdk_shared PRIVATE ${SAGE_RUNTIME_CORE_TARGETS})
    elseif(UNIX)
        target_link_libraries(sage_sdk_shared PRIVATE
            -Wl,--whole-archive ${SAGE_RUNTIME_CORE_TARGETS} -Wl,--no-whole-archive)
        set_target_properties(sage_sdk_shared PROPERTIES INSTALL_RPATH "\$ORIGIN")
    else()
        target_link_libraries(sage_sdk_shared PRIVATE ${SAGE_RUNTIME_CORE_TARGETS})
    endif()

    add_library(sage_pack_shared SHARED src/sage_sdk_shared_anchor.c)
    set_target_properties(sage_pack_shared PROPERTIES
        OUTPUT_NAME sage_pack_shared
        INSTALL_RPATH "@loader_path"
        BUILD_WITH_INSTALL_RPATH ON
    )
    target_include_directories(sage_pack_shared
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )
    if(APPLE)
        target_link_libraries(sage_pack_shared PRIVATE
            "-Wl,-force_load,$<TARGET_FILE:sage_pack_lib>"
            sage_sdk_shared
            sage_waka_shared
            sage_lz4_hc sage_zstd_host sage_meshopt_enc sage_bc7enc sage_astcenc miniaudio)
    elseif(UNIX)
        target_link_libraries(sage_pack_shared PRIVATE
            -Wl,--whole-archive sage_pack_lib -Wl,--no-whole-archive
            sage_sdk_shared
            sage_waka_shared
            sage_lz4_hc sage_zstd_host sage_meshopt_enc sage_bc7enc sage_astcenc miniaudio)
        set_target_properties(sage_pack_shared PROPERTIES INSTALL_RPATH "\$ORIGIN")
    else()
        target_link_libraries(sage_pack_shared PRIVATE sage_pack_lib sage_sdk_shared sage_waka_shared)
    endif()
    # -force_load $<TARGET_FILE:...> is a raw link flag, so CMake does not infer
    # the build-order edge; without this, parallel builds race libsage_pack.a.
    add_dependencies(sage_pack_shared sage_pack_lib)

    # S7: host-only authoring kernels dylib (libsage_author_shared). SAGE-Lab
    # dlopens this from the SDK zip; it is never linked into the runtime.
    add_library(sage_author_shared SHARED src/sage_sdk_shared_anchor.c)
    set_target_properties(sage_author_shared PROPERTIES
        OUTPUT_NAME sage_author_shared
        INSTALL_RPATH "@loader_path"
        BUILD_WITH_INSTALL_RPATH ON
    )
    target_include_directories(sage_author_shared
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
    )
    if(APPLE)
        target_link_libraries(sage_author_shared PRIVATE
            "-Wl,-force_load,$<TARGET_FILE:sage_author>"
            sage_sdk_shared)
    elseif(UNIX)
        target_link_libraries(sage_author_shared PRIVATE
            -Wl,--whole-archive sage_author -Wl,--no-whole-archive
            sage_sdk_shared)
        set_target_properties(sage_author_shared PROPERTIES INSTALL_RPATH "\$ORIGIN")
    else()
        target_link_libraries(sage_author_shared PRIVATE sage_author sage_sdk_shared)
    endif()
    add_dependencies(sage_author_shared sage_author)

    set(SAGE_SDK_ENGINE_DYLIB_REL "lib/${CMAKE_SHARED_LIBRARY_PREFIX}sage_sdk${CMAKE_SHARED_LIBRARY_SUFFIX}")
    set(SAGE_SDK_PACK_DYLIB_REL "lib/${CMAKE_SHARED_LIBRARY_PREFIX}sage_pack_shared${CMAKE_SHARED_LIBRARY_SUFFIX}")
    set(SAGE_SDK_PACK_CLI_REL "bin/sage_pack${CMAKE_EXECUTABLE_SUFFIX}")
    set(SAGE_SDK_AUTHOR_DYLIB_REL "lib/${CMAKE_SHARED_LIBRARY_PREFIX}sage_author_shared${CMAKE_SHARED_LIBRARY_SUFFIX}")
    set(SAGE_SDK_WAKA_DYLIB_REL "lib/${CMAKE_SHARED_LIBRARY_PREFIX}sage_waka_shared${CMAKE_SHARED_LIBRARY_SUFFIX}")
    set(SAGE_SDK_FUDE_CLI_REL "bin/fude${CMAKE_EXECUTABLE_SUFFIX}")
    if(TARGET waka-lsp)
        set(SAGE_SDK_WAKA_LSP_CLI_REL "bin/waka-lsp${CMAKE_EXECUTABLE_SUFFIX}")
    endif()
endif()

# ---------------------------------------------------------------------------
# S0: Versioned SAGE SDK Pack install() rules, CMake package & .zip bundler
# ---------------------------------------------------------------------------
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

# Hardened public C99 SDK header surface (strictly excludes demo/internal headers:
# kumo_pong_spv.h, sage_pong_shaders.h, sage_bistro_format.h).
set(SAGE_PUBLIC_HEADERS
    include/sage/sage_ai.h
    include/sage/sage_anim.h
    include/sage/sage_asset.h
    include/sage/sage_author.h
    include/sage/sage_audio.h
    include/sage/sage_audio_sdl3.h
    include/sage/sage_build_info.h
    include/sage/sage_denoise.h
    include/sage/sage_ecs.h
    include/sage/sage_gpu.h
    include/sage/sage_gpu_ext.h
    include/sage/sage_render_graph.h
    include/sage/sage_scenes.h
    include/sage/sage_save.h
    include/sage/sage_guid.h
    include/sage/sage_jobs.h
    include/sage/sage_material.h
    include/sage/sage_npu_contract.h
    include/sage/sage_pack.h
    include/sage/sage_phys.h
    include/sage/sage_platform.h
    include/sage/sage_platform_console.h
    include/sage/sage_player.h
    include/sage/sage_platform_kumo.h
    include/sage/sage_platform_sdl3.h
    include/sage/sage_trace.h
    include/sage/sage_profile.h
    include/sage/sage_probe.h
    include/sage/sage_radio.h
    include/sage/sage_render3d.h
    include/sage/sage_renderer.h
    include/sage/sage_replay.h
    include/sage/sage_rt.h
    include/sage/sage_rt_hw.h
    include/sage/sage_script.h
    include/sage/sage_waka.h
    include/sage/sage_seq.h
    include/sage/sage_sky.h
    include/sage/sage_stream.h
    include/sage/sage_ui.h
    include/sage/sage_vehicle.h
    include/sage/sage_volume.h
    include/sage/sage_volume_pack.h
    include/sage/sage_fluid.h
    include/sage/sage_field.h
    include/sage/sage_distance.h
    include/sage/sage_swe.h
    include/sage/sage_flow.h
    include/sage/sage_pressure.h
    include/sage/sage_fluid_render.h
    include/sage/sage_vfx.h
)

set(SAGE_EXPORT_TARGETS
    ${SAGE_RUNTIME_CORE_TARGETS}
    waka_rt
    Luau.VM
    Luau.Common
    eshi_core
    miniaudio
    sage_lz4
    sage_zstd_dec
    sage_meshopt_dec
)
if(TARGET sage_vibrant_runtime)
    list(APPEND SAGE_EXPORT_TARGETS sage_vibrant_runtime)
endif()
if(SAGE_PHYSICS_BACKEND_UPPER STREQUAL "JOLT")
    list(APPEND SAGE_EXPORT_TARGETS Jolt)
elseif(SAGE_PHYSICS_BACKEND_UPPER STREQUAL "BULLET")
    list(APPEND SAGE_EXPORT_TARGETS BulletDynamics BulletCollision LinearMath)
endif()
if(NOT CMAKE_CROSSCOMPILING)
    list(APPEND SAGE_EXPORT_TARGETS
        sage_lz4_hc
        sage_zstd_host
        sage_meshopt_enc
        sage_bc7enc
        sage_astcenc
        sage_pack_lib
        sage_sdk_shared
        sage_pack_shared
        sage_author
        sage_author_shared
        sage_waka_shared
    )
endif()
if(TARGET sage_platform_sdl3)
    list(APPEND SAGE_EXPORT_TARGETS sage_audio_sdl3 sage_platform_sdl3)
endif()

if(TARGET sage_save_file)
    list(APPEND SAGE_EXPORT_TARGETS sage_save_file)
endif()

install(TARGETS ${SAGE_EXPORT_TARGETS}
    EXPORT SAGETargets
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)
if(TARGET sage_pack)
    install(TARGETS sage_pack RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
    install(PROGRAMS tools/sage_build.py tools/sage_scene.py tools/sage_bindings.py tools/sage_graph.py
        DESTINATION "${CMAKE_INSTALL_BINDIR}")
endif()
if(TARGET sage_player)
    install(TARGETS sage_player RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
endif()
if(TARGET fude)
    install(TARGETS fude RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
endif()
if(TARGET waka-lsp)
    install(TARGETS waka-lsp RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
endif()
if(TARGET sage_waka_digests)
    install(FILES
        "${SAGE_WAKA_GEN_DIGEST}"
        "${SAGE_WAKA_GEN_SYMBOLS}"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/sage/digests"
    )
    install(FILES
        vendor/waka/include/waka/host.h
        vendor/waka/include/waka/waka_query.h
        vendor/waka/include/waka/waka_bind.h
        vendor/waka/include/waka/waka_assets.h
        vendor/waka/include/waka/bind_rt.h
        vendor/waka/include/waka/container.h
        vendor/waka/include/waka/waka.h
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/waka"
    )
    install(FILES bindings/sage_waka_bindings.h DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/sage")
endif()
if(TARGET sage_scripting_docs)
    install(FILES "${SAGE_BINDING_CATALOG}" "${SAGE_BINDING_REFERENCE}"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/sage/scripting/reference")
    install(FILES "${SAGE_ODIN_BINDINGS}" DESTINATION "${CMAKE_INSTALL_DATADIR}/sage/scripting/odin")
else()
    install(FILES docs/reference/SAGE_BINDINGS.json docs/reference/SAGE_BINDINGS.md
        DESTINATION "${CMAKE_INSTALL_DATADIR}/sage/scripting/reference")
    install(FILES bindings/odin/sage.odin DESTINATION "${CMAKE_INSTALL_DATADIR}/sage/scripting/odin")
endif()
install(FILES docs/SAGE_SCRIPTING_CONTRACT.md docs/M36_SCRIPTING_AND_GRAPHS.md
    DESTINATION "${CMAKE_INSTALL_DATADIR}/sage/scripting")
install(FILES resources/examples/branching_gameplay.graph.json resources/examples/branching_gameplay.waka
    DESTINATION "${CMAKE_INSTALL_DATADIR}/sage/scripting/examples")

install(DIRECTORY qualification/ DESTINATION "${CMAKE_INSTALL_DATADIR}/sage/qualification"
    FILES_MATCHING PATTERN "*.json" PATTERN "LICENSE" PATTERN "README.md")

install(FILES ${SAGE_PUBLIC_HEADERS} DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/sage")
install(FILES LICENSE DESTINATION ".")
install(FILES vendor/README.md
    DESTINATION "${CMAKE_INSTALL_DATADIR}/sage"
    RENAME "THIRD_PARTY_NOTICES.md"
)
install(FILES docs/ASSET_PACK_V2.md
    DESTINATION "${CMAKE_INSTALL_DATADIR}/sage/format-spec"
)
install(FILES docs/M34_CONTENT_BUILDS.md docs/M35_SCENES_AND_SAVES.md
    DESTINATION "${CMAKE_INSTALL_DATADIR}/sage/format-spec"
)

configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/SAGEConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/SAGEConfig.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/SAGE"
)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/SAGEConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion
)
install(EXPORT SAGETargets
    FILE SAGETargets.cmake
    NAMESPACE SAGE::
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/SAGE"
)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/SAGEConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/SAGEConfigVersion.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/SAGE"
)

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenerateSdkManifest.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/GenerateSdkManifest.cmake"
    @ONLY
)
install(SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/GenerateSdkManifest.cmake")

# Versioned self-contained SDK .zip bundle target (ready for SAGE-Lab zip ingestion!)
set(SAGE_SDK_STAGE_DIR "${CMAKE_CURRENT_BINARY_DIR}/sage-sdk")
set(SAGE_SDK_ZIP_FILE "${CMAKE_CURRENT_BINARY_DIR}/sage-sdk-${PROJECT_VERSION}-${SAGE_TARGET_TRIPLE}.zip")
add_custom_target(sage_sdk_zip
    COMMAND "${CMAKE_COMMAND}" -E remove_directory "${SAGE_SDK_STAGE_DIR}"
    COMMAND "${CMAKE_COMMAND}" --install "${CMAKE_CURRENT_BINARY_DIR}" --prefix "${SAGE_SDK_STAGE_DIR}"
    COMMAND "${CMAKE_COMMAND}" -E rm -f "${SAGE_SDK_ZIP_FILE}"
    COMMAND "${CMAKE_COMMAND}" -E chdir "${SAGE_SDK_STAGE_DIR}"
        "${CMAKE_COMMAND}" -E tar cf "${SAGE_SDK_ZIP_FILE}" --format=zip .
    DEPENDS ${SAGE_EXPORT_TARGETS} $<$<TARGET_EXISTS:sage_pack>:sage_pack>
        $<$<TARGET_EXISTS:sage_player>:sage_player>
        $<$<TARGET_EXISTS:sage_author_shared>:sage_author_shared>
        $<$<TARGET_EXISTS:sage_waka_shared>:sage_waka_shared>
        $<$<TARGET_EXISTS:fude>:fude>
        $<$<TARGET_EXISTS:waka-lsp>:waka-lsp>
        $<$<TARGET_EXISTS:sage_waka_digests>:sage_waka_digests>
        $<$<TARGET_EXISTS:sage_scripting_docs>:sage_scripting_docs>
    COMMENT "Packaging versioned SAGE SDK pack: ${SAGE_SDK_ZIP_FILE}"
)

if(SAGE_BUILD_TESTS AND NOT CMAKE_CROSSCOMPILING)
    # Zero-embed dynamic loader consumer (links ZERO SAGE libraries at build time!)
    add_executable(sdk_consumer_dlopen tests/sdk_consumer_dlopen.cpp)
    target_compile_features(sdk_consumer_dlopen PRIVATE cxx_std_17)
    if(UNIX AND NOT APPLE)
        target_link_libraries(sdk_consumer_dlopen PRIVATE ${CMAKE_DL_LIBS})
    endif()

    add_test(
        NAME sage_sdk_smoke_test
        COMMAND "${CMAKE_COMMAND}"
            "-DBUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DSDK_ZIP=${SAGE_SDK_ZIP_FILE}"
            "-DDLOPEN_BIN=$<TARGET_FILE:sdk_consumer_dlopen>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_sdk_smoke_test.cmake"
    )
endif()

# Optional host executable: OpenVDB's exceptions/RTTI never enter core archives.
option(SAGE_BUILD_VDB_IMPORT "Build the host-only OpenVDB cache importer" OFF)
if(SAGE_BUILD_VDB_IMPORT)
    if(CMAKE_CROSSCOMPILING OR NOT TARGET sage_pack_lib)
        message(FATAL_ERROR "SAGE_BUILD_VDB_IMPORT requires a native host pack build")
    endif()
    find_package(OpenVDB CONFIG REQUIRED)
    if(OpenVDB_VERSION VERSION_LESS 12)
        message(FATAL_ERROR "The importer requires Apache-2.0 OpenVDB 12 or newer")
    endif()
    # M20.5: Vibrant .vbr cooking (host-only; OpenVDB/NanoVDB never enter the
    # runtime archives or the KUMO cross build).
    set(SAGE_VIBRANT_HOST_COOK OFF)
    if(SAGE_ENABLE_VIBRANT)
        find_package(NanoVDB CONFIG QUIET HINTS "${OpenVDB_DIR}/../NanoVDB")
        if(NanoVDB_FOUND)
            add_library(sage_vibrant_host STATIC
                ${SAGE_VIBRANT_DIR}/core/src/haar.cpp
                ${SAGE_VIBRANT_DIR}/core/src/quantize.cpp
                ${SAGE_VIBRANT_DIR}/core/src/codec.cpp
                ${SAGE_VIBRANT_DIR}/core/src/container.cpp
                ${SAGE_VIBRANT_DIR}/core/src/topology.cpp
                ${SAGE_VIBRANT_DIR}/core/src/frame_encoder.cpp
                ${SAGE_VIBRANT_DIR}/core/src/vdb_ingest.cpp
            )
            target_include_directories(sage_vibrant_host PUBLIC
                ${SAGE_VIBRANT_DIR}/core/include
                ${SAGE_VIBRANT_DIR}/external/pnanovdb
                ${CMAKE_CURRENT_SOURCE_DIR}/tools)
            target_compile_features(sage_vibrant_host PUBLIC cxx_std_20)
            set_target_properties(sage_vibrant_host PROPERTIES CXX_EXTENSIONS OFF)
            target_compile_definitions(sage_vibrant_host PUBLIC
                VIBRANT_HAVE_OPENVDB=1 NANOVDB_USE_OPENVDB=1)
            target_link_libraries(sage_vibrant_host PUBLIC OpenVDB::openvdb NanoVDB::nanovdb)
            set(SAGE_VIBRANT_HOST_COOK ON)
        else()
            message(WARNING "Vibrant: NanoVDB not found; .vbr cooking disabled")
        endif()
    endif()
    add_executable(sage_vdb_import tools/sage_vdb_import.cpp)
    target_compile_features(sage_vdb_import PRIVATE cxx_std_17)
    target_link_libraries(sage_vdb_import PRIVATE sage_pack_lib OpenVDB::openvdb)
    if(SAGE_VIBRANT_HOST_COOK)
        target_link_libraries(sage_vdb_import PRIVATE sage_vibrant_host)
        target_compile_definitions(sage_vdb_import PRIVATE SAGE_VIBRANT_VBR_COOK=1)
        target_compile_features(sage_vdb_import PRIVATE cxx_std_20)
    endif()
    if(SAGE_BUILD_TESTS)
        add_executable(sage_vdb_import_test tests/sage_vdb_import_test.cpp)
        target_compile_features(sage_vdb_import_test PRIVATE cxx_std_17)
        target_link_libraries(sage_vdb_import_test PRIVATE sage_pack_lib OpenVDB::openvdb)
        if(SAGE_VIBRANT_HOST_COOK)
            target_link_libraries(sage_vdb_import_test PRIVATE sage_vibrant_host)
            target_compile_definitions(sage_vdb_import_test PRIVATE SAGE_VIBRANT_VBR_COOK=1)
            target_compile_features(sage_vdb_import_test PRIVATE cxx_std_20)
        endif()
        add_test(NAME sage_vdb_import_test COMMAND sage_vdb_import_test
            "${CMAKE_CURRENT_BINARY_DIR}/sage_vdb_import_fixture.vdb")
    endif()
    if(SAGE_VIBRANT_HOST_COOK)
        add_executable(sage_vbr_fixture tools/sage_vbr_fixture.cpp)
        target_compile_features(sage_vbr_fixture PRIVATE cxx_std_20)
        target_link_libraries(sage_vbr_fixture PRIVATE sage_vibrant_host)
        set(SAGE_VIBRANT_FIXTURE_FILE "${CMAKE_CURRENT_BINARY_DIR}/vibrant_explosion.vbr")
        add_custom_command(
            OUTPUT "${SAGE_VIBRANT_FIXTURE_FILE}"
            COMMAND sage_vbr_fixture --output "${SAGE_VIBRANT_FIXTURE_FILE}"
            DEPENDS sage_vbr_fixture
            COMMENT "Cooking Vibrant VBR1 fixture [HAAR_Q8, 48 frames, explosion]"
            VERBATIM)
        add_custom_target(sage_vibrant_fixture ALL DEPENDS "${SAGE_VIBRANT_FIXTURE_FILE}")
        if(TARGET sage_fluid_demo)
            add_dependencies(sage_fluid_demo sage_vibrant_fixture)
            target_compile_definitions(sage_fluid_demo PRIVATE
                SAGE_VIBRANT_FIXTURE="${SAGE_VIBRANT_FIXTURE_FILE}")
        endif()
    endif()
endif()

# M20.5 Vibrant backend acceptance: cook/pack/VFS streaming, depth occlusion,
# sequencer determinism (GPU legs skip with 77 when no Vulkan ICD is present).
if(SAGE_ENABLE_VIBRANT AND SAGE_BUILD_TESTS AND TARGET sage_vibrant_runtime)
    add_executable(sage_vibrant_test tests/sage_vibrant_test.cpp)
    target_compile_features(sage_vibrant_test PRIVATE cxx_std_20)
    set_target_properties(sage_vibrant_test PROPERTIES CXX_EXTENSIONS OFF)
    # Host-only test executable (OpenVDB cook legs need exceptions/RTTI); the
    # runtime archives it links stay -fno-exceptions -fno-rtti.
    target_link_libraries(sage_vibrant_test PRIVATE
        sage_fluid_render sage_fluid sage_volume sage_seq sage_render3d
        sage_pack_lib sage_jobs sage_asset sage_platform)
    if(SAGE_VIBRANT_HOST_COOK)
        target_link_libraries(sage_vibrant_test PRIVATE sage_vibrant_host)
        target_compile_definitions(sage_vibrant_test PRIVATE SAGE_VIBRANT_HOST_COOK=1)
    endif()
    set(SAGE_VIBRANT_TEST_FIXTURE "${CMAKE_CURRENT_BINARY_DIR}/vibrant_explosion.vbr")
    if(TARGET sage_vibrant_fixture)
        add_dependencies(sage_vibrant_test sage_vibrant_fixture)
        set(SAGE_VIBRANT_TEST_FIXTURE "${SAGE_VIBRANT_FIXTURE_FILE}")
    endif()
    add_test(NAME sage_vibrant_test COMMAND sage_vibrant_test
        "${SAGE_VIBRANT_TEST_FIXTURE}" "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(sage_vibrant_test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
endif()

# ---------------------------------------------------------------------------
# Collect every demo executable (sage_*_demo) in one folder, <build>/demos,
# instead of the build root next to tests, tools and libraries. Demos locate
# their packs through the absolute SAGE_DEFAULT_PACK_DIR, so they run from
# here unchanged; ctest resolves them by target name.
# ---------------------------------------------------------------------------
set(SAGE_DEMO_OUTPUT_DIR "${CMAKE_BINARY_DIR}/demos" CACHE PATH
    "Output folder for the sage_*_demo executables")
get_property(_sage_all_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(_sage_t IN LISTS _sage_all_targets)
    if(_sage_t MATCHES "^sage_[a-z0-9_]+_demo$")
        get_target_property(_sage_t_type ${_sage_t} TYPE)
        if(_sage_t_type STREQUAL "EXECUTABLE")
            set_target_properties(${_sage_t} PROPERTIES
                RUNTIME_OUTPUT_DIRECTORY "${SAGE_DEMO_OUTPUT_DIR}")
        endif()
    endif()
endforeach()
