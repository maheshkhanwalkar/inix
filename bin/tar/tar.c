/*
 * tar: make, list and extract archives.
 *
 *   tar -c [-vz] [-f archive] [-C dir] [--owner=user] [--group=group]
 *          [--numeric-owner] file ...
 *   tar -t [-vz] [-f archive] [file ...]
 *   tar -x [-vzpkm] [-f archive] [-C dir] [file ...]
 *
 * The first argument may leave out the dash, as tar xzf a.tgz.  The
 * format is POSIX ustar: 512-byte blocks, a header for each file and
 * its data after, padded to a block, and two zero blocks at the end.
 * A name or link too long for the header gets a pax extended header
 * (path=, linkpath=) before it; on reading, pax headers and GNU long
 * names (L and K) are understood, other extensions skipped.
 *
 * -z compresses through gzip; a gzip archive is noticed when read
 * whatever the options.  Without -f, the archive is standard input or
 * output.  Extracting, names are made relative (a leading / and any ..
 * are refused), owners are kept if root, and modes (less the umask
 * unless -p or root) and times (unless -m).  -k keeps existing files.
 *
 * Making an archive, --owner and --group (names or numbers, as GNU tar's)
 * record that owner for every file, as packages want (root's, whoever
 * built them); --numeric-owner records numbers only, no names.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>

extern char **environ;

#define BLOCK 512

struct ustar {
	char name[100], mode[8], uid[8], gid[8], size[12], mtime[12], chksum[8], typeflag;
	char linkname[100], magic[6], version[2], uname[32], gname[32];
	char devmajor[8], devminor[8], prefix[155], pad[12];
};
_Static_assert(sizeof(struct ustar) == BLOCK, "a ustar header is a block");

static char mode_op;
static bool verbose, gz, keep_old, same_perms, no_mtime;
static const char *archive, *chdir_to;
static char **patterns;
static int npatterns;
static int status;
static FILE *arc;
static pid_t gzip_pid;
static uint64_t blocks_written;
static dev_t arc_dev;
static ino_t arc_ino;

static void warn_(const char *what, const char *why)
{
	fprintf(stderr, "tar: %s: %s\n", what, why);
	status = 1;
}

static void die(const char *what, const char *why)
{
	fprintf(stderr, "tar: %s: %s\n", what, why);
	exit(2);
}

/* ------------------------------------------------------------ the archive */

/*
 * gzip in the middle: run it with fd as its input (reading) or output
 * (writing), and give back the other end of a pipe.
 */
static int through_gzip(int fd, bool writing)
{
	int p[2];
	if (pipe(p) < 0)
		die("pipe", strerror(errno));
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, writing ? p[0] : fd, 0);
	posix_spawn_file_actions_adddup2(&fa, writing ? fd : p[1], 1);
	posix_spawn_file_actions_addclose(&fa, p[0]);
	posix_spawn_file_actions_addclose(&fa, p[1]);
	char *argv[] = { "gzip", writing ? "-c" : "-dc", NULL };
	int e = posix_spawnp(&gzip_pid, "gzip", &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	if (e)
		die("gzip", strerror(e));
	close(writing ? p[0] : p[1]);
	if (fd > 2)
		close(fd);
	return writing ? p[1] : p[0];
}

static void open_archive(bool writing)
{
	int fd;
	if (!archive || strcmp(archive, "-") == 0) {
		fd = dup(writing ? STDOUT_FILENO : STDIN_FILENO);
		if (writing && !gz && isatty(fd))
			die("refusing to write an archive to a terminal", "use -f");
	} else {
		fd = writing ? open(archive, O_WRONLY | O_CREAT | O_TRUNC, 0666) : open(archive, O_RDONLY);
		if (fd < 0)
			die(archive, strerror(errno));
	}
	struct stat st;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
		arc_dev = st.st_dev;
		arc_ino = st.st_ino;
	}
	/* Reading a gzip file: noticed by its magic number (a seekable file only). */
	if (!writing && !gz && S_ISREG(st.st_mode)) {
		unsigned char magic[2];
		if (pread(fd, magic, 2, 0) == 2 && magic[0] == 0x1f && magic[1] == 0x8b)
			gz = true;
	}
	if (gz)
		fd = through_gzip(fd, writing);
	arc = fdopen(fd, writing ? "wb" : "rb");
	if (!arc)
		die("archive", strerror(errno));
}

static void close_archive(void)
{
	if (fclose(arc) == EOF)
		warn_("archive", strerror(errno));
	if (gzip_pid) {
		int st;
		waitpid(gzip_pid, &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
			warn_("gzip", "failed");
	}
}

static bool read_block(void *b)
{
	size_t n = fread(b, 1, BLOCK, arc);
	if (n == BLOCK)
		return true;
	if (n != 0 || ferror(arc))
		warn_("archive", ferror(arc) ? strerror(errno) : "unexpected end");
	return false;
}

static void write_block(const void *b)
{
	if (fwrite(b, 1, BLOCK, arc) != BLOCK)
		die("archive", strerror(errno));
	blocks_written++;
}

/* ------------------------------------------------------------ headers */

/* len - 1 octal digits and a NUL; too big for that, GNU's base 256. */
static void octal(char *field, size_t len, uint64_t v)
{
	uint64_t rest = v;
	field[len - 1] = '\0';
	for (size_t i = len - 1; i-- > 0; rest >>= 3)
		field[i] = '0' + (rest & 7);
	if (rest) {
		for (size_t i = len; i-- > 1; v >>= 8)
			field[i] = v & 0xff;
		field[0] = (char)0x80;
	}
}

static uint64_t from_octal(const char *field, size_t len)
{
	/* (GNU's base-256, for big numbers: the top bit of the first byte.) */
	if ((unsigned char)field[0] & 0x80) {
		uint64_t v = (unsigned char)field[0] & 0x7f;
		for (size_t i = 1; i < len; i++)
			v = v << 8 | (unsigned char)field[i];
		return v;
	}
	uint64_t v = 0;
	size_t i = 0;
	while (i < len && field[i] == ' ')
		i++;
	for (; i < len && field[i] >= '0' && field[i] <= '7'; i++)
		v = v * 8 + (field[i] - '0');
	return v;
}

static unsigned checksum(const struct ustar *h)
{
	const unsigned char *p = (const void *)h;
	unsigned sum = 0;
	for (int i = 0; i < BLOCK; i++)
		sum += i >= 148 && i < 156 ? ' ' : p[i];
	return sum;
}

static void finish_header(struct ustar *h)
{
	memcpy(h->magic, "ustar", 6);
	memcpy(h->version, "00", 2);
	snprintf(h->chksum, sizeof(h->chksum), "%06o", checksum(h));
	h->chksum[7] = ' ';
}

/* A pax record: "len key=value\n", len counting itself. */
static size_t pax_record(char *buf, size_t room, const char *key, const char *value)
{
	size_t body = strlen(key) + strlen(value) + 3, len = body + 1;
	while (snprintf(NULL, 0, "%zu", len) + body != len)
		len++;
	return snprintf(buf, room, "%zu %s=%s\n", len, key, value);
}

/* ------------------------------------------------------------ creating */

static bool split_name(struct ustar *h, const char *name)
{
	size_t n = strlen(name);
	if (n <= 100) {
		memcpy(h->name, name, n);
		return true;
	}
	/* prefix/name, split at a slash. */
	for (const char *s = name + n - 1; s > name; s--) {
		if (*s != '/')
			continue;
		size_t plen = s - name, rest = n - plen - 1;
		if (plen <= 155 && rest <= 100 && rest > 0) {
			memcpy(h->prefix, name, plen);
			memcpy(h->name, s + 1, rest);
			return true;
		}
		if (plen < n - 101)
			break;
	}
	return false;
}

static void write_pax(const char *name, const char *path, const char *linkpath)
{
	char data[3 * PATH_MAX];
	size_t len = 0;
	if (path)
		len += pax_record(data + len, sizeof(data) - len, "path", path);
	if (linkpath)
		len += pax_record(data + len, sizeof(data) - len, "linkpath", linkpath);
	struct ustar h;
	memset(&h, 0, sizeof(h));
	snprintf(h.name, sizeof(h.name), "PaxHeaders/%.80s", name);
	octal(h.mode, sizeof(h.mode), 0644);
	octal(h.uid, sizeof(h.uid), 0);
	octal(h.gid, sizeof(h.gid), 0);
	octal(h.size, sizeof(h.size), len);
	octal(h.mtime, sizeof(h.mtime), 0);
	h.typeflag = 'x';
	finish_header(&h);
	write_block(&h);
	for (size_t at = 0; at < len; at += BLOCK) {
		char b[BLOCK] = { 0 };
		memcpy(b, data + at, len - at < BLOCK ? len - at : BLOCK);
		write_block(b);
	}
}

/* Files seen with several links: the first's name, for the others. */
struct link {
	dev_t dev;
	ino_t ino;
	char *name;
};
static struct link *links;
static size_t nlinks;

static const char *seen_link(const struct stat *st, const char *name)
{
	for (size_t i = 0; i < nlinks; i++)
		if (links[i].dev == st->st_dev && links[i].ino == st->st_ino)
			return links[i].name;
	links = realloc(links, (nlinks + 1) * sizeof(*links));
	links[nlinks++] = (struct link){ st->st_dev, st->st_ino, strdup(name) };
	return NULL;
}

static void add(const char *path);

static void add_dir(const char *path)
{
	DIR *d = opendir(path);
	if (!d) {
		warn_(path, strerror(errno));
		return;
	}
	struct dirent *e;
	char **names = NULL;
	size_t n = 0;
	while ((e = readdir(d))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		names = realloc(names, (n + 1) * sizeof(*names));
		names[n++] = strdup(e->d_name);
	}
	closedir(d);
	size_t len = strlen(path);
	for (size_t i = 0; i < n; i++) {
		size_t size = len + strlen(names[i]) + 2;
		char *sub = malloc(size);
		if (!sub)
			die(path, strerror(errno));
		snprintf(sub, size, "%s%s%s", path, len && path[len - 1] == '/' ? "" : "/",
			 names[i]);
		add(sub);
		free(sub);
		free(names[i]);
	}
	free(names);
}

/* --owner and --group: the id recorded for every file, if set. */
static struct { bool set; unsigned id; } owner, group;
static bool numeric_owner;

/* A user's or group's name or number. */
static void set_id(const char *opt, const char *s, bool is_group)
{
	char *end;
	struct passwd *pw = is_group ? NULL : getpwnam(s);
	struct group *gr = is_group ? getgrnam(s) : NULL;
	unsigned id = pw ? pw->pw_uid : gr ? gr->gr_gid : (unsigned)strtoul(s, &end, 10);
	if (!pw && !gr && (!*s || *end))
		die(opt, is_group ? "no such group" : "no such user");
	if (is_group)
		group.set = true, group.id = id;
	else
		owner.set = true, owner.id = id;
}

/*
 * Write one file's header and data; true if it is a directory, to add
 * what is in it.  Not inlined in add: its buffers (about 10 KiB) are not
 * to stay on the stack while add recurses, for each directory deep.
 */
static __attribute__((noinline)) bool add_one(const char *path)
{
	struct stat st;
	if (lstat(path, &st) < 0) {
		warn_(path, strerror(errno));
		return false;
	}
	if (st.st_dev == arc_dev && st.st_ino == arc_ino && arc_ino) {
		warn_(path, "is the archive; not dumped");
		return false;
	}
	/* The name as stored: no leading /, directories ending in /. */
	const char *name = path;
	while (*name == '/')
		name++;
	if (!*name)
		name = ".";
	char stored[PATH_MAX + 1];
	snprintf(stored, sizeof(stored), "%s%s", name,
		 S_ISDIR(st.st_mode) && name[strlen(name) - 1] != '/' ? "/" : "");

	struct ustar h;
	memset(&h, 0, sizeof(h));
	char target[PATH_MAX] = "";
	uint64_t size = 0;
	const char *first = NULL;
	if (S_ISREG(st.st_mode)) {
		if (st.st_nlink > 1 && (first = seen_link(&st, stored))) {
			h.typeflag = '1';
			snprintf(target, sizeof(target), "%s", first);
		} else {
			h.typeflag = '0';
			size = st.st_size;
		}
	} else if (S_ISDIR(st.st_mode)) {
		h.typeflag = '5';
	} else if (S_ISLNK(st.st_mode)) {
		h.typeflag = '2';
		ssize_t n = readlink(path, target, sizeof(target) - 1);
		if (n < 0) {
			warn_(path, strerror(errno));
			return false;
		}
		target[n] = '\0';
	} else if (S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode)) {
		h.typeflag = S_ISCHR(st.st_mode) ? '3' : '4';
		octal(h.devmajor, sizeof(h.devmajor), major(st.st_rdev));
		octal(h.devminor, sizeof(h.devminor), minor(st.st_rdev));
	} else if (S_ISFIFO(st.st_mode)) {
		h.typeflag = '6';
	} else {
		warn_(path, "a socket or such; not dumped");
		return false;
	}

	FILE *in = NULL;
	if (h.typeflag == '0' && !(in = fopen(path, "rb"))) {
		warn_(path, strerror(errno));
		return false;
	}
	bool long_name = !split_name(&h, stored), long_link = strlen(target) > 100;
	if (long_name || long_link) {
		write_pax(stored, long_name ? stored : NULL, long_link ? target : NULL);
		if (long_name)
			snprintf(h.name, sizeof(h.name), "%.99s", stored);
	}
	memcpy(h.linkname, target, strlen(target) > 100 ? 100 : strlen(target));
	octal(h.mode, sizeof(h.mode), st.st_mode & 07777);
	uid_t uid = owner.set ? owner.id : st.st_uid;
	gid_t gid = group.set ? group.id : st.st_gid;
	octal(h.uid, sizeof(h.uid), uid);
	octal(h.gid, sizeof(h.gid), gid);
	octal(h.size, sizeof(h.size), size);
	octal(h.mtime, sizeof(h.mtime), st.st_mtime);
	if (!numeric_owner) {
		struct passwd *pw = getpwuid(uid);
		struct group *gr = getgrgid(gid);
		if (pw)
			snprintf(h.uname, sizeof(h.uname), "%s", pw->pw_name);
		if (gr)
			snprintf(h.gname, sizeof(h.gname), "%s", gr->gr_name);
	}
	finish_header(&h);
	write_block(&h);
	if (verbose)
		fprintf(stderr, "%s\n", stored);

	if (in) {
		/* The size in the header is what is written, whatever happens. */
		char b[BLOCK];
		uint64_t left = size;
		while (left > 0) {
			memset(b, 0, BLOCK);
			size_t want = left < BLOCK ? left : BLOCK;
			size_t got = fread(b, 1, want, in);
			if (got < want && in) {
				warn_(path, ferror(in) ? strerror(errno) : "shrank while being read");
				fclose(in);
				in = NULL;
			}
			write_block(b);
			left -= want;
			if (!in) {
				memset(b, 0, BLOCK);
				for (; left >= BLOCK; left -= BLOCK)
					write_block(b);
				if (left) {
					write_block(b);
					left = 0;
				}
			}
		}
		if (in)
			fclose(in);
	}
	return S_ISDIR(st.st_mode);
}

static void add(const char *path)
{
	if (add_one(path))
		add_dir(path);
}

/* ------------------------------------------------------------ reading */

struct entry {
	char name[PATH_MAX], link[PATH_MAX];
	char type;
	mode_t mode;
	uid_t uid;
	gid_t gid;
	uint64_t size;
	time_t mtime;
	dev_t rdev;
	char uname[33], gname[33];
};

/* Read data of size bytes into buf (at most room - 1), NUL-terminated. */
static bool read_data(char *buf, size_t room, uint64_t size)
{
	char b[BLOCK];
	uint64_t at = 0;
	while (at < size) {
		if (!read_block(b))
			return false;
		for (int i = 0; i < BLOCK && at < size; i++, at++)
			if (at < room - 1)
				buf[at] = b[i];
	}
	buf[at < room - 1 ? at : room - 1] = '\0';
	return true;
}

static void skip_data(uint64_t size)
{
	char b[BLOCK];
	for (uint64_t n = (size + BLOCK - 1) / BLOCK; n > 0; n--)
		if (!read_block(b))
			return;
}

static void parse_pax(const char *data, struct entry *e, bool *got_path, bool *got_link)
{
	const char *p = data;
	while (*p) {
		char *end;
		unsigned long len = strtoul(p, &end, 10);
		if (len == 0 || *end != ' ' || strlen(p) < len)
			return;
		const char *kv = end + 1, *eq = strchr(kv, '=');
		if (eq && eq < p + len) {
			int vlen = (int)(p + len - 1 - eq - 1);
			if (!strncmp(kv, "path=", 5)) {
				snprintf(e->name, sizeof(e->name), "%.*s", vlen, eq + 1);
				*got_path = true;
			} else if (!strncmp(kv, "linkpath=", 9)) {
				snprintf(e->link, sizeof(e->link), "%.*s", vlen, eq + 1);
				*got_link = true;
			} else if (!strncmp(kv, "size=", 5)) {
				e->size = strtoull(eq + 1, NULL, 10);
			}
		}
		p += len;
	}
}

/* The next entry; false at the end. */
static bool next_entry(struct entry *e)
{
	static char data[2 * PATH_MAX];
	bool got_path = false, got_link = false, got_size = false;
	uint64_t pax_size = 0;
	for (;;) {
		struct ustar h;
		if (!read_block(&h))
			return false;
		static const char zero[BLOCK];
		if (!memcmp(&h, zero, BLOCK))
			return false;           /* (the end; a second zero block follows) */
		if (from_octal(h.chksum, sizeof(h.chksum)) != checksum(&h)) {
			warn_("archive", "a header's checksum is wrong (not a tar archive?)");
			return false;
		}
		uint64_t size = from_octal(h.size, sizeof(h.size));
		if (h.typeflag == 'x' || h.typeflag == 'L' || h.typeflag == 'K') {
			if (!read_data(data, sizeof(data), size))
				return false;
			if (h.typeflag == 'x') {
				struct entry tmp = { .size = 0 };
				bool p = false, l = false;
				parse_pax(data, &tmp, &p, &l);
				if (p) {
					memcpy(e->name, tmp.name, sizeof(e->name));
					got_path = true;
				}
				if (l) {
					memcpy(e->link, tmp.link, sizeof(e->link));
					got_link = true;
				}
				if (tmp.size) {
					pax_size = tmp.size;
					got_size = true;
				}
			} else if (h.typeflag == 'L') {
				snprintf(e->name, sizeof(e->name), "%.4095s", data);
				got_path = true;
			} else {
				snprintf(e->link, sizeof(e->link), "%.4095s", data);
				got_link = true;
			}
			continue;
		}
		if (h.typeflag == 'g') {
			skip_data(size);        /* (pax globals: nothing used) */
			continue;
		}
		if (!got_path) {
			if (h.prefix[0] && !memcmp(h.magic, "ustar", 5))
				snprintf(e->name, sizeof(e->name), "%.155s/%.100s", h.prefix, h.name);
			else
				snprintf(e->name, sizeof(e->name), "%.100s", h.name);
		}
		if (!got_link)
			snprintf(e->link, sizeof(e->link), "%.100s", h.linkname);
		e->type = h.typeflag ? h.typeflag : '0';
		e->mode = from_octal(h.mode, sizeof(h.mode)) & 07777;
		e->uid = from_octal(h.uid, sizeof(h.uid));
		e->gid = from_octal(h.gid, sizeof(h.gid));
		e->size = got_size ? pax_size : size;
		e->mtime = from_octal(h.mtime, sizeof(h.mtime));
		e->rdev = makedev(from_octal(h.devmajor, sizeof(h.devmajor)),
				  from_octal(h.devminor, sizeof(h.devminor)));
		snprintf(e->uname, sizeof(e->uname), "%.32s", h.uname);
		snprintf(e->gname, sizeof(e->gname), "%.32s", h.gname);
		/* Only regular files (and old-style contiguous ones) have data. */
		if (e->type != '0' && e->type != '7')
			e->size = e->type == '1' || e->type == '2' || e->type == '3' || e->type == '4' ||
				  e->type == '5' || e->type == '6' ? 0 : e->size;
		return true;
	}
}

/* name is pattern, or below it. */
static bool matches(const char *name, const char *pattern)
{
	size_t n = strlen(pattern);
	while (n > 1 && pattern[n - 1] == '/')
		n--;
	return !strncmp(name, pattern, n) && (name[n] == '\0' || name[n] == '/');
}

static void list_entry(const struct entry *e)
{
	if (!verbose) {
		printf("%s\n", e->name);
		return;
	}
	static const char types[] = "-hlcbdp-";
	char m[11];
	m[0] = e->type >= '0' && e->type <= '7' ? types[e->type - '0'] : '?';
	for (int i = 0; i < 9; i++)
		m[1 + i] = e->mode & (0400 >> i) ? "rwxrwxrwx"[i] : '-';
	m[10] = '\0';
	char when[32];
	struct tm *tm = localtime(&e->mtime);
	strftime(when, sizeof(when), "%Y-%m-%d %H:%M", tm);
	char owner[80];
	snprintf(owner, sizeof(owner), "%s/%s", e->uname[0] ? e->uname : "?",
		 e->gname[0] ? e->gname : "?");
	if (!e->uname[0])
		snprintf(owner, sizeof(owner), "%u/%u", (unsigned)e->uid, (unsigned)e->gid);
	printf("%s %-16s %9llu %s %s", m, owner, (unsigned long long)e->size, when, e->name);
	if (e->type == '1')
		printf(" link to %s", e->link);
	else if (e->type == '2')
		printf(" -> %s", e->link);
	putchar('\n');
}

/* ------------------------------------------------------------ extracting */

/* A name safe to make: relative, without .. ; leading slashes dropped. */
static const char *safe_name(const char *name)
{
	while (*name == '/')
		name++;
	for (const char *p = name; *p;) {
		if (p[0] == '.' && p[1] == '.' && (p[2] == '/' || p[2] == '\0'))
			return NULL;
		p = strchr(p, '/');
		if (!p)
			break;
		p++;
	}
	return *name ? name : NULL;
}

static void make_parents(const char *name)
{
	char buf[PATH_MAX];
	snprintf(buf, sizeof(buf), "%s", name);
	for (char *s = buf + 1; *s; s++) {
		if (*s != '/')
			continue;
		*s = '\0';
		mkdir(buf, 0777);
		*s = '/';
	}
}

/* What set_attrs sets on a file extracted: its mode, owner (root's) and time. */
struct attrs {
	mode_t mode;
	uid_t uid;
	gid_t gid;
	time_t mtime;
};
/*
 * Directories' are set at the end, after what goes in them (made 0700
 * until then, so that we may write in them).
 */
struct later {
	char *name;
	struct attrs a;
};
static struct later *laters;
static size_t nlaters;

static struct attrs attrs_of(const struct entry *e)
{
	return (struct attrs){ e->mode, e->uid, e->gid, e->mtime };
}

static void set_attrs(const char *name, const struct attrs *a, bool symlink)
{
	if (geteuid() == 0) {
		if (lchown(name, a->uid, a->gid) < 0 && errno != ENOSYS)
			warn_(name, strerror(errno));
	}
	if (!symlink) {
		mode_t mode = a->mode;
		if (!same_perms && geteuid() != 0) {
			mode_t mask = umask(0);
			umask(mask);
			mode &= ~mask;
		}
		chmod(name, mode);
	}
	if (!no_mtime) {
		struct timespec t[2] = { { .tv_nsec = UTIME_OMIT }, { .tv_sec = a->mtime } };
		utimensat(AT_FDCWD, name, t, symlink ? AT_SYMLINK_NOFOLLOW : 0);
	}
}

static void extract(const struct entry *e)
{
	const char *name = safe_name(e->name);
	if (!name) {
		if (strcmp(e->name, "./") && strcmp(e->name, "."))
			warn_(e->name, "an absolute name or one with .. -- skipped");
		skip_data(e->size);
		return;
	}
	struct attrs a = attrs_of(e);
	char clean[PATH_MAX];
	snprintf(clean, sizeof(clean), "%s", name);
	size_t n = strlen(clean);
	while (n > 1 && clean[n - 1] == '/')
		clean[--n] = '\0';
	if (verbose)
		fprintf(stderr, "%s\n", e->name);
	make_parents(clean);

	struct stat st;
	bool exists = lstat(clean, &st) == 0;
	if (exists && keep_old && !(e->type == '5' && S_ISDIR(st.st_mode))) {
		warn_(clean, "exists -- kept");
		skip_data(e->size);
		return;
	}
	if (exists && e->type != '5' && !S_ISDIR(st.st_mode))
		unlink(clean);

	switch (e->type) {
	case '5':
		if (mkdir(clean, 0700) < 0 && errno != EEXIST)
			warn_(clean, strerror(errno));
		laters = realloc(laters, (nlaters + 1) * sizeof(*laters));
		laters[nlaters++] = (struct later){ strdup(clean), a };
		return;
	case '2':
		if (symlink(e->link, clean) < 0)
			warn_(clean, strerror(errno));
		else
			set_attrs(clean, &a, true);
		return;
	case '1': {
		const char *target = safe_name(e->link);
		if (!target) {
			warn_(clean, "a link outside -- skipped");
		} else if (link(target, clean) < 0) {
			char why[PATH_MAX + 64];
			snprintf(why, sizeof(why), "cannot link to %s: %s", target, strerror(errno));
			warn_(clean, why);
		}
		return;
	}
	case '3':
	case '4':
	case '6': {
		mode_t type = e->type == '3' ? S_IFCHR : e->type == '4' ? S_IFBLK : S_IFIFO;
		if (mknod(clean, type | (e->mode & 0777), e->rdev) < 0)
			warn_(clean, strerror(errno));
		else
			set_attrs(clean, &a, false);
		return;
	}
	case '0':
	case '7':
		break;
	default:
		warn_(e->name, "an unknown kind of file -- written as a plain file");
	}

	FILE *out = fopen(clean, "wb");
	if (!out)
		warn_(clean, strerror(errno));
	char b[BLOCK];
	for (uint64_t left = e->size; left > 0;) {
		if (!read_block(b))
			break;
		size_t k = left < BLOCK ? left : BLOCK;
		if (out && fwrite(b, 1, k, out) != k) {
			warn_(clean, strerror(errno));
			fclose(out);
			out = NULL;
		}
		left -= k;
	}
	if (out) {
		if (fclose(out) == EOF)
			warn_(clean, strerror(errno));
		set_attrs(clean, &a, false);
	}
}

static void read_archive(void)
{
	struct entry e;
	bool *found = calloc(npatterns + 1, sizeof(bool));
	while (memset(&e, 0, sizeof(e)), next_entry(&e)) {
		/* Named on the command line (or below a name), or no names given. */
		bool want = npatterns == 0;
		for (int i = 0; i < npatterns; i++)
			if (matches(e.name, patterns[i]))
				want = found[i] = true;
		if (!want) {
			skip_data(e.size);
			continue;
		}
		if (mode_op == 't') {
			list_entry(&e);
			skip_data(e.size);
		} else {
			extract(&e);
		}
	}
	/* Read to the end, so that gzip is not cut off mid-write. */
	char b[BLOCK];
	while (fread(b, 1, BLOCK, arc) > 0)
		;
	for (size_t i = nlaters; i-- > 0;)
		set_attrs(laters[i].name, &laters[i].a, false);
	for (int i = 0; i < npatterns; i++)
		if (!found[i])
			warn_(patterns[i], "not found in the archive");
	free(found);
}

/* ------------------------------------------------------------ main */

static void usage(void)
{
	fprintf(stderr, "usage: tar -c [-vz] [-f archive] [-C dir] [--owner=user] [--group=group]\n"
			"              [--numeric-owner] file ...\n"
			"       tar -t [-vz] [-f archive] [file ...]\n"
			"       tar -x [-vzpkm] [-f archive] [-C dir] [file ...]\n");
	exit(2);
}

/*
 * Take out the long options, before getopt sees the rest (up to a --):
 * --owner=user, --group=group and --numeric-owner.  Returns the new argc.
 */
static int long_options(int argc, char **argv)
{
	int n = 1;
	bool done = false;
	for (int i = 1; i < argc; i++) {
		char *a = argv[i];
		if (done || strncmp(a, "--", 2) != 0 || !a[2]) {
			done = done || strcmp(a, "--") == 0;
			argv[n++] = a;
		} else if (strncmp(a, "--owner=", 8) == 0) {
			set_id("--owner", a + 8, false);
		} else if (strncmp(a, "--group=", 8) == 0) {
			set_id("--group", a + 8, true);
		} else if (strcmp(a, "--numeric-owner") == 0) {
			numeric_owner = true;
		} else {
			usage();
		}
	}
	argv[n] = NULL;
	return n;
}

int main(int argc, char **argv)
{
	argc = long_options(argc, argv);
	/* The old form: tar xzf archive ..., the first argument's letters as options. */
	if (argc > 1 && argv[1][0] != '-') {
		size_t n = strlen(argv[1]);
		char *dashed = malloc(n + 2);
		dashed[0] = '-';
		memcpy(dashed + 1, argv[1], n + 1);
		argv[1] = dashed;
	}
	int c;
	while ((c = getopt(argc, argv, "ctxvzf:C:pkm")) != -1) {
		switch (c) {
		case 'c': case 't': case 'x':
			if (mode_op && mode_op != c)
				usage();
			mode_op = c;
			break;
		case 'v': verbose = true; break;
		case 'z': gz = true; break;
		case 'f': archive = optarg; break;
		case 'C': chdir_to = optarg; break;
		case 'p': same_perms = true; break;
		case 'k': keep_old = true; break;
		case 'm': no_mtime = true; break;
		default: usage();
		}
	}
	if (!mode_op)
		usage();
	patterns = argv + optind;
	npatterns = argc - optind;

	if (mode_op == 'c') {
		if (npatterns == 0)
			die("no files to archive", "refusing to make an empty archive");
		open_archive(true);
		if (chdir_to && chdir(chdir_to) < 0)
			die(chdir_to, strerror(errno));
		for (int i = 0; i < npatterns; i++)
			add(patterns[i]);
		char zero[BLOCK] = { 0 };
		write_block(zero);
		write_block(zero);
		/* (Padded to 10 KiB records, as tar's are.) */
		while (blocks_written % 20)
			write_block(zero);
		close_archive();
		return status;
	}
	open_archive(false);
	if (chdir_to && chdir(chdir_to) < 0)
		die(chdir_to, strerror(errno));
	read_archive();
	close_archive();
	return status;
}
