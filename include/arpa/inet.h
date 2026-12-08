/* Converting Internet addresses to and from text. */
#ifndef _ARPA_INET_H_
#define _ARPA_INET_H_

#include <netinet/in.h>

in_addr_t inet_addr(const char *s);                 /* INADDR_NONE if invalid */
int inet_aton(const char *s, struct in_addr *a);    /* 1 if valid, else 0 */
char *inet_ntoa(struct in_addr a);                  /* a static buffer */
int inet_pton(int af, const char *s, void *dst);
const char *inet_ntop(int af, const void *src, char *dst, socklen_t size);

#endif
