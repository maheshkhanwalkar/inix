/*
 * fstest: work a file system hard, checking what it reads back.
 *
 *   fstest [-k] dir     (-k: keep what it made, to look at, the sparse
 *                        file not cut)
 *
 * In a new directory under dir: hundreds of entries made and removed
 * (directories of many blocks), a large file written in order (long
 * extents), a file changed in every way while cached, a sparse file of
 * a block every other block written out of order (thousands of extents:
 * the extent tree grows and splits),
 * truncations, symbolic links short and long, hard links, renames
 * across directories; threads making, writing, reading and listing at
 * once; the file system filled, and filled again as soon as emptied
 * (blocks freed must be had again before their commit).  At the end it
 * removes everything, and the file system must have as many free blocks
 * and inodes as before.  Prints "fstest: N failed".
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

static int failures;
static char top[256];
static unsigned long bsize;
static bool keep;

static void check(const char *what, bool ok)
{
	if (!ok) {
		printf("FAIL %s (errno %d)\n", what, errno);
		failures++;
	}
}

static char *path(const char *name)
{
	static char buf[2][1024];
	static int k;
	k ^= 1;
	snprintf(buf[k], sizeof(buf[k]), "%s/%s", top, name);
	return buf[k];
}

static bool write_file(const char *name, const char *text)
{
	int fd = open(path(name), O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return false;
	bool ok = write(fd, text, strlen(text)) == (ssize_t)strlen(text);
	return close(fd) == 0 && ok;
}

static bool file_is(const char *name, const char *text)
{
	char buf[256];
	int fd = open(path(name), O_RDONLY);
	if (fd < 0)
		return false;
	ssize_t n = read(fd, buf, sizeof(buf));
	close(fd);
	return n == (ssize_t)strlen(text) && memcmp(buf, text, n) == 0;
}

static int count_entries(const char *dir)
{
	DIR *d = opendir(path(dir));
	int n = 0;
	struct dirent *e;
	if (!d)
		return -1;
	while ((e = readdir(d)))
		if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
			n++;
	closedir(d);
	return n;
}

/* Many entries: a directory of several blocks, with holes made and filled. */
static void many(void)
{
	char name[64], text[64];
	bool ok = mkdir(path("many"), 0755) == 0;
	for (int i = 0; ok && i < 600; i++) {
		snprintf(name, sizeof(name), "many/file-with-a-longish-name-%03d", i);
		ok = write_file(name, name);
	}
	check("600 files made", ok);
	for (int i = 1; ok && i < 600; i += 2) {
		snprintf(name, sizeof(name), "many/file-with-a-longish-name-%03d", i);
		ok = unlink(path(name)) == 0;
	}
	check("300 removed", ok);
	for (int i = 0; ok && i < 200; i++) {
		snprintf(name, sizeof(name), "many/g%03d", i);
		snprintf(text, sizeof(text), "g %d", i);
		ok = write_file(name, text);
	}
	check("200 more made", ok);
	check("500 listed", count_entries("many") == 500);
	ok = true;
	for (int i = 0; ok && i < 600; i += 2) {
		snprintf(name, sizeof(name), "many/file-with-a-longish-name-%03d", i);
		ok = file_is(name, name);
	}
	for (int i = 0; ok && i < 200; i++) {
		snprintf(name, sizeof(name), "many/g%03d", i);
		snprintf(text, sizeof(text), "g %d", i);
		ok = file_is(name, text);
	}
	check("and all read back", ok);
}

static unsigned char pattern(long pos)
{
	return (pos * 7 + pos / 4093) & 0xff;
}

/* A large file written in order, then cut and grown. */
static void big(void)
{
	static unsigned char buf[65536];
	const long size = 3 * 1024 * 1024;
	int fd = open(path("big"), O_RDWR | O_CREAT | O_TRUNC, 0644);
	bool ok = fd >= 0;
	for (long at = 0; ok && at < size; at += sizeof(buf)) {
		for (size_t i = 0; i < sizeof(buf); i++)
			buf[i] = pattern(at + i);
		ok = write(fd, buf, sizeof(buf)) == sizeof(buf);
	}
	check("3 MiB written", ok);
	for (long at = 0; ok && at < size; at += sizeof(buf)) {
		ok = pread(fd, buf, sizeof(buf), at) == sizeof(buf);
		for (size_t i = 0; ok && i < sizeof(buf); i++)
			ok = buf[i] == pattern(at + i);
	}
	check("and read back", ok);
	check("cut to an odd size", ftruncate(fd, 1000003) == 0);
	struct stat st;
	check("its size", fstat(fd, &st) == 0 && st.st_size == 1000003);
	ok = pread(fd, buf, 3, 1000000) == 3 && buf[2] == pattern(1000002) &&
	     pread(fd, buf, 10, 1000003) == 0;
	check("the end kept, nothing after", ok);
	/* Grown by a write further on: the gap reads as zeros. */
	ok = pwrite(fd, "end", 3, 5000000) == 3 && pread(fd, buf, 4, 2000000) == 4 &&
	     memcmp(buf, "\0\0\0\0", 4) == 0 && pread(fd, buf, 3, 5000000) == 3 &&
	     memcmp(buf, "end", 3) == 0;
	check("grown, with zeros between", ok);
	close(fd);
}

/* Whether the whole of fd holds what 'want' says (8 blocks at most). */
static bool holds(int fd, const unsigned char *want, size_t len)
{
	static unsigned char got[8 * 65536];
	return pread(fd, got, sizeof(got), 0) == (ssize_t)len && memcmp(got, want, len) == 0;
}

/*
 * A file read (so in the file data cache), then changed in every way:
 * what is read back must be what was written, never an older copy.
 */
static void cached(void)
{
	static unsigned char want[8 * 65536];
	size_t len = 6 * bsize;
	int fd = open(path("cached"), O_RDWR | O_CREAT | O_TRUNC, 0644);

	if (len > sizeof(want))
		return;
	for (size_t i = 0; i < len; i++)
		want[i] = pattern(i);
	check("cached: written", fd >= 0 && pwrite(fd, want, len, 0) == (ssize_t)len);
	check("cached: read", holds(fd, want, len));
	/* Across a block boundary, and a whole block. */
	memset(want + bsize - 10, 'a', 30);
	memset(want + 3 * bsize, 'b', bsize);
	check("cached: overwritten", pwrite(fd, want + bsize - 10, 30, bsize - 10) == 30 &&
				     pwrite(fd, want + 3 * bsize, bsize, 3 * bsize) == (ssize_t)bsize);
	check("cached: the new data read", holds(fd, want, len));
	/* Cut in the middle of a block and grown again: zeros after the cut. */
	size_t cut = bsize + bsize / 2;
	memset(want + cut, 0, len - cut);
	check("cached: cut and grown", ftruncate(fd, cut) == 0 && ftruncate(fd, len) == 0);
	check("cached: zeros after the cut", holds(fd, want, len));
	close(fd);
	/* Its blocks freed, and most likely taken by the next file. */
	check("cached: removed", unlink(path("cached")) == 0);
	for (size_t i = 0; i < len; i++)
		want[i] = ~pattern(i);
	fd = open(path("cached2"), O_RDWR | O_CREAT | O_TRUNC, 0644);
	check("cached: another written", fd >= 0 && pwrite(fd, want, len, 0) == (ssize_t)len);
	check("cached: and read", holds(fd, want, len));
	close(fd);
	check("cached: removed again", unlink(path("cached2")) == 0);
}

/* A block every other block, out of order: an extent for each. */
static void sparse(void)
{
	const int n = 1500;
	int fd = open(path("sparse"), O_RDWR | O_CREAT | O_TRUNC, 0644);
	bool ok = fd >= 0;
	unsigned char c;
	for (int i = n - 1; ok && i >= n / 2; i--)             /* backwards: in front each time */
		ok = pwrite(fd, &(unsigned char){ i & 0xff }, 1, (off_t)i * 2 * bsize) == 1;
	for (int i = 0; ok && i < n / 2; i++)
		ok = pwrite(fd, &(unsigned char){ i & 0xff }, 1, (off_t)i * 2 * bsize) == 1;
	check("1500 scattered blocks written", ok);
	int bad = -1;
	for (int i = 0; ok && i < n; i++) {
		ok = pread(fd, &c, 1, (off_t)i * 2 * bsize) == 1 && c == (i & 0xff) &&
		     (i == n - 1 || (pread(fd, &c, 1, (off_t)(i * 2 + 1) * bsize) == 1 && c == 0));
		if (!ok)
			bad = i;
	}
	if (!ok)
		printf("block %d: %#x\n", bad, c);
	check("and read back, holes and all", ok);
	if (keep) {
		close(fd);              /* left whole, to look at */
		return;
	}
	check("cut in half", ftruncate(fd, (off_t)n * bsize) == 0);
	ok = pread(fd, &c, 1, (off_t)(n - 2) * bsize) == 1 && c == ((n / 2 - 1) & 0xff);
	check("the first half kept", ok);
	check("cut to nothing", ftruncate(fd, 0) == 0);
	ok = pwrite(fd, "again", 5, 0) == 5;
	close(fd);
	check("written again", ok && file_is("sparse", "again"));
}

static void links(void)
{
	char target[300], buf[300];
	memset(target, 'x', 250);
	strcpy(target + 250, "/long/target");
	check("short symlink", symlink("short-target", path("s1")) == 0 &&
	      readlink(path("s1"), buf, sizeof(buf)) == 12 && memcmp(buf, "short-target", 12) == 0);
	ssize_t n = symlink(target, path("s2")) == 0 ? readlink(path("s2"), buf, sizeof(buf)) : -1;
	check("long symlink", n == (ssize_t)strlen(target) && memcmp(buf, target, n) == 0);
	write_file("h1", "linked");
	check("hard link made", link(path("h1"), path("h2")) == 0 && unlink(path("h1")) == 0 &&
	      file_is("h2", "linked"));
	check("renamed across directories",
	      mkdir(path("a"), 0755) == 0 && mkdir(path("b"), 0755) == 0 &&
	      mkdir(path("a/sub"), 0755) == 0 && write_file("a/sub/f", "moved") &&
	      rename(path("a/sub"), path("b/sub")) == 0 && file_is("b/sub/f", "moved") &&
	      rmdir(path("a")) == 0);
	struct stat st;
	check("link counts", stat(path("b"), &st) == 0 && st.st_nlink == 3);
}

/*
 * Threads at once, each with a file of its own in one directory: write
 * it, read it back, stat it, and list the directory, over and over.
 */
#define THREADS 4
#define ROUNDS 40

static void *worker(void *arg)
{
	long id = (long)arg;
	char name[300], buf[8192], back[8192];
	long bad = 0;

	snprintf(name, sizeof(name), "%s/t/f%ld", top, id);
	for (int round = 0; round < ROUNDS && !bad; round++) {
		size_t len = 1000 + round * 150 + id * 7;
		for (size_t i = 0; i < len; i++)
			buf[i] = (char)(id * 31 + round + i);
		int fd = open(name, O_RDWR | O_CREAT | O_TRUNC, 0644);
		struct stat st;
		if (fd < 0 || write(fd, buf, len) != (ssize_t)len ||
		    pread(fd, back, len, 0) != (ssize_t)len || memcmp(buf, back, len) != 0 ||
		    fstat(fd, &st) < 0 || st.st_size != (off_t)len)
			bad = 1 + round;
		if (fd >= 0)
			close(fd);
		char dir[300];
		snprintf(dir, sizeof(dir), "%s/t", top);
		DIR *d = opendir(dir);
		int seen = 0;
		struct dirent *e;
		while (d && (e = readdir(d)))
			seen += e->d_name[0] == 'f';
		if (d)
			closedir(d);
		if (seen < 1 || seen > THREADS)
			bad = 1000 + round;
	}
	return (void *)bad;
}

static void threads(void)
{
	pthread_t t[THREADS];
	bool ok = mkdir(path("t"), 0755) == 0;
	for (long i = 0; i < THREADS && ok; i++)
		ok = pthread_create(&t[i], NULL, worker, (void *)i) == 0;
	for (long i = 0; i < THREADS && ok; i++) {
		void *r;
		pthread_join(t[i], &r);
		if (r) {
			printf("thread %ld went wrong (at %ld)\n", i, (long)r);
			ok = false;
		}
	}
	check("threads at once", ok);
}

/* Write a file until the file system is full; its length, or -1. */
static long long fill(const char *name)
{
	static char buf[65536];
	long long len = 0;
	memset(buf, 0x5a, sizeof(buf));
	int fd = open(path(name), O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return -1;
	for (;;) {
		ssize_t n = write(fd, buf, sizeof(buf));
		if (n <= 0)
			break;
		len += n;
	}
	bool full = errno == ENOSPC;
	return close(fd) == 0 && full ? len : -1;
}

static void full(void)
{
	long long first = fill("full1");
	check("filled", first > 0 && unlink(path("full1")) == 0);
	long long again = fill("full2");
	/* (Allow for blocks of the directory and of the file's map.) */
	check("filled again at once", again > 0 && again + 64 * (long long)bsize >= first);
	int fd = open(top, O_RDONLY);
	check("emptied, and synced", unlink(path("full2")) == 0 && fd >= 0 && fsync(fd) == 0);
	close(fd);
}

/* Remove what is under 'dir' (a path from top), and it. */
static void remove_tree(const char *dir)
{
	char sub[512];
	DIR *d = opendir(path(dir));
	struct dirent *e;
	if (!d)
		return;
	while ((e = readdir(d))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		snprintf(sub, sizeof(sub), "%s/%s", dir, e->d_name);
		struct stat st;
		if (lstat(path(sub), &st) == 0 && S_ISDIR(st.st_mode))
			remove_tree(sub);
		else if (unlink(path(sub)) < 0)
			check(sub, false);
	}
	closedir(d);
	if (rmdir(path(dir)) < 0)
		check(dir, false);
}

int main(int argc, char **argv)
{
	struct statvfs before, after;
	keep = argc == 3 && strcmp(argv[1], "-k") == 0;
	if (keep) {
		argc--;
		argv++;
	}
	if (argc != 2 || statvfs(argv[1], &before) < 0) {
		fprintf(stderr, "usage: fstest dir\n");
		return 2;
	}
	bsize = before.f_bsize;
	snprintf(top, sizeof(top), "%s/fstest.%d", argv[1], getpid());
	if (mkdir(top, 0755) < 0) {
		perror(top);
		return 1;
	}
	many();
	big();
	cached();
	sparse();
	links();
	threads();
	if (!keep)
		full();
	if (keep) {
		printf("fstest: %d failed (kept %s)\n", failures, top);
		return failures != 0;
	}
	strcpy(top, argv[1]);
	char name[64];
	snprintf(name, sizeof(name), "fstest.%d", getpid());
	remove_tree(name);
	check("statvfs", statvfs(argv[1], &after) == 0);
	check("as many free inodes as before", after.f_ffree == before.f_ffree);
	/* (The directory it was in may have kept a block it grew by.) */
	check("as many free blocks as before", after.f_bfree + 1 >= before.f_bfree &&
	      after.f_bfree <= before.f_bfree);
	printf("fstest: %d failed\n", failures);
	return failures != 0;
}
