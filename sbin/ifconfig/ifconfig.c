/*
 * ifconfig: show or configure network interfaces.
 *
 *   ifconfig                          every interface
 *   ifconfig en0                      one
 *   ifconfig en0 10.0.2.20 [netmask 255.255.255.0]
 *   ifconfig en0 dhcp                 get the address by DHCP again
 *   ifconfig en0 inet6 2001:db8::1/64 add an IPv6 address (/64 unless said)
 *   ifconfig en0 -inet6 2001:db8::1   remove one added so
 *   ifconfig en0 up | down
 *
 * IPv6 link-local addresses, and those made from router advertisements,
 * come by themselves.
 */
#include <err.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <arpa/inet.h>
#include <inix/inet.h>

static const char *addr(in_addr_t a)
{
	return inet_ntoa((struct in_addr){ a });
}

static void show6(const struct inet_if6 *a, const char *ifname)
{
	char buf[INET6_ADDRSTRLEN];
	if (IN6_IS_ADDR_UNSPECIFIED(&a->addr))
		return;
	printf("\tinet6 %s", inet_ntop(AF_INET6, &a->addr, buf, sizeof(buf)));
	if (IN6_IS_ADDR_LINKLOCAL(&a->addr))
		printf("%%%s", ifname);
	printf(" prefixlen %u", a->plen);
	if (a->flags & IN6_IFF_AUTOCONF)
		printf(" autoconf");
	if (a->flags & IN6_IFF_MANUAL)
		printf(" manual");
	if (a->valid != IN6_FOREVER)
		printf(" valid %u s", a->valid);
	printf("\n");
}

static void show(const struct inet_if *f)
{
	static const struct { unsigned flag; const char *name; } names[] = {
		{ IFF_UP, "UP" }, { IFF_LOOPBACK, "LOOPBACK" }, { IFF_RUNNING, "RUNNING" },
		{ IFF_DHCP, "DHCP" },
	};
	printf("%s: flags=<", f->name);
	for (size_t i = 0, first = 1; i < sizeof(names) / sizeof(names[0]); i++)
		if (f->flags & names[i].flag) {
			printf("%s%s", first ? "" : ",", names[i].name);
			first = 0;
		}
	printf("> mtu %u\n", f->mtu);
	if (!(f->flags & IFF_LOOPBACK))
		printf("\tether %02x:%02x:%02x:%02x:%02x:%02x\n", f->mac[0], f->mac[1], f->mac[2],
		       f->mac[3], f->mac[4], f->mac[5]);
	if (f->addr) {
		printf("\tinet %s", addr(f->addr));
		printf(" netmask %s", addr(f->mask));
		if (!(f->flags & IFF_LOOPBACK))
			printf(" broadcast %s", addr(f->addr | ~f->mask));
		printf("\n");
	}
	for (int i = 0; i < INET_IF_ADDRS6; i++)
		show6(&f->addr6[i], f->name);
	if (f->lease)
		printf("\tlease %lu s left\n", (unsigned long)f->lease);
	printf("\tRX packets %lu bytes %lu\n\tTX packets %lu bytes %lu dropped %lu\n",
	       (unsigned long)f->rx_packets, (unsigned long)f->rx_bytes,
	       (unsigned long)f->tx_packets, (unsigned long)f->tx_bytes,
	       (unsigned long)f->dropped);
}

static int find(const char *name, struct inet_if *f)
{
	for (int i = 0; inet_iflist(i, f) == 0; i++)
		if (strcmp(f->name, name) == 0)
			return 0;
	warnx("%s: no such interface", name);
	return -1;
}

/* Add (or remove) an IPv6 address set by hand: "addr[/plen]". */
static int set6(struct inet_if *f, const char *arg, bool add)
{
	char text[INET6_ADDRSTRLEN + 4];
	struct in6_addr a;
	int plen = 64;

	snprintf(text, sizeof(text), "%s", arg);
	char *slash = strchr(text, '/');
	if (slash) {
		*slash = '\0';
		plen = atoi(slash + 1);
	}
	if (inet_pton(AF_INET6, text, &a) != 1 || plen < 1 || plen > 128) {
		warnx("%s: not an IPv6 address", arg);
		return -1;
	}
	struct inet_if6 *free_slot = NULL;
	for (int i = 0; i < INET_IF_ADDRS6; i++) {
		struct inet_if6 *e = &f->addr6[i];
		if (IN6_ARE_ADDR_EQUAL(&e->addr, &a)) {
			if (add || !(e->flags & IN6_IFF_MANUAL)) {
				warnx("%s: %s", arg, add ? "there already" : "not set by hand");
				return -1;
			}
			*e = (struct inet_if6){ 0 };
			return 0;
		}
		if (IN6_IS_ADDR_UNSPECIFIED(&e->addr) && !free_slot)
			free_slot = e;
	}
	if (!add) {
		warnx("%s: no such address", arg);
		return -1;
	}
	if (!free_slot) {
		warnx("%s: no room for another address", arg);
		return -1;
	}
	*free_slot = (struct inet_if6){ .addr = a, .plen = plen, .flags = IN6_IFF_MANUAL };
	return 0;
}

static int usage(void)
{
	fprintf(stderr, "usage: ifconfig [interface [address [netmask mask] | dhcp | up | down |\n"
			"                           inet6 address[/prefixlen] | -inet6 address]]\n");
	return 2;
}

int main(int argc, char **argv)
{
	struct inet_if f;

	if (argc == 1) {
		int i;
		for (i = 0; inet_iflist(i, &f) == 0; i++) {
			if (i)
				printf("\n");
			show(&f);
		}
		if (i == 0 && errno != ENOENT) {
			perror("ifconfig");
			return 1;
		}
		return 0;
	}
	if (find(argv[1], &f) < 0)
		return 1;
	if (argc == 2) {
		show(&f);
		return 0;
	}
	for (int i = 2; i < argc; i++) {
		struct in_addr a;
		if (strcmp(argv[i], "up") == 0) {
			f.flags |= IFF_UP;
		} else if (strcmp(argv[i], "down") == 0) {
			f.flags &= ~IFF_UP;
		} else if (strcmp(argv[i], "dhcp") == 0) {
			f.flags |= IFF_DHCP;
		} else if ((strcmp(argv[i], "inet6") == 0 || strcmp(argv[i], "-inet6") == 0) &&
			   i + 1 < argc) {
			if (set6(&f, argv[i + 1], argv[i][0] != '-') < 0)
				return 1;
			i++;
		} else if (strcmp(argv[i], "netmask") == 0 && i + 1 < argc &&
			   inet_aton(argv[i + 1], &a)) {
			f.mask = a.s_addr;
			f.flags &= ~IFF_DHCP;
			i++;
		} else if (inet_aton(argv[i], &a)) {
			f.addr = a.s_addr;
			f.flags &= ~IFF_DHCP;
			/* A /24 unless a netmask follows. */
			if (i + 1 >= argc || strcmp(argv[i + 1], "netmask") != 0)
				f.mask = htonl(0xffffff00);
		} else {
			return usage();
		}
	}
	if (inet_ifset(&f) < 0) {
		perror("ifconfig");
		return 1;
	}
	return 0;
}
