/* <linux/bits.h>: masks of bits h down to l, for headers written for Linux's. */
#ifndef _LINUX_BITS_H
#define _LINUX_BITS_H

#include <linux/const.h>

#define __GENMASK(h, l)     ((~_UL(0) >> (8 * sizeof(long) - 1 - (h))) & (~_UL(0) << (l)))
#define __GENMASK_ULL(h, l) ((~_ULL(0) >> (8 * sizeof(long long) - 1 - (h))) & (~_ULL(0) << (l)))

#endif
