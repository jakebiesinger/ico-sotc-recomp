add_executable(ico_sotc_launcher
    launcher_main.cpp
)

target_link_libraries(ico_sotc_launcher PRIVATE
    bluepoint_config
)

find_package(SDL2 QUIET)
if(SDL2_FOUND)
    target_compile_definitions(ico_sotc_launcher PRIVATE BP_LAUNCHER_HAS_SDL2=1)
    if(TARGET SDL2::SDL2)
        target_link_libraries(ico_sotc_launcher PRIVATE SDL2::SDL2)
    else()
        target_include_directories(ico_sotc_launcher PRIVATE ${SDL2_INCLUDE_DIRS})
        target_link_libraries(ico_sotc_launcher PRIVATE ${SDL2_LIBRARIES})
    endif()
    if(WIN32 AND TARGET SDL2::SDL2main)
        target_link_libraries(ico_sotc_launcher PRIVATE SDL2::SDL2main)
    endif()
    message(STATUS "[launcher] SDL2 graphical UI enabled")
else()
    message(STATUS "[launcher] SDL2 not found -- building CLI-only launcher")
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(ico_sotc_launcher PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
