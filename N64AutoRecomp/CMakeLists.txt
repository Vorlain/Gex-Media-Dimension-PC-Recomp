cmake_minimum_required(VERSION 3.24)
project(N64AutoRecomp VERSION 0.3.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(n64_rom_analyzer STATIC
    src/n64_analyzer/rom_loader.cpp
    src/n64_analyzer/vr4300_decoder.cpp
    src/n64_analyzer/fault_logger.cpp
    src/n64_analyzer/code_analyzer.cpp
    src/n64_analyzer/zlib_inflate.cpp
    src/n64_analyzer/overlay_scanner.cpp
    src/n64_analyzer/libultra_detector.cpp
)
target_include_directories(n64_rom_analyzer PUBLIC include)

if(WIN32)
    add_library(n64_native_runtime STATIC
        src/n64_runtime/runtime_core.cpp
        src/n64_runtime/os_scheduler.cpp
        src/n64_runtime/os_events.cpp
        src/n64_runtime/win32_display.cpp
        src/n64_runtime/f3dex2_renderer.cpp
        src/n64_runtime/n64_audio.cpp
        src/n64_runtime/save_pak.cpp
        src/n64_runtime/cartridge_hub.cpp
        src/n64_runtime/overlay_hub.cpp
        src/n64_runtime/message_hub.cpp
        src/n64_runtime/audio_hub.cpp
    )
    target_include_directories(n64_native_runtime PUBLIC include)
    target_link_libraries(n64_native_runtime PUBLIC n64_rom_analyzer user32 gdi32 winmm hid d3d11 dxgi d3dcompiler)
else()
    find_package(SDL3 REQUIRED)
    find_package(OpenGL REQUIRED)
    include_directories("${CMAKE_CURRENT_SOURCE_DIR}/include/linux_shims")
    add_library(n64_native_runtime STATIC
        src/n64_runtime/runtime_core.cpp
        src/n64_runtime/os_scheduler.cpp
        src/n64_runtime/os_events.cpp
        src/n64_runtime/sdl3_display.cpp
        src/n64_runtime/f3dex2_renderer.cpp
        src/n64_runtime/n64_audio.cpp
        src/n64_runtime/save_pak.cpp
        src/n64_runtime/cartridge_hub.cpp
        src/n64_runtime/overlay_hub.cpp
        src/n64_runtime/message_hub.cpp
        src/n64_runtime/audio_hub.cpp
    )
    target_include_directories(n64_native_runtime PUBLIC include)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -include \"${CMAKE_CURRENT_SOURCE_DIR}/include/n64_runtime/posix_compat.hpp\" -Wno-narrowing")
    target_link_libraries(n64_native_runtime PUBLIC n64_rom_analyzer SDL3::SDL3 OpenGL::GL pthread dl)
endif()

add_library(vr4300_lifter STATIC
    src/vr4300_lifter/cpp_emitter.cpp
    src/vr4300_lifter/int_alu_ops.cpp
    src/vr4300_lifter/fpu_alu_ops.cpp
)
target_include_directories(vr4300_lifter PUBLIC include)
target_link_libraries(vr4300_lifter PUBLIC n64_rom_analyzer)

add_executable(n64_recomp_cli src/main.cpp)
target_link_libraries(n64_recomp_cli PRIVATE vr4300_lifter)
