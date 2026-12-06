# b3setup: the user's dump -> recompiler inputs (decryption, analysis, layout), in C++.
# Built as part of the runtime (runtime/CMakeLists.txt adds this folder) or on its own.
cmake_minimum_required(VERSION 3.20)
if(NOT DEFINED CMAKE_BUILD_TYPE OR CMAKE_BUILD_TYPE STREQUAL "")
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type")
endif()
project(b3setup CXX)
# Static Visual C++ runtime (/MT): runs on a clean Windows 10/11 without the VC++ redistributable
# (the Universal CRT is part of Windows). Static libraries built otherwise fail to link.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The library the launcher will use, and the command-line tool.
add_library(b3setup_core STATIC src/util.cpp src/crypto.cpp src/nca.cpp src/nso.cpp src/code.cpp src/game.cpp)
target_include_directories(b3setup_core PUBLIC src)
target_compile_options(b3setup_core PRIVATE -Wall -Wno-unused-parameter)
if(WIN32)
  target_compile_definitions(b3setup_core PUBLIC _CRT_SECURE_NO_WARNINGS)
endif()

add_executable(b3setup src/main.cpp)
target_link_libraries(b3setup PRIVATE b3setup_core)
if(WIN32)
  target_link_libraries(b3setup PRIVATE shell32)
endif()
target_compile_options(b3setup PRIVATE -Wall -Wno-unused-parameter)

# Unit tests (synthetic data, no game files): b3setup_test exits 0 when they pass.
add_executable(b3setup_test tests/game_test.cpp tests/keys_test.cpp)
target_link_libraries(b3setup_test PRIVATE b3setup_core)
target_compile_options(b3setup_test PRIVATE -Wall -Wno-unused-parameter)
