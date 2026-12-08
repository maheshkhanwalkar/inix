/*
 * route: show the routing table, or set the default route.
 *
 *   route                            the routes
 *   route add default 10.0.2.2       set the default gateway
 *   route delete default
 */
#include <stdio.h>
#include <string.h>
#include <arpa/inet.h>
#include <inix/inet.h>

static const char *addr(in_addr_t a)
{
	return inet_ntoa((struct in_addr){ a });
}

static int usage(void)
{
	fprintf(stderr, "usage: route [add default gateway | delete default]\n");
	return 2;
}

int main(int argc, char **argv)
{
	struct inet_conf conf;
	struct inet_if f;

	if (inet_getconf(&conf) < 0) {
		perror("route");
		return 1;
	}
	if (argc == 1) {
		printf("%-18s %-16s %s\n", "Destination", "Gateway", "Interface");
		for (int i = 0; inet_iflist(i, &f) == 0; i++) {
			if (!f.addr || !(f.flags & IFF_UP))
				continue;
			char net[24];
			snprintf(net, sizeof(net), "%s/%d", addr(f.addr & f.mask),
				 __builtin_popcount(f.mask));
			printf("%-18s %-16s %s\n", net, "-", f.name);
		}
		if (conf.gateway) {
			/* (the interface is the one whose subnet holds the gateway) */
			const char *via = "?";
			static char name[8];
			for (int i = 0; inet_iflist(i, &f) == 0; i++)
				if (f.addr && ((f.addr ^ conf.gateway) & f.mask) == 0 &&
				    !(f.flags & IFF_LOOPBACK)) {
					strcpy(name, f.name);
					via = name;
				}
			printf("%-18s %-16s %s\n", "default", addr(conf.gateway), via);
		}
		for (int i = 0; i < 2; i++)
			if (conf.dns[i])
				printf("(name server %s, from DHCP)\n", addr(conf.dns[i]));
		return 0;
	}
	if (argc == 4 && strcmp(argv[1], "add") == 0 && strcmp(argv[2], "default") == 0) {
		struct in_addr a;
		if (!inet_aton(argv[3], &a))
			return usage();
		conf.gateway = a.s_addr;
	} else if (argc == 3 && strcmp(argv[1], "delete") == 0 &&
		   strcmp(argv[2], "default") == 0) {
		conf.gateway = 0;
	} else {
		return usage();
	}
	if (inet_setconf(&conf) < 0) {
		perror("route");
		return 1;
	}
	return 0;
}
