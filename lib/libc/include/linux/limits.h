/*
 * <linux/limits.h>, for programs written for Linux that look for
 * PATH_MAX and the like here: <limits.h>'s, which has Linux's values,
 * and the few it has not.
 */
#ifndef _LINUX_LIMITS_H
#define _LINUX_LIMITS_H

#include <limits.h>

#ifndef NR_OPEN
#define NR_OPEN         1024
#endif
#ifndef XATTR_NAME_MAX
#define XATTR_NAME_MAX  255
#define XATTR_SIZE_MAX  65536
#define XATTR_LIST_MAX  65536
#endif
#ifndef RTSIG_MAX
#define RTSIG_MAX       32
#endif

#endif
