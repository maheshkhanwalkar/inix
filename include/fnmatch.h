/* Shell wildcard matching (fnmatch.c). */
#ifndef _FNMATCH_H_
#define _FNMATCH_H_

#define FNM_NOMATCH  1

#define FNM_PATHNAME 0x1        /* wildcards do not match '/' */

/* 0 if string matches pattern, else FNM_NOMATCH. */
int fnmatch(const char *pattern, const char *string, int flags);

#endif
