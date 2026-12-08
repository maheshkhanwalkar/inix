/*
 * Exit status as SYS_wait returns it: the exit code in bits 8-15, or the
 * signal that terminated the process in bits 0-6.
 */
#ifndef _SYS_WAIT_H_
#define _SYS_WAIT_H_

#define W_EXITCODE(code, sig) (((code) & 0xff) << 8 | (sig))

#define WIFEXITED(s)    (((s) & 0x7f) == 0)
#define WEXITSTATUS(s)  (((s) >> 8) & 0xff)
#define WIFSIGNALED(s)  (((s) & 0x7f) != 0)
#define WTERMSIG(s)     ((s) & 0x7f)

#endif
