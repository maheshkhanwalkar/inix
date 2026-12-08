/*
 * ifconfig: show or configure network interfaces.
 *
 *   ifconfig                          every interface
 *   ifconfig en0                      one
 *   ifconfig en0 10.0.2.20 [netmask 255.255.255.0]
 *   ifconfig en0 dhcp                 get the address by DHCP again
 *   ifconfig en0 up | down
 */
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

static void show(const struct inet_if *f)
{
	static const char *const names[] = { "UP", "LOOPBACK", "RUNNING", "DHCP" };
	printf("%s: flags=<", f->name);
	for (int i = 0, first = 1; i < 4; i++)
		if (f->flags & (1u << i)) {
			printf("%s%s", first ? "" : ",", names[i]);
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
	fprintf(stderr, "ifconfig: %s: no such interface\n", name);
	return -1;
}

static int usage(void)
{
	fprintf(stderr, "usage: ifconfig [interface [address [netmask mask] | dhcp | up | down]]\n");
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
