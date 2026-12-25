cmake_minimum_required(VERSION 3.20)
project(GexLauncher CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(WIN32)
    add_executable(GexLauncher WIN32
        src/main.cpp
        src/launcher_config.cpp
    )
    target_compile_definitions(GexLauncher PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(GexLauncher PRIVATE src)
    target_link_libraries(GexLauncher PRIVATE
        comctl32
        comdlg32
        shell32
        ole32
        msimg32
        uxtheme
    )
else()
    find_package(SDL3 REQUIRED)
    find_package(OpenGL REQUIRED)
    add_executable(GexLauncher
        src/main.cpp
        src/launcher_config.cpp
    )
    target_include_directories(GexLauncher PRIVATE src)
    target_link_libraries(GexLauncher PRIVATE SDL3::SDL3 OpenGL::GL pthread dl)
endif()
