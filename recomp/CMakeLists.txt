cmake_minimum_required(VERSION 3.20)
project(b3recomp CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_executable(b3recomp src/main.cpp src/emit.cpp src/simd.cpp src/jumptable.cpp)
target_compile_options(b3recomp PRIVATE -Wall -Wextra -Wno-unused-parameter)
