cmake_minimum_required(VERSION 3.20)
project(sage_sdk_consumer_smoke LANGUAGES CXX)

find_package(SAGE CONFIG REQUIRED)

add_executable(sdk_consumer main.cpp)
target_compile_features(sdk_consumer PRIVATE cxx_std_17)
set_target_properties(sdk_consumer PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(sdk_consumer PRIVATE
    SAGE::sage_render3d
    SAGE::sage_asset
    SAGE::sage_pack_lib
    SAGE::sage_trace
    SAGE::sage_render_graph
    SAGE::sage_scenes
    SAGE::sage_save_file
)
