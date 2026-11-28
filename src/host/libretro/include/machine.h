/* machine.h for the libretro core: the integer types the emulator uses, from
 * <stdint.h> instead of the build script's host probe (whose int8 is a plain
 * char, unsigned on ARM). */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <sys/types.h>

#ifndef IN_MACHINE_H
#define IN_MACHINE_H 1

typedef int8_t     int8;
typedef int8_t    sint8;
typedef uint8_t   uint8;
typedef int16_t   int16;
typedef int16_t  sint16;
typedef uint16_t uint16;
typedef int32_t   int32;
typedef int32_t  sint32;
typedef uint32_t uint32;
typedef int64_t   int64;
typedef int64_t  sint64;
typedef uint64_t uint64;

#endif
