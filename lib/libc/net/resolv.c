/*
 * Host names to addresses: numeric addresses, "localhost", /etc/hosts,
 * then the domain name system.  The name servers are those listed in
 * /etc/resolv.conf ("nameserver 1.2.3.4" or "nameserver fec0::3"
 * lines) or, without that file, the ones DHCP and router advertisements
 * gave the Internet server.  Queries ask for A records, AAAA records or
 * both, over UDP, twice round the servers, waiting two seconds for each.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netdb.h>
#include <unistd.h>
#include <inix/inet.h>
#include <inix/sys.h>

#define MAX_ADDRS   16
#define MAX_SERVERS 3
#define DNS_TIMEOUT 2                   /* seconds per question */
#define DNS_ROUNDS  2

struct addr {
	int family;                     /* AF_INET or AF_INET6 */
	uint8_t bytes[16];              /* (4 of them for AF_INET) */
	uint32_t scope;
};

struct answer {
	int n;
	struct addr addrs[MAX_ADDRS];
	char canon[256];
};

static void add(struct answer *ans, int family, const void *bytes, uint32_t scope)
{
	if (ans->n == MAX_ADDRS)
		return;
	struct addr *a = &ans->addrs[ans->n++];
	a->family = family;
	memcpy(a->bytes, bytes, family == AF_INET ? 4 : 16);
	a->scope = scope;
}

/*
 * A numeric address of a family 'want' allows (AF_UNSPEC: either); an
 * IPv6 one may name its interface ("fe80::1%en0" or "%2").  0, or
 * EAI_NONAME if it is not one, EAI_FAMILY if it is of the wrong family.
 */
static int numeric(const char *host, int want, struct answer *ans)
{
	struct in_addr a4;
	struct in6_addr a6;
	char text[INET6_ADDRSTRLEN + IF_NAMESIZE + 2];
	uint32_t scope = 0;

	if (inet_aton(host, &a4)) {
		if (want == AF_INET6)
			return EAI_FAMILY;
		add(ans, AF_INET, &a4, 0);
		return 0;
	}
	snprintf(text, sizeof(text), "%s", host);
	char *pct = strchr(text, '%');
	if (pct) {
		*pct++ = '\0';
		char *end;
		scope = strtoul(pct, &end, 10);
		if (*end || !*pct)
			scope = if_nametoindex(pct);
		if (!scope)
			return EAI_NONAME;
	}
	if (inet_pton(AF_INET6, text, &a6) != 1)
		return EAI_NONAME;
	if (want == AF_INET)
		return EAI_FAMILY;
	add(ans, AF_INET6, &a6, scope);
	return 0;
}

/* ------------------------------------------------------- local sources */

/* The name servers, as IPv6 addresses (IPv4 ones mapped). */
static int servers(struct in6_addr out[MAX_SERVERS])
{
	int n = 0;
	FILE *f = fopen("/etc/resolv.conf", "r");
	if (f) {
		char line[256], text[64];
		while (n < MAX_SERVERS && fgets(line, sizeof(line), f)) {
			struct in_addr a4;
			if (sscanf(line, "nameserver %63s", text) != 1)
				continue;
			if (inet_aton(text, &a4)) {
				out[n] = (struct in6_addr){ 0 };
				out[n].s6_addr32[2] = htonl(0xffff);
				out[n++].s6_addr32[3] = a4.s_addr;
			} else if (inet_pton(AF_INET6, text, &out[n]) == 1) {
				n++;
			}
		}
		fclose(f);
		if (n)
			return n;
	}
	struct inet_conf conf;
	if (inet_getconf(&conf) == 0) {
		for (int i = 0; i < 2 && n < MAX_SERVERS; i++) {
			if (conf.dns[i]) {
				out[n] = (struct in6_addr){ 0 };
				out[n].s6_addr32[2] = htonl(0xffff);
				out[n++].s6_addr32[3] = conf.dns[i];
			}
		}
		for (int i = 0; i < 2 && n < MAX_SERVERS; i++)
			if (!IN6_IS_ADDR_UNSPECIFIED(&conf.dns6[i]))
				out[n++] = conf.dns6[i];
	}
	return n;
}

/* /etc/hosts: "address name alias...", # for comments. */
static bool from_hosts(const char *name, int want, struct answer *ans)
{
	FILE *f = fopen("/etc/hosts", "r");
	char line[512];
	if (!f)
		return false;
	while (ans->n < MAX_ADDRS && fgets(line, sizeof(line), f)) {
		char *hash = strchr(line, '#');
		if (hash)
			*hash = '\0';
		char *addr = strtok(line, " \t\n");
		if (!addr)
			continue;
		for (char *w = strtok(NULL, " \t\n"); w; w = strtok(NULL, " \t\n")) {
			if (strcasecmp(w, name) == 0) {
				int before = ans->n;
				if (numeric(addr, want, ans) == 0 && !before)
					strlcpy(ans->canon, w, sizeof(ans->canon));
				break;
			}
		}
	}
	fclose(f);
	return ans->n > 0;
}

/* Does this host have a global IPv6 address (2000::/3), to reach others' from? */
static bool have_global6(void)
{
	struct inet_if f;
	for (int i = 0; inet_iflist(i, &f) == 0; i++)
		for (int j = 0; j < INET_IF_ADDRS6; j++)
			if ((f.addr6[j].addr.s6_addr[0] & 0xe0) == 0x20)
				return true;
	return false;
}

/* -------------------------------------------------------------- DNS */

struct dns_hdr {
	uint16_t id, flags, qdcount, ancount, nscount, arcount;
};

#define DNS_RD     0x0100               /* recursion desired */
#define DNS_QR     0x8000               /* a response */
#define DNS_RCODE  0x000f
#define RCODE_NXDOMAIN 3
#define TYPE_A     1
#define TYPE_CNAME 5
#define TYPE_AAAA  28
#define CLASS_IN   1

/* A query for name's records of a type; returns its length, 0 if the name is bad. */
static size_t make_query(const char *name, uint16_t type, uint16_t id, uint8_t *q, size_t max)
{
	struct dns_hdr h = { htons(id), htons(DNS_RD), htons(1), 0, 0, 0 };
	size_t len = sizeof(h);
	memcpy(q, &h, sizeof(h));
	while (*name) {
		size_t l = strcspn(name, ".");
		if (l == 0 || l > 63 || len + l + 6 > max)
			return 0;
		q[len++] = l;
		memcpy(q + len, name, l);
		len += l;
		name += l;
		if (*name == '.')
			name++;
	}
	q[len++] = 0;
	q[len++] = type >> 8, q[len++] = type;
	q[len++] = 0, q[len++] = CLASS_IN;
	return len;
}

/*
 * The name at off (labels and compression pointers) as text in out if
 * out is not NULL; returns the offset after it in the message, or 0.
 */
static size_t read_name(const uint8_t *msg, size_t len, size_t off, char *out, size_t max)
{
	size_t end = 0, n = 0;
	for (int jumps = 0; off < len && jumps < 32;) {
		uint8_t l = msg[off];
		if (l == 0) {
			if (out)
				out[n ? n - 1 : 0] = '\0';
			return end ? end : off + 1;
		}
		if ((l & 0xc0) == 0xc0) {
			if (off + 1 >= len)
				return 0;
			if (!end)
				end = off + 2;
			off = (l & 0x3f) << 8 | msg[off + 1];
			jumps++;
			continue;
		}
		if (off + 1 + l > len)
			return 0;
		if (out && n + l + 1 < max) {
			memcpy(out + n, msg + off + 1, l);
			n += l;
			out[n++] = '.';
		}
		off += 1 + l;
	}
	return 0;
}

static uint16_t get16(const uint8_t *p) { return p[0] << 8 | p[1]; }

/* The answer to our query for 'type': 0 with the addresses, or an EAI_ error. */
static int parse_reply(const uint8_t *msg, size_t len, uint16_t type, struct answer *ans)
{
	struct dns_hdr h;
	int found = 0;
	if (len < sizeof(h))
		return EAI_FAIL;
	memcpy(&h, msg, sizeof(h));
	int rcode = ntohs(h.flags) & DNS_RCODE;
	if (rcode == RCODE_NXDOMAIN)
		return EAI_NONAME;
	if (rcode)
		return EAI_FAIL;
	size_t off = sizeof(h);
	for (int i = 0; i < ntohs(h.qdcount); i++) {
		if (!(off = read_name(msg, len, off, NULL, 0)) || (off += 4) > len)
			return EAI_FAIL;
	}
	for (int i = 0; i < ntohs(h.ancount); i++) {
		if (!(off = read_name(msg, len, off, NULL, 0)) || off + 10 > len)
			return EAI_FAIL;
		uint16_t rtype = get16(msg + off), class = get16(msg + off + 2);
		size_t rdlen = get16(msg + off + 8);
		off += 10;
		if (off + rdlen > len)
			return EAI_FAIL;
		if (class == CLASS_IN && rtype == type && type == TYPE_A && rdlen == 4) {
			add(ans, AF_INET, msg + off, 0);
			found++;
		} else if (class == CLASS_IN && rtype == type && type == TYPE_AAAA && rdlen == 16) {
			add(ans, AF_INET6, msg + off, 0);
			found++;
		} else if (class == CLASS_IN && rtype == TYPE_CNAME) {
			read_name(msg, len, off, ans->canon, sizeof(ans->canon));
		}
		off += rdlen;
	}
	return found ? 0 : EAI_NONAME;
}

/* One question to one server: 0, an EAI_ error, or EAI_AGAIN if it did not answer. */
static int ask(const struct in6_addr *server, const char *name, uint16_t type,
	       struct answer *ans)
{
	uint8_t q[512], r[1500];
	uint16_t id;
	sys_getrandom(&id, sizeof(id));
	size_t qlen = make_query(name, type, id, q, sizeof(q));
	if (!qlen)
		return EAI_NONAME;

	int fd = socket(AF_INET6, SOCK_DGRAM, 0);      /* (IPv4 servers too, mapped) */
	if (fd < 0)
		return EAI_SYSTEM;
	struct sockaddr_in6 sin6 = { .sin6_family = AF_INET6, .sin6_port = htons(53),
				     .sin6_addr = *server };
	struct timeval tv = { DNS_TIMEOUT, 0 };
	int err = EAI_AGAIN;
	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0 &&
	    connect(fd, (struct sockaddr *)&sin6, sizeof(sin6)) == 0 && send(fd, q, qlen, 0) >= 0) {
		ssize_t n;
		while ((n = recv(fd, r, sizeof(r), 0)) >= 0) {
			struct dns_hdr h;
			if ((size_t)n < sizeof(h))
				continue;
			memcpy(&h, r, sizeof(h));
			if (ntohs(h.id) != id || !(ntohs(h.flags) & DNS_QR))
				continue;       /* not ours */
			err = parse_reply(r, n, type, ans);
			break;
		}
	}
	close(fd);
	return err;
}

/* name's records of one type, asking each server in turn. */
static int query(const char *name, uint16_t type, struct answer *ans)
{
	struct in6_addr list[MAX_SERVERS];
	int n = servers(list), err = EAI_AGAIN;
	for (int round = 0; round < DNS_ROUNDS; round++) {
		for (int i = 0; i < n; i++) {
			err = ask(&list[i], name, type, ans);
			if (err != EAI_AGAIN && err != EAI_FAIL)
				return err;
		}
	}
	return err;
}

/* A, AAAA or both records, the preferred family's first. */
static int from_dns(const char *name, int want, struct answer *ans)
{
	uint16_t types[2] = { TYPE_A, TYPE_AAAA };
	int ntypes = 2;
	if (want == AF_INET)
		ntypes = 1;
	else if (want == AF_INET6)
		types[0] = TYPE_AAAA, ntypes = 1;
	else if (have_global6())
		types[0] = TYPE_AAAA, types[1] = TYPE_A;

	int err = EAI_NONAME;
	bool found = false;
	for (int i = 0; i < ntypes; i++) {
		int e = query(name, types[i], ans);
		if (e == 0)
			found = true;
		else if (e != EAI_NONAME || err == EAI_NONAME)
			err = e;                /* (the worst failure, if nothing is found) */
	}
	return found ? 0 : err;
}

/* ------------------------------------------------------------ getaddrinfo */

static const struct { const char *name; int port; } services[] = {
	{ "echo", 7 }, { "discard", 9 }, { "daytime", 13 }, { "ftp", 21 }, { "ssh", 22 },
	{ "telnet", 23 }, { "smtp", 25 }, { "domain", 53 }, { "http", 80 }, { "pop3", 110 },
	{ "ntp", 123 }, { "imap", 143 }, { "https", 443 },
};

static int service_port(const char *service, int flags, in_port_t *port)
{
	char *end;
	*port = 0;
	if (!service)
		return 0;
	long n = strtol(service, &end, 10);
	if (*service && !*end && n >= 0 && n <= 65535) {
		*port = htons(n);
		return 0;
	}
	if (!(flags & AI_NUMERICSERV))
		for (size_t i = 0; i < sizeof(services) / sizeof(services[0]); i++)
			if (strcmp(service, services[i].name) == 0) {
				*port = htons(services[i].port);
				return 0;
			}
	return EAI_SERVICE;
}

/* The wildcard or the loopback address, of each family wanted (IPv4's first). */
static void local(int want, bool any, struct answer *ans)
{
	in_addr_t a4 = htonl(any ? INADDR_ANY : INADDR_LOOPBACK);
	if (want != AF_INET6)
		add(ans, AF_INET, &a4, 0);
	if (want != AF_INET)
		add(ans, AF_INET6, any ? &in6addr_any : &in6addr_loopback, 0);
}

int getaddrinfo(const char *host, const char *service, const struct addrinfo *hints,
		struct addrinfo **res)
{
	struct addrinfo h = hints ? *hints : (struct addrinfo){ 0 };
	struct answer ans = { 0 };
	in_port_t port;
	int err, want = h.ai_family;

	*res = NULL;
	if (want != AF_UNSPEC && want != AF_INET && want != AF_INET6)
		return EAI_FAMILY;
	if (h.ai_socktype != 0 && h.ai_socktype != SOCK_STREAM && h.ai_socktype != SOCK_DGRAM)
		return EAI_SOCKTYPE;
	if (!host && !service)
		return EAI_NONAME;
	if ((err = service_port(service, h.ai_flags, &port)))
		return err;

	if (!host) {
		local(want, h.ai_flags & AI_PASSIVE, &ans);
	} else if ((err = numeric(host, want, &ans)) != EAI_NONAME) {
		if (err)
			return err;
	} else if (h.ai_flags & AI_NUMERICHOST) {
		return EAI_NONAME;
	} else if (strcasecmp(host, "localhost") == 0) {
		local(want, false, &ans);
	} else if (!from_hosts(host, want, &ans) && (err = from_dns(host, want, &ans))) {
		return err;
	}
	if (host && !ans.canon[0])
		strlcpy(ans.canon, host, sizeof(ans.canon));

	/* One for each address and kind of socket. */
	struct addrinfo **tail = res;
	static const int types[] = { SOCK_STREAM, SOCK_DGRAM };
	for (int i = 0; i < ans.n; i++) {
		struct addr *a = &ans.addrs[i];
		for (int t = 0; t < 2; t++) {
			if (h.ai_socktype && h.ai_socktype != types[t])
				continue;
			struct addrinfo *ai = calloc(1, sizeof(*ai) + sizeof(struct sockaddr_in6));
			if (!ai) {
				freeaddrinfo(*res);
				*res = NULL;
				return EAI_MEMORY;
			}
			if (a->family == AF_INET) {
				struct sockaddr_in *sin = (struct sockaddr_in *)(ai + 1);
				*sin = (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = port };
				memcpy(&sin->sin_addr, a->bytes, 4);
				ai->ai_addrlen = sizeof(*sin);
			} else {
				struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)(ai + 1);
				*sin6 = (struct sockaddr_in6){ .sin6_family = AF_INET6, .sin6_port = port,
							       .sin6_scope_id = a->scope };
				memcpy(&sin6->sin6_addr, a->bytes, 16);
				ai->ai_addrlen = sizeof(*sin6);
			}
			ai->ai_family = a->family;
			ai->ai_socktype = types[t];
			ai->ai_protocol = types[t] == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP;
			ai->ai_addr = (struct sockaddr *)(ai + 1);
			if (tail == res && (h.ai_flags & AI_CANONNAME) && host)
				ai->ai_canonname = strdup(ans.canon);
			*tail = ai;
			tail = &ai->ai_next;
		}
	}
	return 0;
}

void freeaddrinfo(struct addrinfo *ai)
{
	while (ai) {
		struct addrinfo *next = ai->ai_next;
		free(ai->ai_canonname);
		free(ai);
		ai = next;
	}
}

const char *gai_strerror(int err)
{
	switch (err) {
	case 0: return "Success";
	case EAI_AGAIN: return "Temporary failure in name resolution";
	case EAI_FAIL: return "Non-recoverable failure in name resolution";
	case EAI_FAMILY: return "Address family not supported";
	case EAI_SOCKTYPE: return "Socket type not supported";
	case EAI_SERVICE: return "Unknown service";
	case EAI_NONAME: return "Name or service not known";
	case EAI_MEMORY: return "Out of memory";
	case EAI_SYSTEM: return strerror(errno);
	case EAI_OVERFLOW: return "Buffer too small";
	default: return "Unknown error";
	}
}

/* ------------------------------------------------------------ getnameinfo */

int getnameinfo(const struct sockaddr *sa, socklen_t salen, char *host, socklen_t hostlen,
		char *serv, socklen_t servlen, int flags)
{
	char text[INET6_ADDRSTRLEN + IF_NAMESIZE + 2];
	in_port_t port;

	if (!sa || salen < sizeof(sa_family_t))
		return EAI_FAMILY;
	if (sa->sa_family == AF_INET && salen >= sizeof(struct sockaddr_in)) {
		const struct sockaddr_in *sin = (const void *)sa;
		inet_ntop(AF_INET, &sin->sin_addr, text, sizeof(text));
		port = sin->sin_port;
	} else if (sa->sa_family == AF_INET6 && salen >= sizeof(struct sockaddr_in6)) {
		const struct sockaddr_in6 *sin6 = (const void *)sa;
		inet_ntop(AF_INET6, &sin6->sin6_addr, text, sizeof(text));
		if (sin6->sin6_scope_id && (IN6_IS_ADDR_LINKLOCAL(&sin6->sin6_addr) ||
					    IN6_IS_ADDR_MC_LINKLOCAL(&sin6->sin6_addr))) {
			char name[IF_NAMESIZE], *end = text + strlen(text);
			if (if_indextoname(sin6->sin6_scope_id, name))
				snprintf(end, sizeof(text) - (end - text), "%%%s", name);
			else
				snprintf(end, sizeof(text) - (end - text), "%%%u", sin6->sin6_scope_id);
		}
		port = sin6->sin6_port;
	} else {
		return EAI_FAMILY;
	}

	if (host && hostlen) {
		if (flags & NI_NAMEREQD)
			return EAI_NONAME;      /* (no reverse lookups) */
		if (strlen(text) >= hostlen)
			return EAI_OVERFLOW;
		strcpy(host, text);
	}
	if (serv && servlen) {
		char num[8];
		const char *name = NULL;
		if (!(flags & NI_NUMERICSERV))
			for (size_t i = 0; i < sizeof(services) / sizeof(services[0]); i++)
				if (htons(services[i].port) == port)
					name = services[i].name;
		if (!name) {
			snprintf(num, sizeof(num), "%u", ntohs(port));
			name = num;
		}
		if (strlen(name) >= servlen)
			return EAI_OVERFLOW;
		strcpy(serv, name);
	}
	return 0;
}

/* ------------------------------------------------------- gethostbyname */

struct hostent *gethostbyname(const char *name)
{
	static struct hostent he;
	static char canon[256];
	static in_addr_t addrs[MAX_ADDRS];
	static char *list[MAX_ADDRS + 1], *aliases[1];
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM,
				  .ai_flags = AI_CANONNAME }, *res;

	if (getaddrinfo(name, NULL, &hints, &res) != 0)
		return NULL;
	int n = 0;
	for (struct addrinfo *ai = res; ai && n < MAX_ADDRS; ai = ai->ai_next) {
		addrs[n] = ((struct sockaddr_in *)ai->ai_addr)->sin_addr.s_addr;
		list[n] = (char *)&addrs[n];
		n++;
	}
	list[n] = NULL;
	strlcpy(canon, res->ai_canonname ? res->ai_canonname : name, sizeof(canon));
	freeaddrinfo(res);
	he = (struct hostent){ .h_name = canon, .h_aliases = aliases, .h_addrtype = AF_INET,
			       .h_length = 4, .h_addr_list = list };
	return &he;
}
