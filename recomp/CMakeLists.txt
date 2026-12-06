cmake_minimum_required(VERSION 3.20)
# Release unless asked otherwise. Set before project(): some toolchains (clang on Windows with
# CMake 4) otherwise default to Debug, which makes code generation over 10 times slower.
if(NOT DEFINED CMAKE_BUILD_TYPE OR CMAKE_BUILD_TYPE STREQUAL "")
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type")
endif()
project(b3recomp CXX)
# Static Visual C++ runtime (/MT): runs on a clean Windows 10/11 without the VC++ redistributable
# (the Universal CRT is part of Windows). Static libraries built otherwise fail to link.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(b3recomp src/main.cpp src/emit.cpp src/simd.cpp src/jumptable.cpp src/build.cpp)
find_package(Threads REQUIRED)
target_link_libraries(b3recomp PRIVATE Threads::Threads)
if(WIN32)
  target_link_libraries(b3recomp PRIVATE shell32)
endif()
target_compile_options(b3recomp PRIVATE -Wall -Wextra -Wno-unused-parameter)
if(WIN32)
  target_compile_definitions(b3recomp PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# Recompiler build ID (b3_build_id.h), recomputed on every build and rewritten only when it
# changes. The runtime's build computes the same ID (runtime/CMakeLists.txt).
add_custom_target(b3_build_id
  COMMAND ${CMAKE_COMMAND} -DRECOMP_DIR=${CMAKE_CURRENT_SOURCE_DIR} -DOUT=${CMAKE_CURRENT_BINARY_DIR}/b3_build_id.h
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/b3_build_id.cmake
  BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/b3_build_id.h)
add_dependencies(b3recomp b3_build_id)
target_include_directories(b3recomp PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
