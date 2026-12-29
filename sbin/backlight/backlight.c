/*
 * backlight: a built-in panel's brightness (DRM_IOCTL_INIX_BACKLIGHT,
 * of /dev/dri/card0's outputs: the first that has one).
 *
 *   backlight            say it, as a percentage
 *   backlight N[%]       make it N percent (root, or the master)
 *   backlight +N | -N    N percent more, or less
 *
 * 0% is the dimmest it goes, not off.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <inix/drm.h>
#include <drm/drm_mode.h>

#define MAX_CONNS 16

static unsigned percent(uint32_t level, uint32_t max)
{
	return max ? (level * 100 + max / 2) / max : 0;
}

static int usage(void)
{
	fprintf(stderr, "usage: backlight [N[%%] | +N | -N]\n");
	return 2;
}

int main(int argc, char **argv)
{
	long want = -1, delta = 0;
	if (argc > 2)
		return usage();
	if (argc == 2) {
		char *end;
		const char *s = argv[1];
		long v = strtol(s, &end, 10);
		if (end == s || (*end && strcmp(end, "%") != 0) || v < -100 || v > 100)
			return usage();
		if (*s == '+' || *s == '-')
			delta = v;
		else
			want = v;
	}

	/* (For reading only: so not the master, which would take the console's screen.) */
	int fd = open("/dev/dri/card0", O_RDONLY | O_CLOEXEC);
	uint32_t conns[MAX_CONNS];
	struct drm_mode_card_res res = { .connector_id_ptr = (uintptr_t)conns,
					 .count_connectors = MAX_CONNS };
	if (fd < 0 || ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
		perror("backlight: /dev/dri/card0");
		return 1;
	}
	for (unsigned i = 0; i < res.count_connectors && i < MAX_CONNS; i++) {
		struct drm_inix_backlight b = { .connector_id = conns[i] };
		if (ioctl(fd, DRM_IOCTL_INIX_BACKLIGHT, &b) < 0)
			continue;
		if (argc == 2) {
			long p = want >= 0 ? want : (long)percent(b.level, b.max) + delta;
			p = p < 0 ? 0 : p > 100 ? 100 : p;
			b.set = 1;
			b.level = (uint32_t)((p * b.max + 50) / 100);
			if (ioctl(fd, DRM_IOCTL_INIX_BACKLIGHT, &b) < 0) {
				perror("backlight");
				return 1;
			}
		}
		printf("%u%%\n", percent(b.level, b.max));
		return 0;
	}
	fprintf(stderr, "backlight: no display here has one\n");
	return 1;
}
