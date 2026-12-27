/*
 * <sys/ioccom.h>, BSD's header for how ioctl requests are made (_IOC),
 * for DRM's interface headers (contrib/drm), which include it where the
 * compiler is not one for Linux (the base system's, on arm64): Linux's,
 * which the C library has.  The base system's alone: the SDK's
 * compilers are Linux's, and ports never see it.
 */
#ifndef _SYS_IOCCOM_H_
#define _SYS_IOCCOM_H_

#include <asm/ioctl.h>

#endif
