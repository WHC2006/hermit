/* Freestanding <stdint.h> for the kernel.
 *
 * The build uses -nostdinc so that a stray <stdio.h> or <stdlib.h> fails at
 * compile time instead of pulling hosted code into a kernel that runs with no
 * libc. That leaves the fixed-width types to us; these are the ones the kernel
 * actually uses, on a target where int is 32 bits.
 */
#ifndef KERNEL_STDINT_H
#define KERNEL_STDINT_H

typedef signed char int8_t;
typedef unsigned char uint8_t;
typedef short int16_t;
typedef unsigned short uint16_t;
typedef int int32_t;
typedef unsigned int uint32_t;
typedef long long int64_t;
typedef unsigned long long uint64_t;

typedef int intptr_t;
typedef unsigned int uintptr_t;

typedef int32_t intmax_t;
typedef uint32_t uintmax_t;

#define INT8_MAX 127
#define INT16_MAX 32767
#define INT32_MAX 2147483647
#define INT32_MIN (-2147483647 - 1)
#define UINT8_MAX 255
#define UINT16_MAX 65535
#define UINT32_MAX 4294967295U

#define INT64_MAX 9223372036854775807LL
#define INT64_MIN (-9223372036854775807LL - 1)
#define UINT64_MAX 18446744073709551615ULL

#endif
