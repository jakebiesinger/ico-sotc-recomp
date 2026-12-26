add_library(bluepoint_config STATIC
    bluepoint_config.cpp
)

target_include_directories(bluepoint_config PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
)

add_library(bluepoint_hle STATIC
    bluepoint_fiber.cpp
    bluepoint_spurs.cpp
)

target_include_directories(bluepoint_hle PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PS3RECOMP_DIR}/include"
    "${PS3RECOMP_DIR}/runtime/ppu"
    "${PS3RECOMP_DIR}/runtime/spu"
    "${PS3RECOMP_DIR}/runtime/platform"
)

target_link_libraries(bluepoint_hle PUBLIC
    bluepoint_config
    ps3recomp_runtime
)
