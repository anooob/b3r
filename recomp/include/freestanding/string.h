/* string.h for recompiled game code (b3game). The game library is built without C library
 * headers (clang -nostdlibinc, see `b3recomp build`), so these map to compiler builtins. Calls
 * the compiler does not inline go to ucrtbase.dll on Windows and to the runtime's libc elsewhere. */
#ifndef B3_FREESTANDING_STRING_H
#define B3_FREESTANDING_STRING_H
#include <stddef.h>
#define memcpy __builtin_memcpy
#define memmove __builtin_memmove
#define memset __builtin_memset
#define memcmp __builtin_memcmp
#endif
