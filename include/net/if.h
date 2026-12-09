/*
 * Network interfaces by name and index.  An index is an interface's
 * position in the Internet server's list, from 1 (lo0); IPv6 link-local
 * addresses name theirs in sin6_scope_id.
 */
#ifndef _NET_IF_H_
#define _NET_IF_H_

#define IF_NAMESIZE 8

unsigned if_nametoindex(const char *name);          /* 0 if there is none */
char *if_indextoname(unsigned index, char *name);   /* NULL if there is none */

#endif
