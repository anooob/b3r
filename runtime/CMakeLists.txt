cmake_minimum_required(VERSION 3.20)
project(b3port C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_FLAGS_RELEASE "-O2")
set(CMAKE_CXX_FLAGS_RELEASE "-O2")

set(B3_GEN_DIR "" CACHE PATH "Directory with recompiled modules (written by tools/build_port.py)")
if(NOT B3_GEN_DIR)
  message(FATAL_ERROR "set B3_GEN_DIR (use tools/build_port.py)")
endif()

file(GLOB_RECURSE B3_GEN_SOURCES CONFIGURE_DEPENDS ${B3_GEN_DIR}/*.c)
# Optimisation level of the recompiled game code. -O1 compiles about a third faster than -O2;
# its effect on run-time speed has not been measured yet.
set(B3_GEN_OPT "-O2" CACHE STRING "Optimisation flag for the recompiled game code")
set_source_files_properties(${B3_GEN_SOURCES} PROPERTIES COMPILE_OPTIONS "-w;-mcx16;${B3_GEN_OPT}")

add_executable(b3port
  src/main.cpp
  src/memory.cpp
  src/kernel.cpp
  src/dispatch.cpp
  src/ipc.cpp
  src/services/sm.cpp
  src/services/lm.cpp
  src/services/am.cpp
  src/services/misc.cpp
  src/services/time.cpp
  src/services/set.cpp
  src/services/bsd.cpp
  src/services/hid.cpp
  src/services/fs.cpp
  src/services/nvdrv.cpp
  src/services/vi.cpp
  src/services/audio.cpp
  src/services/audout.cpp
  src/services/acc.cpp
  src/fiber.cpp
  src/input.cpp
  src/platform.cpp
  src/gpu/gpu.cpp
  ${B3_GEN_SOURCES})
# SDL3: window, events, keyboard and gamepads (src/platform.cpp, src/input.cpp). Built from source and
# linked statically, at the release Eden pins. The source is kept in third_party/SDL (git-ignored), so a
# clean build directory does not download it again.
include(FetchContent)
set(B3_SDL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/SDL")
if(EXISTS "${B3_SDL_DIR}/CMakeLists.txt")
  set(FETCHCONTENT_SOURCE_DIR_SDL3 "${B3_SDL_DIR}")
endif()
FetchContent_Declare(SDL3 GIT_REPOSITORY https://github.com/libsdl-org/SDL.git GIT_TAG release-3.4.8 GIT_SHALLOW ON
                     SOURCE_DIR "${B3_SDL_DIR}" EXCLUDE_FROM_ALL)
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
# Unused subsystems (sound still goes through audout.cpp; only the launcher uses SDL_RENDER)
foreach(opt SDL_AUDIO SDL_GPU SDL_CAMERA)
  set(${opt} OFF CACHE BOOL "" FORCE)
endforeach()
set(SDL_RENDER ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(SDL3)
target_compile_options(SDL3-static PRIVATE -w)

target_include_directories(b3port PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../recomp/include)
target_compile_options(b3port PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wno-unused-parameter -mcx16>)
if(WIN32)
  target_compile_definitions(b3port PRIVATE _CRT_SECURE_NO_WARNINGS)
  target_link_libraries(b3port PRIVATE winmm)
else()
  target_link_libraries(b3port PRIVATE pthread m)
endif()

# GPU library with Eden's GPU emulation (built by tools/build_eden.py)
set(B3_EDEN_BUILD "${CMAKE_CURRENT_SOURCE_DIR}/../work/eden-build" CACHE PATH "Build directory of runtime/eden")
add_library(b3gpu SHARED IMPORTED)
if(WIN32)
  set_target_properties(b3gpu PROPERTIES IMPORTED_IMPLIB "${B3_EDEN_BUILD}/b3gpu.lib" IMPORTED_LOCATION "${B3_EDEN_BUILD}/b3gpu.dll")
  # b3gpu.dll and the DLLs it needs (FFmpeg, when built with it), globbed at build time
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/copy_gpu_dlls.cmake"
       "file(GLOB dlls \"${B3_EDEN_BUILD}/*.dll\")\nfile(COPY \${dlls} DESTINATION \"${CMAKE_CURRENT_BINARY_DIR}\")\n")
  add_custom_target(b3gpu_copy ALL COMMAND ${CMAKE_COMMAND} -P "${CMAKE_CURRENT_BINARY_DIR}/copy_gpu_dlls.cmake")
else()
  set_target_properties(b3gpu PROPERTIES IMPORTED_LOCATION "${B3_EDEN_BUILD}/libb3gpu.so")
endif()
target_link_libraries(b3port PRIVATE b3gpu SDL3::SDL3-static)

# b3launcher (launcher/launcher.cpp): edits settings.ini (display mode, render resolution) and starts
# b3port. Dear ImGui on SDL3's renderer; the source is kept in third_party/imgui (git-ignored).
set(B3_IMGUI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui")
if(EXISTS "${B3_IMGUI_DIR}/imgui.h")
  set(FETCHCONTENT_SOURCE_DIR_IMGUI "${B3_IMGUI_DIR}")
endif()
FetchContent_Declare(imgui GIT_REPOSITORY https://github.com/ocornut/imgui.git GIT_TAG v1.92.9 GIT_SHALLOW ON
                     SOURCE_DIR "${B3_IMGUI_DIR}")
FetchContent_MakeAvailable(imgui)
add_executable(b3launcher WIN32
  launcher/launcher.cpp
  ${B3_IMGUI_DIR}/imgui.cpp
  ${B3_IMGUI_DIR}/imgui_draw.cpp
  ${B3_IMGUI_DIR}/imgui_tables.cpp
  ${B3_IMGUI_DIR}/imgui_widgets.cpp
  ${B3_IMGUI_DIR}/backends/imgui_impl_sdl3.cpp
  ${B3_IMGUI_DIR}/backends/imgui_impl_sdlrenderer3.cpp)
target_include_directories(b3launcher PRIVATE src ${B3_IMGUI_DIR} ${B3_IMGUI_DIR}/backends)
target_compile_options(b3launcher PRIVATE -Wall -Wno-unused-parameter)
if(WIN32)
  target_compile_definitions(b3launcher PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(b3launcher PRIVATE SDL3::SDL3-static)
