/*
 * Internet addresses as text and back: IPv4 ("192.168.1.10") and IPv6
 * ("2001:db8::1", "::ffff:10.0.2.15"; RFC 4291, printed as RFC 5952
 * says).
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <arpa/inet.h>

const struct in6_addr in6addr_any = IN6ADDR_ANY_INIT;
const struct in6_addr in6addr_loopback = IN6ADDR_LOOPBACK_INIT;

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

static int hexval(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/*
 * Eight groups of up to four hex digits with colons between; "::" once
 * stands for a run of zero groups, and the last two groups may be
 * written as an IPv4 address.
 */
static int pton6(const char *s, uint8_t out[16])
{
	uint8_t a[16] = { 0 };
	int n = 0, gap = -1;            /* bytes so far; where "::" was */

	if (s[0] == ':' && s[1] == ':') {
		gap = 0;
		s += 2;
	}
	while (*s) {
		const char *start = s;
		unsigned v = 0;
		int digits = 0, h;
		while ((h = hexval(*s)) >= 0 && digits < 5) {
			v = v << 4 | h;
			s++;
			digits++;
		}
		if (*s == '.' && n <= 12) {     /* an IPv4 address ends it */
			struct in_addr v4;
			if (!inet_aton(start, &v4))
				return 0;
			memcpy(a + n, &v4, 4);
			n += 4;
			break;
		}
		if (digits == 0 || digits > 4 || n == 16)
			return 0;
		a[n++] = v >> 8;
		a[n++] = v;
		if (*s == '\0')
			break;
		if (*s++ != ':')
			return 0;
		if (*s == ':') {
			if (gap >= 0)
				return 0;       /* "::" twice */
			gap = n;
			s++;
		} else if (*s == '\0') {
			return 0;               /* a colon at the end */
		}
	}
	if (gap >= 0) {
		if (n == 16)
			return 0;
		memmove(a + 16 - (n - gap), a + gap, n - gap);
		memset(a + gap, 0, 16 - n);
	} else if (n != 16) {
		return 0;
	}
	memcpy(out, a, 16);
	return 1;
}

int inet_pton(int af, const char *s, void *dst)
{
	if (af == AF_INET)
		return inet_aton(s, dst);
	if (af == AF_INET6)
		return pton6(s, dst);
	errno = EAFNOSUPPORT;
	return -1;
}

/* Lower case, the longest run of two or more zero groups as "::". */
static void ntop6(const uint8_t *a, char *out)
{
	uint16_t g[8];
	int best = -1, best_len = 1;

	for (int i = 0; i < 8; i++)
		g[i] = a[2 * i] << 8 | a[2 * i + 1];
	for (int i = 0; i < 8;) {
		int j = i;
		while (j < 8 && g[j] == 0)
			j++;
		if (j - i > best_len) {
			best = i;
			best_len = j - i;
		}
		i = j > i ? j : i + 1;
	}
	char *p = out;
	for (int i = 0; i < 8; i++) {
		if (i == best) {
			*p++ = ':';
			if (i == 0)
				*p++ = ':';
			i += best_len - 1;
			continue;
		}
		/* ::ffff:a.b.c.d (IPv4 mapped) ends in the dotted form. */
		if (i == 6 && best == 0 && (best_len == 5 && g[5] == 0xffff)) {
			p += sprintf(p, "%u.%u.%u.%u", a[12], a[13], a[14], a[15]);
			break;
		}
		p += sprintf(p, "%x%s", g[i], i < 7 ? ":" : "");
	}
	*p = '\0';
}

const char *inet_ntop(int af, const void *src, char *dst, socklen_t size)
{
	const uint8_t *b = src;
	char buf[INET6_ADDRSTRLEN];

	if (af == AF_INET)
		snprintf(buf, sizeof(buf), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
	else if (af == AF_INET6)
		ntop6(b, buf);
	else {
		errno = EAFNOSUPPORT;
		return NULL;
	}
	if (strlen(buf) >= size) {
		errno = ENOSPC;
		return NULL;
	}
	return strcpy(dst, buf);
}
