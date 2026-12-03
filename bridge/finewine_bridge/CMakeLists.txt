cmake_minimum_required(VERSION 3.28)
project(finewine_bridge VERSION 1.0.0 LANGUAGES C OBJC OBJCXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(APPLE AND NOT CMAKE_OSX_ARCHITECTURES)
    set(CMAKE_OSX_ARCHITECTURES "arm64" CACHE STRING "Target macOS architecture" FORCE)
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build type" FORCE)
endif()

add_library(finewine_bridge SHARED
    src/uds_client.c
    src/bridge_api.c
    src/sck_capture.m
)

target_include_directories(finewine_bridge
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_options(finewine_bridge PRIVATE
    -fvisibility=hidden
    -Wall
    -Wextra
    -Werror=implicit-function-declaration
)

set_source_files_properties(src/sck_capture.m PROPERTIES
    COMPILE_OPTIONS "-fobjc-arc;-Wall;-Wextra"
)

set_target_properties(finewine_bridge PROPERTIES
    OUTPUT_NAME "finewine_bridge"
    INSTALL_NAME_DIR "@rpath"
    BUILD_WITH_INSTALL_RPATH TRUE
    INSTALL_RPATH "@loader_path"
)

target_link_libraries(finewine_bridge PRIVATE
    "-framework ScreenCaptureKit"
    "-framework CoreGraphics"
    "-framework CoreMedia"
    "-framework CoreVideo"
    "-framework IOSurface"
    "-framework Accelerate"
    "-framework Metal"
    "-framework MetalPerformanceShaders"
    "-framework CoreImage"
    "-framework Foundation"
    "-framework AppKit"
    "-framework IOKit"
)

add_executable(fw_bridge_cli
    tools/fw_bridge_cli.c
)

target_include_directories(fw_bridge_cli PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_options(fw_bridge_cli PRIVATE
    -Wall
    -Wextra
    -Werror=implicit-function-declaration
)

target_link_libraries(fw_bridge_cli PRIVATE
    finewine_bridge
)

set_target_properties(fw_bridge_cli PROPERTIES
    BUILD_WITH_INSTALL_RPATH TRUE
    INSTALL_RPATH "@loader_path"
)

add_executable(r2_pipeline_bench
    bench/r2_pipeline_bench.mm
)

target_include_directories(r2_pipeline_bench PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_options(r2_pipeline_bench PRIVATE
    -fobjc-arc
    -Wall
    -Wextra
)

target_link_libraries(r2_pipeline_bench PRIVATE
    finewine_bridge
    "-framework ScreenCaptureKit"
    "-framework CoreGraphics"
    "-framework CoreMedia"
    "-framework CoreVideo"
    "-framework IOSurface"
    "-framework Accelerate"
    "-framework Metal"
    "-framework MetalPerformanceShaders"
    "-framework CoreImage"
    "-framework Foundation"
    "-framework AppKit"
    "-framework IOKit"
)

set_target_properties(r2_pipeline_bench PROPERTIES
    BUILD_WITH_INSTALL_RPATH TRUE
    INSTALL_RPATH "@loader_path"
)
