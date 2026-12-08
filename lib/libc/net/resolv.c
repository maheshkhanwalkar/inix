/*
 * Host names to addresses: numeric addresses, "localhost", /etc/hosts,
 * then the domain name system.  The name servers are those listed in
 * /etc/resolv.conf ("nameserver 1.2.3.4" lines) or, without that file,
 * the ones DHCP gave the Internet server.  Queries ask for A records
 * over UDP, twice round the servers, waiting two seconds for each.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <inix/inet.h>
#include <inix/sys.h>

#define MAX_ADDRS   16
#define MAX_SERVERS 3
#define DNS_TIMEOUT 2                   /* seconds per question */
#define DNS_ROUNDS  2

struct answer {
	int n;
	in_addr_t addrs[MAX_ADDRS];
	char canon[256];
};

/* ------------------------------------------------------- local sources */

static int servers(in_addr_t out[MAX_SERVERS])
{
	int n = 0;
	FILE *f = fopen("/etc/resolv.conf", "r");
	if (f) {
		char line[256], addr[64];
		while (n < MAX_SERVERS && fgets(line, sizeof(line), f))
			if (sscanf(line, "nameserver %63s", addr) == 1 && inet_aton(addr, NULL))
				out[n++] = inet_addr(addr);
		fclose(f);
		if (n)
			return n;
	}
	struct inet_conf conf;
	if (inet_getconf(&conf) == 0)
		for (int i = 0; i < 2; i++)
			if (conf.dns[i])
				out[n++] = conf.dns[i];
	return n;
}

/* /etc/hosts: "address name alias...", # for comments. */
static bool from_hosts(const char *name, struct answer *ans)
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
		struct in_addr a;
		if (!addr || !inet_aton(addr, &a))
			continue;
		for (char *w = strtok(NULL, " \t\n"); w; w = strtok(NULL, " \t\n")) {
			if (strcasecmp(w, name) == 0) {
				if (!ans->n)
					strlcpy(ans->canon, w, sizeof(ans->canon));
				ans->addrs[ans->n++] = a.s_addr;
				break;
			}
		}
	}
	fclose(f);
	return ans->n > 0;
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
#define CLASS_IN   1

/* A query for name's A records; returns its length, 0 if the name is bad. */
static size_t make_query(const char *name, uint16_t id, uint8_t *q, size_t max)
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
	q[len++] = 0, q[len++] = TYPE_A;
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

/* The answer to our query: 0 with the addresses, or an EAI_ error. */
static int parse_reply(const uint8_t *msg, size_t len, struct answer *ans)
{
	struct dns_hdr h;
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
	for (int i = 0; i < ntohs(h.ancount) && ans->n < MAX_ADDRS; i++) {
		if (!(off = read_name(msg, len, off, NULL, 0)) || off + 10 > len)
			return EAI_FAIL;
		uint16_t type = get16(msg + off), class = get16(msg + off + 2);
		size_t rdlen = get16(msg + off + 8);
		off += 10;
		if (off + rdlen > len)
			return EAI_FAIL;
		if (class == CLASS_IN && type == TYPE_A && rdlen == 4)
			memcpy(&ans->addrs[ans->n++], msg + off, 4);
		else if (class == CLASS_IN && type == TYPE_CNAME)
			read_name(msg, len, off, ans->canon, sizeof(ans->canon));
		off += rdlen;
	}
	return ans->n ? 0 : EAI_NONAME;
}

/* One question to one server: 0, an EAI_ error, or EAI_AGAIN if it did not answer. */
static int ask(in_addr_t server, const char *name, struct answer *ans)
{
	uint8_t q[512], r[1500];
	uint16_t id;
	sys_getrandom(&id, sizeof(id));
	size_t qlen = make_query(name, id, q, sizeof(q));
	if (!qlen)
		return EAI_NONAME;

	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return EAI_SYSTEM;
	struct sockaddr_in sin = { .sin_family = AF_INET, .sin_port = htons(53),
				   .sin_addr = { server } };
	struct timeval tv = { DNS_TIMEOUT, 0 };
	int err = EAI_AGAIN;
	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0 &&
	    connect(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0 && send(fd, q, qlen, 0) >= 0) {
		ssize_t n;
		while ((n = recv(fd, r, sizeof(r), 0)) >= 0) {
			struct dns_hdr h;
			if ((size_t)n < sizeof(h))
				continue;
			memcpy(&h, r, sizeof(h));
			if (ntohs(h.id) != id || !(ntohs(h.flags) & DNS_QR))
				continue;       /* not ours */
			err = parse_reply(r, n, ans);
			break;
		}
	}
	close(fd);
	return err;
}

static int from_dns(const char *name, struct answer *ans)
{
	in_addr_t list[MAX_SERVERS];
	int n = servers(list), err = EAI_AGAIN;
	if (n == 0)
		return EAI_AGAIN;
	for (int round = 0; round < DNS_ROUNDS; round++) {
		for (int i = 0; i < n; i++) {
			err = ask(list[i], name, ans);
			if (err != EAI_AGAIN && err != EAI_FAIL)
				return err;
		}
	}
	return err;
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

int getaddrinfo(const char *host, const char *service, const struct addrinfo *hints,
		struct addrinfo **res)
{
	struct addrinfo h = hints ? *hints : (struct addrinfo){ 0 };
	struct answer ans = { 0 };
	in_port_t port;
	int err;

	*res = NULL;
	if (h.ai_family != AF_UNSPEC && h.ai_family != AF_INET)
		return EAI_FAMILY;
	if (h.ai_socktype != 0 && h.ai_socktype != SOCK_STREAM && h.ai_socktype != SOCK_DGRAM)
		return EAI_SOCKTYPE;
	if (!host && !service)
		return EAI_NONAME;
	if ((err = service_port(service, h.ai_flags, &port)))
		return err;

	struct in_addr a;
	if (!host) {
		ans.addrs[ans.n++] = h.ai_flags & AI_PASSIVE ? INADDR_ANY : htonl(INADDR_LOOPBACK);
	} else if (inet_aton(host, &a)) {
		ans.addrs[ans.n++] = a.s_addr;
	} else if (h.ai_flags & AI_NUMERICHOST) {
		return EAI_NONAME;
	} else if (strcasecmp(host, "localhost") == 0) {
		ans.addrs[ans.n++] = htonl(INADDR_LOOPBACK);
	} else if (!from_hosts(host, &ans) && (err = from_dns(host, &ans))) {
		return err;
	}
	if (host && !ans.canon[0])
		strlcpy(ans.canon, host, sizeof(ans.canon));

	/* One for each address and kind of socket. */
	struct addrinfo **tail = res;
	static const int types[] = { SOCK_STREAM, SOCK_DGRAM };
	for (int i = 0; i < ans.n; i++) {
		for (int t = 0; t < 2; t++) {
			if (h.ai_socktype && h.ai_socktype != types[t])
				continue;
			struct addrinfo *ai = calloc(1, sizeof(*ai) + sizeof(struct sockaddr_in));
			if (!ai) {
				freeaddrinfo(*res);
				*res = NULL;
				return EAI_MEMORY;
			}
			struct sockaddr_in *sin = (struct sockaddr_in *)(ai + 1);
			*sin = (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = port,
						     .sin_addr = { ans.addrs[i] } };
			ai->ai_family = AF_INET;
			ai->ai_socktype = types[t];
			ai->ai_protocol = types[t] == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP;
			ai->ai_addrlen = sizeof(*sin);
			ai->ai_addr = (struct sockaddr *)sin;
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
	default: return "Unknown error";
	}
}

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
