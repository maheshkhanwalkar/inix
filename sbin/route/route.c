/*
 * route: show the routing table, or set the default routes.
 *
 *   route                                     the routes
 *   route add default 10.0.2.2                set the default gateway
 *   route delete default
 *   route add -inet6 default fe80::1%en0      set the IPv6 default router
 *   route delete -inet6 default               (back to router advertisements)
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <inix/inet.h>

static const char *addr(in_addr_t a)
{
	return inet_ntoa((struct in_addr){ a });
}

static const char *addr6(const struct in6_addr *a)
{
	static char buf[INET6_ADDRSTRLEN];
	return inet_ntop(AF_INET6, a, buf, sizeof(buf));
}

static int usage(void)
{
	fprintf(stderr, "usage: route [add default gateway | delete default |\n"
			"              add -inet6 default router%%interface | delete -inet6 default]\n");
	return 2;
}

static void show(const struct inet_conf *conf)
{
	struct inet_if f;
	char net[INET6_ADDRSTRLEN + 8], ifname[IF_NAMESIZE] = "?";

	printf("%-26s %-26s %s\n", "Destination", "Gateway", "Interface");
	for (int i = 0; inet_iflist(i, &f) == 0; i++) {
		if (!(f.flags & IFF_UP))
			continue;
		if (f.addr) {
			snprintf(net, sizeof(net), "%s/%d", addr(f.addr & f.mask),
				 __builtin_popcount(f.mask));
			printf("%-26s %-26s %s\n", net, "-", f.name);
		}
	}
	if (conf->gateway) {
		/* (the interface is the one whose subnet holds the gateway) */
		const char *via = "?";
		static char name[8];
		for (int i = 0; inet_iflist(i, &f) == 0; i++)
			if (f.addr && ((f.addr ^ conf->gateway) & f.mask) == 0 &&
			    !(f.flags & IFF_LOOPBACK)) {
				strcpy(name, f.name);
				via = name;
			}
		printf("%-26s %-26s %s\n", "default", addr(conf->gateway), via);
	}

	/* IPv6: the prefixes on each link. */
	for (int i = 0; inet_iflist(i, &f) == 0; i++) {
		if (!(f.flags & IFF_UP))
			continue;
		for (int j = 0; j < INET_IF_ADDRS6; j++) {
			struct inet_if6 *a = &f.addr6[j];
			if (IN6_IS_ADDR_UNSPECIFIED(&a->addr) ||
			    (!(a->flags & IN6_IFF_ONLINK) && a->plen != 128))
				continue;
			struct in6_addr p = a->addr;
			for (int b = a->plen; b < 128; b++)
				p.s6_addr[b / 8] &= ~(0x80 >> (b % 8));
			snprintf(net, sizeof(net), "%s/%d", addr6(&p), a->plen);
			printf("%-26s %-26s %s\n", net, "-", f.name);
		}
	}
	if (conf->gateway6_if) {
		char gw[INET6_ADDRSTRLEN + IF_NAMESIZE + 2];
		if_indextoname(conf->gateway6_if, ifname);
		snprintf(gw, sizeof(gw), "%s%%%s", addr6(&conf->gateway6), ifname);
		printf("%-26s %-26s %s", "default", gw, ifname);
		if (conf->gateway6_left != IN6_FOREVER)
			printf("  (advertised, %u s left)", conf->gateway6_left);
		printf("\n");
	}

	for (int i = 0; i < 2; i++)
		if (conf->dns[i])
			printf("(name server %s, from DHCP)\n", addr(conf->dns[i]));
	for (int i = 0; i < 2; i++)
		if (!IN6_IS_ADDR_UNSPECIFIED(&conf->dns6[i]))
			printf("(name server %s, from router advertisements)\n",
			       addr6(&conf->dns6[i]));
}

/* "fe80::1%en0": the address and the interface's index. */
static int parse6(const char *arg, struct in6_addr *a, uint32_t *index)
{
	char text[INET6_ADDRSTRLEN + IF_NAMESIZE + 2];
	snprintf(text, sizeof(text), "%s", arg);
	char *pct = strchr(text, '%');
	if (!pct)
		return -1;
	*pct = '\0';
	if (inet_pton(AF_INET6, text, a) != 1 || !(*index = if_nametoindex(pct + 1)))
		return -1;
	return 0;
}

int main(int argc, char **argv)
{
	struct inet_conf conf;

	if (inet_getconf(&conf) < 0) {
		perror("route");
		return 1;
	}
	if (argc == 1) {
		show(&conf);
		return 0;
	}
	bool add = strcmp(argv[1], "add") == 0, del = strcmp(argv[1], "delete") == 0;
	bool v6 = argc > 2 && strcmp(argv[2], "-inet6") == 0;
	int n = argc - v6;                      /* (arguments but -inet6) */
	char **args = v6 ? (char *[]){ argv[0], argv[1], argv[3], argc > 4 ? argv[4] : NULL }
			 : argv;
	if ((!add && !del) || n < 3 || strcmp(args[2], "default") != 0 ||
	    n != (add ? 4 : 3))
		return usage();

	if (v6 && add) {
		if (parse6(args[3], &conf.gateway6, &conf.gateway6_if) < 0) {
			fprintf(stderr, "route: %s: not an address%%interface\n", args[3]);
			return 2;
		}
		conf.gateway6_left = IN6_FOREVER;       /* (by hand) */
	} else if (v6) {
		conf.gateway6 = in6addr_any;
		conf.gateway6_if = 0;
	} else if (add) {
		struct in_addr a;
		if (!inet_aton(args[3], &a))
			return usage();
		conf.gateway = a.s_addr;
	} else {
		conf.gateway = 0;
	}
	if (inet_setconf(&conf) < 0) {
		perror("route");
		return 1;
	}
	return 0;
}
