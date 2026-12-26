add_executable(test_bluepoint_hle
    test_bluepoint_hle.cpp
    "${CMAKE_SOURCE_DIR}/runtime/bluepoint_hle/bluepoint_fiber.cpp"
    "${CMAKE_SOURCE_DIR}/runtime/bluepoint_hle/bluepoint_spurs.cpp"
)

target_include_directories(test_bluepoint_hle PRIVATE
    "${CMAKE_SOURCE_DIR}/runtime/bluepoint_hle"
    "${PS3RECOMP_DIR}/include"
    "${PS3RECOMP_DIR}/runtime/ppu"
    "${PS3RECOMP_DIR}/runtime/spu"
    "${PS3RECOMP_DIR}/runtime/platform"
)

target_link_libraries(test_bluepoint_hle PRIVATE bluepoint_config)
if(UNIX)
    find_package(Threads REQUIRED)
    target_link_libraries(test_bluepoint_hle PRIVATE Threads::Threads)
endif()

add_test(NAME bluepoint_hle_unit COMMAND test_bluepoint_hle)

# Smoke-link BOTH full port harnesses (ICO + Shadow of the Colossus) against
# the real ps3recomp_runtime + bluepoint_hle using a synthetic empty PPU lift.
# This verifies that every header, symbol, and platform library links cleanly
# on both Windows and Linux even without copyrighted disc binaries.
add_bluepoint_ps3_port(
    TARGET      ico_smoke_link
    OUTPUT_NAME ico_smoke_link
    RECOMP_DIR  "${CMAKE_CURRENT_SOURCE_DIR}/smoke_ppu"
    SPU_DIR     ""
    SOURCES
        "${CMAKE_SOURCE_DIR}/ports/ico/ico_main.cpp"
        "${CMAKE_SOURCE_DIR}/ports/ico/ico_stubs.cpp"
)

add_bluepoint_ps3_port(
    TARGET      sotc_smoke_link
    OUTPUT_NAME sotc_smoke_link
    RECOMP_DIR  "${CMAKE_CURRENT_SOURCE_DIR}/smoke_ppu"
    SPU_DIR     ""
    SOURCES
        "${CMAKE_SOURCE_DIR}/ports/sotc/sotc_main.cpp"
        "${CMAKE_SOURCE_DIR}/ports/sotc/sotc_stubs.cpp"
)
