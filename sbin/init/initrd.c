/*
 * The initrd, for starting the first servers before any file system
 * exists.  It is a POSIX ustar archive: 512 byte headers, each followed
 * by the file's data padded to 512 bytes.
 */
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <inix/sys.h>
#include "init.h"

static const char *initrd;
static size_t initrd_size;

void initrd_init(void)
{
	struct sys_bootinfo bi;
	long r;

	if ((r = sys_bootinfo(&bi)) < 0 ||
	    (r = sys_vm_map_phys(DEVRES_ROOT_MEM, bi.initrd_phys & ~0xffful,
				 bi.initrd_size + (bi.initrd_phys & 0xfff), MAP_CACHED)) < 0) {
		syslog(LOG_ERR, "cannot map the initrd: %ld", r);
		return;
	}
	initrd = (const char *)r + (bi.initrd_phys & 0xfff);
	initrd_size = bi.initrd_size;
}

const void *initrd_find(const char *path, size_t *size)
{
	const char *p = initrd, *end = initrd + initrd_size;

	while (p && p + 512 <= end && p[0]) {
		const char *name = p;
		size_t len = strtoul(p + 124, NULL, 8);
		while (name[0] == '.' && name[1] == '/')
			name += 2;
		if (strncmp(name, path, 100) == 0 && (p[156] == '0' || p[156] == '\0')) {
			*size = len;
			return p + 512;
		}
		p += 512 + ((len + 511) & ~(size_t)511);
	}
	return NULL;
}
