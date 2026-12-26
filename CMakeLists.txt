cmake_minimum_required(VERSION 3.20)
project(ico_sotc_recomp
    VERSION 0.1.0
    LANGUAGES C CXX
    DESCRIPTION "Unified PS3 static recompilation for The ICO & Shadow of the Colossus Collection (BCUS98259)"
)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Path to ps3recomp toolkit checkout (default: git submodule)
set(PS3RECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/ps3recomp" CACHE PATH
    "Path to ps3recomp toolkit repository")
get_filename_component(PS3RECOMP_DIR "${PS3RECOMP_DIR}" ABSOLUTE)

if(NOT EXISTS "${PS3RECOMP_DIR}/CMakeLists.txt")
    message(FATAL_ERROR
        "ps3recomp submodule missing at ${PS3RECOMP_DIR}.\n"
        "Run: git submodule update --init --recursive")
endif()

# Default Vulkan RSX backend ON on Linux so graphical rendering is built by default
if(UNIX AND NOT APPLE AND NOT DEFINED PS3RECOMP_RSX_VULKAN)
    set(PS3RECOMP_RSX_VULKAN ON CACHE BOOL "Build Vulkan RSX backend" FORCE)
endif()

option(BUILD_ICO_PORT  "Build recompiled ICO executable (requires lifted PPU output)" OFF)
option(BUILD_SOTC_PORT "Build recompiled Shadow of the Colossus executable (requires lifted PPU output)" OFF)
option(BUILD_LAUNCHER  "Build unified native Collection launcher" ON)
option(BUILD_TESTS     "Build unit and smoke-link tests" ON)

set(ICO_RECOMP_DIR  "${CMAKE_CURRENT_SOURCE_DIR}/ports/ico/recompiled"  CACHE PATH "Lifted ICO PPU directory")
set(ICO_SPU_DIR     "${CMAKE_CURRENT_SOURCE_DIR}/ports/ico/spu"         CACHE PATH "Lifted ICO SPU directory")
set(SOTC_RECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/ports/sotc/recompiled" CACHE PATH "Lifted SotC PPU directory")
set(SOTC_SPU_DIR    "${CMAKE_CURRENT_SOURCE_DIR}/ports/sotc/spu"        CACHE PATH "Lifted SotC SPU directory")

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(BluepointPort)

# Build ps3recomp runtime library from source
add_subdirectory("${PS3RECOMP_DIR}" "${CMAKE_BINARY_DIR}/ps3recomp_sdk" EXCLUDE_FROM_ALL)

# Shared Bluepoint HLE extensions & config utilities
add_subdirectory(runtime/bluepoint_hle)

if(BUILD_LAUNCHER)
    add_subdirectory(launcher)
endif()

if(BUILD_ICO_PORT)
    add_subdirectory(ports/ico)
endif()

if(BUILD_SOTC_PORT)
    add_subdirectory(ports/sotc)
endif()

if(BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
