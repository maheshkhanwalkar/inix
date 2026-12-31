/*
 * <linux/random.h>, for programs written for Linux that look for
 * getrandom's flags here (SpiderMonkey's, which calls it by its system
 * call number): their values, as <sys/random.h> has them.  None of
 * /dev/random's ioctls, which Inix has not.
 */
#ifndef _LINUX_RANDOM_H
#define _LINUX_RANDOM_H

#ifndef GRND_NONBLOCK
#define GRND_NONBLOCK   0x0001
#define GRND_RANDOM     0x0002
#define GRND_INSECURE   0x0004
#endif

#endif
