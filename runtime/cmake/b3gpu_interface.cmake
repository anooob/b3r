# The b3gpu interface ID: a hash of runtime/src/gpu/b3gpu.h, the C interface between b3port and
# b3gpu.dll. Both sides are built with it (b3port in runtime/, b3gpu in runtime/eden/), b3gpu
# exports it (b3gpu_interface_id) and b3port refuses a b3gpu built for another interface. That
# lets b3port be built against a prebuilt b3gpu package without Eden's source. Line endings are
# normalised, so CRLF and LF checkouts give the same ID.
#
#   include(b3gpu_interface.cmake)
#   b3gpu_interface_id(<var> <header to write>)   # also re-runs CMake when b3gpu.h changes
set(B3GPU_INTERFACE_HEADER "${CMAKE_CURRENT_LIST_DIR}/../src/gpu/b3gpu.h")

function(b3gpu_interface_id var out)
  file(READ "${B3GPU_INTERFACE_HEADER}" text)
  string(REPLACE "\r" "" text "${text}")
  string(SHA256 id "${text}")
  string(SUBSTRING "${id}" 0 16 id)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${B3GPU_INTERFACE_HEADER}")
  set(content "/* Written by runtime/cmake/b3gpu_interface.cmake: hash of runtime/src/gpu/b3gpu.h. */\n#define B3GPU_INTERFACE_ID \"${id}\"\n")
  if(EXISTS "${out}")
    file(READ "${out}" old)
  endif()
  if(NOT old STREQUAL content)
    file(WRITE "${out}" "${content}")
  endif()
  set(${var} "${id}" PARENT_SCOPE)
endfunction()
