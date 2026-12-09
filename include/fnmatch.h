/* Shell wildcard matching (fnmatch.c). */
#ifndef _FNMATCH_H_
#define _FNMATCH_H_

#define FNM_NOMATCH 1

/* 0 if string matches pattern, else FNM_NOMATCH.  Flags must be 0. */
int fnmatch(const char *pattern, const char *string, int flags);

#endif
