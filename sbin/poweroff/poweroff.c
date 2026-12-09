/* poweroff: turn the machine off cleanly (root only); see shutdown. */
#include <err.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/reboot.h>

int main(void)
{
	if (getuid() != 0)
		errx(1, "only root may do that");
	reboot(RB_POWEROFF);
	err(1, NULL);
}
