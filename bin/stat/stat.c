/* stat: show file status (of a symbolic link itself). */
#include <err.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <limits.h>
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
		if (lstat(argv[i], &st) < 0) {
			warn("%s", argv[i]);
			status = 1;
			continue;
		}
		char target[PATH_MAX];
		ssize_t n = S_ISLNK(st.st_mode) ? readlink(argv[i], target, sizeof(target) - 1) : -1;
		target[n > 0 ? n : 0] = '\0';
		printf("  File: %s%s%s\n  Size: %ld\tBlocks: %ld\tType: %s\n"
		       "Inode: %lu\tLinks: %u\tMode: %04o\tUid: %u\tGid: %u\n",
		       argv[i], n > 0 ? " -> " : "", target, (long)st.st_size, (long)st.st_blocks, type(st.st_mode),
		       (unsigned long)st.st_ino, (unsigned)st.st_nlink, st.st_mode & 07777,
		       st.st_uid, st.st_gid);
	}
	return status;
}
