/* reboot: restart the system cleanly (root only); see shutdown. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/reboot.h>

int main(void)
{
	if (getuid() != 0) {
		fprintf(stderr, "reboot: only root may do that\n");
		return 1;
	}
	reboot(RB_AUTOBOOT);
	fprintf(stderr, "reboot: %s\n", strerror(errno));
	return 1;
}
