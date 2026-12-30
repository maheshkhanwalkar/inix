/*
 * <asm/byteorder.h>: which order the machine keeps a number's bytes in,
 * as Linux's headers say it (__LITTLE_ENDIAN or __BIG_ENDIAN defined,
 * the other not).  Both of Inix's machines are little-endian.
 */
#ifndef _ASM_BYTEORDER_H
#define _ASM_BYTEORDER_H

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#error "Inix's machines are little-endian"
#endif
#ifndef __LITTLE_ENDIAN
#define __LITTLE_ENDIAN 1234
#endif
#ifndef __LITTLE_ENDIAN_BITFIELD
#define __LITTLE_ENDIAN_BITFIELD
#endif

#endif
