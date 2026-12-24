/* Interface names: the network server's list (<inix/inet.h>), from 1. */
#include <errno.h>
#include <string.h>
#include <net/if.h>
#include <inix/inet.h>

unsigned if_nametoindex(const char *name)
{
	struct inet_if f;
	for (int i = 0; inet_iflist(i, &f) == 0; i++)
		if (strncmp(f.name, name, sizeof(f.name)) == 0)
			return i + 1;
	errno = ENXIO;
	return 0;
}
