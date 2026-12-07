/* stat: show file status. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static const char *type(mode_t m)
{
	return S_ISDIR(m) ? "directory" : S_ISREG(m) ? "regular file" :
	       S_ISCHR(m) ? "character device" : S_ISBLK(m) ? "block device" :
	       S_ISLNK(m) ? "symbolic link" : "other";
}

int main(int argc, char **argv)
{
	int status = 0;
	for (int i = 1; i < argc; i++) {
		struct stat st;
		if (stat(argv[i], &st) < 0) {
			fprintf(stderr, "stat: %s: %s\n", argv[i], strerror(errno));
			status = 1;
			continue;
		}
		printf("  File: %s\n  Size: %ld\tBlocks: %ld\tType: %s\n"
		       "Inode: %lu\tLinks: %u\tMode: %04o\tUid: %u\tGid: %u\n",
		       argv[i], (long)st.st_size, (long)st.st_blocks, type(st.st_mode),
		       (unsigned long)st.st_ino, st.st_nlink, st.st_mode & 07777,
		       st.st_uid, st.st_gid);
	}
	return status;
}
