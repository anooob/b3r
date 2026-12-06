# Computes the recompiler build ID and writes it to a header (only when it changed).
#
#   cmake -DRECOMP_DIR=<recomp/> -DOUT=<b3_build_id.h> -P b3_build_id.cmake
#
# The ID is a hash of everything that decides what the game library contains: the recompiler's
# sources (code generation and the `b3recomp build` flags) and the headers the generated code is
# compiled against (b3cpu.h, freestanding/). b3recomp stamps generated code and the game library
# with it; b3port and b3launcher are built with the same ID and use it to tell whether a game
# library was built by the recompiler that came with them. Line endings are normalised, so a
# checkout with CRLF files gives the same ID as one with LF.
file(GLOB files RELATIVE "${RECOMP_DIR}"
     "${RECOMP_DIR}/src/*.cpp" "${RECOMP_DIR}/src/*.hpp"
     "${RECOMP_DIR}/include/*.h" "${RECOMP_DIR}/include/freestanding/*.h")
list(SORT files)
set(all "")
foreach(f IN LISTS files)
  file(READ "${RECOMP_DIR}/${f}" text)
  string(REPLACE "\r" "" text "${text}")
  string(SHA256 h "${text}")
  string(APPEND all "${f} ${h}\n")
endforeach()
string(SHA256 id "${all}")
string(SUBSTRING "${id}" 0 16 id)
set(content "/* Written by recomp/cmake/b3_build_id.cmake: hash of the recompiler's sources and headers. */\n#define B3_RECOMP_ID \"${id}\"\n")
if(EXISTS "${OUT}")
  file(READ "${OUT}" old)
endif()
if(NOT old STREQUAL content)
  file(WRITE "${OUT}" "${content}")
endif()
