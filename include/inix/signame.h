/* Signal names, as BSD's sys_signame: "INT" for SIGINT (musl has none). */
#ifndef _INIX_SIGNAME_H_
#define _INIX_SIGNAME_H_

#include <signal.h>

extern const char *const sys_signame[_NSIG];    /* NULL: no such signal */

#endif
