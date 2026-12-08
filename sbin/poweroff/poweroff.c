/* poweroff: turn the machine off cleanly (root only); see shutdown. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/reboot.h>

int main(void)
{
	if (getuid() != 0) {
		fprintf(stderr, "poweroff: only root may do that\n");
		return 1;
	}
	reboot(RB_POWEROFF);
	fprintf(stderr, "poweroff: %s\n", strerror(errno));
	return 1;
}
