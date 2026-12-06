cmake_minimum_required(VERSION 3.20)
# Release unless asked otherwise. Set before project(): some toolchains (clang on Windows with
# CMake 4) otherwise default to Debug, which makes code generation over 10 times slower.
if(NOT DEFINED CMAKE_BUILD_TYPE OR CMAKE_BUILD_TYPE STREQUAL "")
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type")
endif()
project(b3recomp CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(b3recomp src/main.cpp src/emit.cpp src/simd.cpp src/jumptable.cpp src/build.cpp)
find_package(Threads REQUIRED)
target_link_libraries(b3recomp PRIVATE Threads::Threads)
target_compile_options(b3recomp PRIVATE -Wall -Wextra -Wno-unused-parameter)
if(WIN32)
  target_compile_definitions(b3recomp PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
