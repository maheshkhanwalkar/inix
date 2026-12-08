/*
 * Looking up host names: /etc/hosts, then the DNS servers in
 * /etc/resolv.conf or, without one, those DHCP gave the Internet server.
 */
#ifndef _NETDB_H_
#define _NETDB_H_

#include <netinet/in.h>

struct addrinfo {
	int ai_flags;
	int ai_family;
	int ai_socktype;
	int ai_protocol;
	socklen_t ai_addrlen;
	struct sockaddr *ai_addr;
	char *ai_canonname;
	struct addrinfo *ai_next;
};

#define AI_PASSIVE      0x01    /* no host: the wildcard address, to bind */
#define AI_CANONNAME    0x02
#define AI_NUMERICHOST  0x04    /* the host is an address: do not look it up */
#define AI_NUMERICSERV  0x400

#define EAI_AGAIN       -3      /* temporary failure (no answer) */
#define EAI_FAIL        -4      /* the name server failed */
#define EAI_FAMILY      -6
#define EAI_SOCKTYPE    -7
#define EAI_SERVICE     -8
#define EAI_NONAME      -2      /* no such host */
#define EAI_MEMORY      -10
#define EAI_SYSTEM      -11     /* see errno */

int getaddrinfo(const char *host, const char *service, const struct addrinfo *hints,
		struct addrinfo **res);
void freeaddrinfo(struct addrinfo *ai);
const char *gai_strerror(int err);

struct hostent {
	char *h_name;
	char **h_aliases;
	int h_addrtype;
	int h_length;
	char **h_addr_list;
};
#define h_addr h_addr_list[0]

/* The old interface: a static result, NULL if not found. */
struct hostent *gethostbyname(const char *name);

#endif
