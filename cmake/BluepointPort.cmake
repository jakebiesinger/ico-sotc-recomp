# BluepointPort.cmake -- Shared CMake helper for building a lifted PS3 game
# target (`ico` or `sotc`) against ps3recomp_runtime and bluepoint_hle.
#
# Supports both Windows (clang-cl + Ninja + D3D12/Vulkan) and Linux (clang +
# Ninja + Vulkan/SDL2).

function(add_bluepoint_ps3_port)
    cmake_parse_arguments(BP
        ""
        "TARGET;OUTPUT_NAME;RECOMP_DIR;SPU_DIR"
        "SOURCES"
        ${ARGN}
    )

    if(NOT EXISTS "${BP_RECOMP_DIR}/ppu_recomp.h")
        message(FATAL_ERROR
            "[${BP_TARGET}] Missing ${BP_RECOMP_DIR}/ppu_recomp.h.\n"
            "Run pipeline/recomp_pipeline.py build first, or disable BUILD_${BP_TARGET}_PORT.")
    endif()

    file(GLOB _recomp_sources CONFIGURE_DEPENDS
        "${BP_RECOMP_DIR}/*.c"
        "${BP_RECOMP_DIR}/*.cpp"
    )
    if(NOT _recomp_sources)
        message(FATAL_ERROR "[${BP_TARGET}] No lifted .c/.cpp files in ${BP_RECOMP_DIR}.")
    endif()

    # HLE NID dispatch table (pre-generated beside lift, or generated at build time)
    if(EXISTS "${BP_RECOMP_DIR}/ppu_hle_nids.cpp")
        set(_hle_nid_table "${BP_RECOMP_DIR}/ppu_hle_nids.cpp")
        list(REMOVE_ITEM _recomp_sources "${BP_RECOMP_DIR}/ppu_hle_nids.cpp")
    else()
        find_package(Python3 COMPONENTS Interpreter REQUIRED)
        set(_hle_nid_table "${CMAKE_CURRENT_BINARY_DIR}/${BP_TARGET}_ppu_hle_nids.cpp")
        file(GLOB_RECURSE _hle_lib_sources CONFIGURE_DEPENDS "${PS3RECOMP_DIR}/libs/*.c")
        add_custom_command(
            OUTPUT "${_hle_nid_table}"
            COMMAND "${Python3_EXECUTABLE}"
                    "${PS3RECOMP_DIR}/tools/gen_hle_nids.py"
                    --out "${_hle_nid_table}" --all
            DEPENDS "${PS3RECOMP_DIR}/tools/gen_hle_nids.py"
                    "${PS3RECOMP_DIR}/tools/nid_database.py"
                    ${_hle_lib_sources}
            COMMENT "[${BP_TARGET}] Generating HLE NID dispatch table"
        )
    endif()

    # Optional lifted SPU programs + workload/overlay registration
    set(_spu_sources "")
    set(_has_spu_overlays OFF)
    if(BP_SPU_DIR AND EXISTS "${BP_SPU_DIR}")
        file(GLOB _spu_lifted CONFIGURE_DEPENDS "${BP_SPU_DIR}/*/spu_recomp.c")
        if(_spu_lifted)
            list(APPEND _spu_sources ${_spu_lifted}
                 "${PS3RECOMP_DIR}/runtime/spu/spu_dispatch_mt.c")
            foreach(_gen IN ITEMS spu_workloads.c spu_overlays_register.c jobmods_register.c taskset_policy_bytes.c)
                if(EXISTS "${BP_SPU_DIR}/${_gen}")
                    list(APPEND _spu_sources "${BP_SPU_DIR}/${_gen}")
                    if(_gen STREQUAL "spu_overlays_register.c")
                        set(_has_spu_overlays ON)
                    endif()
                endif()
            endforeach()
        endif()
    endif()

    set(_scaffold_sources
        "${PS3RECOMP_DIR}/runtime/ppu/ppu_loader.cpp"
        "${PS3RECOMP_DIR}/runtime/ppu/ppu_hle.cpp"
        "${PS3RECOMP_DIR}/runtime/ppu/ppu_fs.cpp"
        "${PS3RECOMP_DIR}/runtime/ppu/ppu_sysprx.cpp"
        "${CMAKE_SOURCE_DIR}/runtime/bluepoint_hle/bluepoint_runner.cpp"
    )

    add_executable(${BP_TARGET}
        ${BP_SOURCES}
        ${_scaffold_sources}
        ${_hle_nid_table}
        ${_recomp_sources}
        ${_spu_sources}
    )

    if(_has_spu_overlays)
        target_compile_definitions(${BP_TARGET} PRIVATE BP_HAS_SPU_OVERLAYS=1)
    endif()

    if(_spu_sources)
        set_source_files_properties(${_spu_sources} PROPERTIES
            INCLUDE_DIRECTORIES "${PS3RECOMP_DIR}/runtime/spu"
            COMPILE_DEFINITIONS SPU_USE_DISPATCH_MT
        )
        if(NOT MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            set_source_files_properties(${_spu_sources} PROPERTIES COMPILE_OPTIONS "-O2")
        endif()
    endif()

    target_include_directories(${BP_TARGET} PRIVATE
        "${BP_RECOMP_DIR}"
        "${CMAKE_SOURCE_DIR}/runtime/bluepoint_hle"
        "${PS3RECOMP_DIR}/include"
        "${PS3RECOMP_DIR}/runtime/ppu"
        "${PS3RECOMP_DIR}/runtime/spu"
        "${PS3RECOMP_DIR}/runtime/memory"
        "${PS3RECOMP_DIR}/runtime/syscalls"
        "${PS3RECOMP_DIR}/runtime/platform"
        "${PS3RECOMP_DIR}/templates/project"
        "${PS3RECOMP_DIR}/libs/video"
    )

    target_link_libraries(${BP_TARGET} PRIVATE
        bluepoint_hle
        ps3recomp_runtime
    )

    if(WIN32)
        target_link_libraries(${BP_TARGET} PRIVATE dbghelp user32 gdi32 winmm dxguid)
        target_link_options(${BP_TARGET} PRIVATE /STACK:268435456)
    endif()

    if(PS3RECOMP_SDL2_DLL)
        add_custom_command(TARGET ${BP_TARGET} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${PS3RECOMP_SDL2_DLL}" "$<TARGET_FILE_DIR:${BP_TARGET}>")
    endif()

    set_target_properties(${BP_TARGET} PROPERTIES
        LINKER_LANGUAGE CXX
        OUTPUT_NAME "${BP_OUTPUT_NAME}"
    )

    if(MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(${BP_TARGET} PRIVATE /W3 -Wno-unused-parameter -fno-strict-aliasing -fwrapv)
        target_compile_definitions(${BP_TARGET} PRIVATE _CRT_SECURE_NO_WARNINGS)
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(${BP_TARGET} PRIVATE -Wall -Wextra -Wno-unused-parameter -fno-strict-aliasing -fwrapv)
    endif()

    if(MSVC)
        set_source_files_properties(${_recomp_sources} PROPERTIES COMPILE_OPTIONS "/w;/bigobj")
    else()
        set_source_files_properties(${_recomp_sources} PROPERTIES COMPILE_OPTIONS "-w;-ffp-contract=off")
    endif()
endfunction()
