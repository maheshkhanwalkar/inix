/*
 * Status as SYS_wait returns it: the exit code in bits 8-15, or the
 * signal that terminated the process in bits 0-6 (and 0x80 if its core
 * was dumped: <sys/core.h>); or, for a stopped
 * one, 0x7f and the signal that stopped it in bits 8-15.
 */
#ifndef _SYS_WAIT_H_
#define _SYS_WAIT_H_

#define W_EXITCODE(code, sig) (((code) & 0xff) << 8 | (sig))
#define WCOREFLAG   0x80                /* (with a signal) its core was dumped */

#define W_STOPCODE(sig)       ((sig) << 8 | 0x7f)

#define WIFEXITED(s)    (((s) & 0x7f) == 0)
#define WEXITSTATUS(s)  (((s) >> 8) & 0xff)
#define WIFSIGNALED(s)  (((s) & 0x7f) != 0 && ((s) & 0x7f) != 0x7f)
#define WTERMSIG(s)     ((s) & 0x7f)
#define WIFSTOPPED(s)   (((s) & 0xff) == 0x7f)
#define WSTOPSIG(s)     (((s) >> 8) & 0xff)
#define WIFCONTINUED(s) ((s) == 0xffff)

/* SYS_wait options */
#define WNOHANG   1             /* do not wait: EAGAIN if nothing happened */
#define WUNTRACED 2             /* report a stop (once) as well */
#define WCONTINUED 8            /* and being continued after one (status 0xffff) */

#endif
