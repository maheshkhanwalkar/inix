/* Internet addresses as text ("192.168.1.10") and back. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <arpa/inet.h>

/* Strictly four decimal numbers of at most 255 each, with dots between. */
int inet_aton(const char *s, struct in_addr *a)
{
	uint32_t addr = 0;

	for (int part = 0; part < 4; part++) {
		unsigned n = 0, digits = 0;
		while (*s >= '0' && *s <= '9' && digits < 4) {
			n = n * 10 + (*s++ - '0');
			digits++;
		}
		if (!digits || n > 255 || *s != (part == 3 ? '\0' : '.'))
			return 0;
		s++;
		addr = addr << 8 | n;
	}
	if (a)
		a->s_addr = htonl(addr);
	return 1;
}

in_addr_t inet_addr(const char *s)
{
	struct in_addr a;
	return inet_aton(s, &a) ? a.s_addr : INADDR_NONE;
}

char *inet_ntoa(struct in_addr a)
{
	static char buf[INET_ADDRSTRLEN];
	return (char *)inet_ntop(AF_INET, &a, buf, sizeof(buf));
}

int inet_pton(int af, const char *s, void *dst)
{
	if (af != AF_INET) {
		errno = EAFNOSUPPORT;
		return -1;
	}
	return inet_aton(s, dst);
}

const char *inet_ntop(int af, const void *src, char *dst, socklen_t size)
{
	const uint8_t *b = src;
	if (af != AF_INET) {
		errno = EAFNOSUPPORT;
		return NULL;
	}
	if ((socklen_t)snprintf(dst, size, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]) >= size) {
		errno = ENOSPC;
		return NULL;
	}
	return dst;
}
