/*
 * vltypes.h - fixed-width integer types that also work with older
 * compilers (the Xbox 360 SDK's MSVC may lack <stdint.h>).
 *
 * All code under common/ and xbox/core/ is written in C89-compatible style
 * (declarations at the top of blocks, no C99-only library calls) so it can be
 * compiled by GCC/Clang, MinGW-w64, and the Xbox 360 SDK compiler (as C or C++).
 */
#ifndef VLTYPES_H
#define VLTYPES_H

#include <stddef.h>

#if defined(_MSC_VER) && (_MSC_VER < 1600) && !defined(VL_HAVE_STDINT)
typedef unsigned __int8  uint8_t;
typedef unsigned __int16 uint16_t;
typedef unsigned __int32 uint32_t;
typedef unsigned __int64 uint64_t;
typedef __int8  int8_t;
typedef __int16 int16_t;
typedef __int32 int32_t;
typedef __int64 int64_t;
#else
#include <stdint.h>
#endif

#endif /* VLTYPES_H */
