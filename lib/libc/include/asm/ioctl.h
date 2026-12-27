/*
 * <asm/ioctl.h>: how an ioctl request is made of its direction, type,
 * number and the size of its argument (<sys/ioctl.h>'s _IOC), and taken
 * apart again.
 */
#ifndef _ASM_IOCTL_H
#define _ASM_IOCTL_H

#include <sys/ioctl.h>

#define _IOC_NRBITS     8
#define _IOC_TYPEBITS   8
#define _IOC_SIZEBITS   14
#define _IOC_NRSHIFT    0
#define _IOC_TYPESHIFT  8
#define _IOC_SIZESHIFT  16
#define _IOC_DIRSHIFT   30

#define _IOC_DIR(r)     (((r) >> _IOC_DIRSHIFT) & 3)
#define _IOC_TYPE(r)    (((r) >> _IOC_TYPESHIFT) & 0xff)
#define _IOC_NR(r)      (((r) >> _IOC_NRSHIFT) & 0xff)
#define _IOC_SIZE(r)    (((r) >> _IOC_SIZESHIFT) & 0x3fff)

#endif
