/* Interface names: the network server's list (<inix/inet.h>), from 1. */
#include <errno.h>
#include <string.h>
#include <net/if.h>
#include <inix/inet.h>

char *if_indextoname(unsigned index, char *name)
{
	struct inet_if f;
	if (index == 0 || inet_iflist(index - 1, &f) < 0) {
		errno = ENXIO;
		return NULL;
	}
	memcpy(name, f.name, IF_NAMESIZE);
	name[IF_NAMESIZE - 1] = '\0';
	return name;
}
