/* Common parameters and helper macros for user programs. */
#ifndef _SYS_PARAM_H_
#define _SYS_PARAM_H_

#include <sys/types.h>

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif
#define nitems(a)       (sizeof(a) / sizeof((a)[0]))
#define howmany(x, y)   (((x) + ((y) - 1)) / (y))
#define roundup(x, y)   (howmany(x, y) * (y))
#define MAXPATHLEN      1024

#endif
