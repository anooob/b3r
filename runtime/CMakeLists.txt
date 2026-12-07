cmake_minimum_required(VERSION 3.20)
project(b3port C CXX)
# Static Visual C++ runtime (/MT): runs on a clean Windows 10/11 without the VC++ redistributable
# (the Universal CRT is part of Windows). Static libraries built otherwise fail to link.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_FLAGS_RELEASE "-O2")
set(CMAKE_CXX_FLAGS_RELEASE "-O2")

# The recompiled game code is not part of this build: it is a separate library (b3game.dll /
# libb3game.so) that `b3recomp build` compiles from the user's own dump with only clang and lld.
# b3port loads it at start-up and exports the rt_* functions it calls (B3_RUNTIME in b3cpu.h); on
# Windows the build also writes b3port.lib, the import library the game library links against.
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
  src/frame_timing.cpp
  src/input.cpp
  src/platform.cpp
  src/profile.cpp
  src/gpu/gpu.cpp)
set_target_properties(b3port PROPERTIES ENABLE_EXPORTS ON)
target_compile_definitions(b3port PRIVATE B3_RUNTIME)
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

target_include_directories(b3port PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../recomp/include ${CMAKE_CURRENT_BINARY_DIR})

# Recompiler build ID (b3_build_id.h, see recomp/cmake/b3_build_id.cmake): b3port and b3launcher
# accept only a game library built by the recompiler with this ID.
add_custom_target(b3_build_id
  COMMAND ${CMAKE_COMMAND} -DRECOMP_DIR=${CMAKE_CURRENT_SOURCE_DIR}/../recomp -DOUT=${CMAKE_CURRENT_BINARY_DIR}/b3_build_id.h
          -P ${CMAKE_CURRENT_SOURCE_DIR}/../recomp/cmake/b3_build_id.cmake
  BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/b3_build_id.h)
add_dependencies(b3port b3_build_id)
target_compile_options(b3port PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wno-unused-parameter -mcx16>)
if(WIN32)
  target_compile_definitions(b3port PRIVATE _CRT_SECURE_NO_WARNINGS)
  target_link_libraries(b3port PRIVATE winmm)
else()
  target_link_libraries(b3port PRIVATE pthread m ${CMAKE_DL_LIBS})
endif()

# GPU library with Eden's GPU emulation: Eden's build directory (tools/build_eden.py) or a prebuilt
# b3gpu package (build_eden.py --package), so b3port can be built without Eden's source. Either
# has b3gpu.txt with the interface ID it was built for; it must match this b3port's.
set(B3_GPU_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../work/eden-build" CACHE PATH "b3gpu: Eden build directory or b3gpu package")
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/b3gpu_interface.cmake)
b3gpu_interface_id(B3GPU_ID "${CMAKE_CURRENT_BINARY_DIR}/b3gpu_interface.h")
if(WIN32)
  set(B3GPU_FILES "${B3_GPU_DIR}/b3gpu.lib" "${B3_GPU_DIR}/b3gpu.dll")
else()
  set(B3GPU_FILES "${B3_GPU_DIR}/libb3gpu.so")
endif()
foreach(f IN LISTS B3GPU_FILES)
  if(NOT EXISTS "${f}")
    message(FATAL_ERROR "b3gpu not found: ${f}\nBuild it (python tools/build_eden.py) or set B3_GPU_DIR to a b3gpu package.")
  endif()
endforeach()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${B3_GPU_DIR}/b3gpu.txt")
set(B3GPU_THEIRS "")
if(EXISTS "${B3_GPU_DIR}/b3gpu.txt")
  file(STRINGS "${B3_GPU_DIR}/b3gpu.txt" B3GPU_THEIRS REGEX "^interface ")
  string(REGEX REPLACE "^interface " "" B3GPU_THEIRS "${B3GPU_THEIRS}")
endif()
if(NOT B3GPU_THEIRS STREQUAL B3GPU_ID)
  message(FATAL_ERROR "b3gpu in ${B3_GPU_DIR} was built for interface '${B3GPU_THEIRS}', this runtime has '${B3GPU_ID}' "
                      "(runtime/src/gpu/b3gpu.h changed). Rebuild it: python tools/build_eden.py")
endif()
message(STATUS "b3gpu: ${B3_GPU_DIR} (interface ${B3GPU_ID})")
add_library(b3gpu SHARED IMPORTED)
if(WIN32)
  set_target_properties(b3gpu PROPERTIES IMPORTED_IMPLIB "${B3_GPU_DIR}/b3gpu.lib" IMPORTED_LOCATION "${B3_GPU_DIR}/b3gpu.dll")
  # b3gpu.dll and the DLLs it needs (FFmpeg, when built with it), globbed at build time
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/copy_gpu_dlls.cmake"
       "file(GLOB dlls \"${B3_GPU_DIR}/*.dll\")\nfile(COPY \${dlls} DESTINATION \"${CMAKE_CURRENT_BINARY_DIR}\")\n")
  add_custom_target(b3gpu_copy ALL COMMAND ${CMAKE_COMMAND} -P "${CMAKE_CURRENT_BINARY_DIR}/copy_gpu_dlls.cmake")
else()
  set_target_properties(b3gpu PROPERTIES IMPORTED_LOCATION "${B3_GPU_DIR}/libb3gpu.so")
endif()
target_link_libraries(b3port PRIVATE b3gpu SDL3::SDL3-static b3setup_core)  # b3setup_core: RomFS from the game file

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
target_include_directories(b3launcher PRIVATE src ${B3_IMGUI_DIR} ${B3_IMGUI_DIR}/backends ${CMAKE_CURRENT_BINARY_DIR})
add_dependencies(b3launcher b3_build_id)
target_compile_options(b3launcher PRIVATE -Wall -Wno-unused-parameter)
if(WIN32)
  target_compile_definitions(b3launcher PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(b3launcher PRIVATE SDL3::SDL3-static b3setup_core)  # b3setup_core: checks the game file and keys

# b3setup (setup/): decrypts and analyses the user's dump and drives the game library build
# (`b3setup install`). It goes next to b3port, where the launcher will find it.
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../setup ${CMAKE_CURRENT_BINARY_DIR}/setup)
set_target_properties(b3setup PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
