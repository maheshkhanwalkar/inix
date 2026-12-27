/* <linux/const.h>: constants of a given width, for headers written for Linux's. */
#ifndef _LINUX_CONST_H
#define _LINUX_CONST_H

#define __AC(x, y)      (x##y)
#define _AC(x, y)       __AC(x, y)
#define _UL(x)          _AC(x, UL)
#define _ULL(x)         _AC(x, ULL)
#define _BITUL(x)       (_UL(1) << (x))
#define _BITULL(x)      (_ULL(1) << (x))

#define __KERNEL_DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
/* n / d to the nearest (halves away from zero), for an n and d of one sign or unsigned. */
#define __KERNEL_DIV_ROUND_CLOSEST(n, d) \
	(((n) < 0) != ((d) < 0) ? ((n) - (d) / 2) / (d) : ((n) + (d) / 2) / (d))

#endif
