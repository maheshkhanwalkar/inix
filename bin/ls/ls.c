/*
 * ls: list directory contents.
 *
 *   ls [-1AadFhilRrSt] [file ...]
 *
 *   -l  long format       -a  dot files too      -A  but . and ..
 *   -1  one per line      -d  directories as themselves
 *   -R  directories below -t  newest first       -S  largest first
 *   -r  reversed          -h  sizes in K, M, G   -F  / * @ | after names
 *   -i  inode numbers
 *
 * Output is in columns on a terminal, one name per line otherwise.
 * Symbolic links are listed as themselves (with their target, in the
 * long format); one named as an argument is followed, unless -l.
 * Files named as arguments come first, then each directory.
 */
#include <dirent.h>
#include <err.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

struct entry {
	char *name;
	char *path;                 /* to read a link's target */
	struct stat st;
};

static bool opt_long, opt_all, opt_almost, opt_one, opt_dir, opt_recursive;
static bool opt_time, opt_size, opt_reverse, opt_human, opt_classify, opt_inode;
static bool color;
static int status;

static int cmp(const void *a, const void *b)
{
	const struct entry *x = a, *y = b;
	int r = 0;
	if (opt_time) {
		if (x->st.st_mtim.tv_sec != y->st.st_mtim.tv_sec)
			r = x->st.st_mtim.tv_sec > y->st.st_mtim.tv_sec ? -1 : 1;
		else if (x->st.st_mtim.tv_nsec != y->st.st_mtim.tv_nsec)
			r = x->st.st_mtim.tv_nsec > y->st.st_mtim.tv_nsec ? -1 : 1;
	} else if (opt_size && x->st.st_size != y->st.st_size) {
		r = x->st.st_size > y->st.st_size ? -1 : 1;
	}
	if (r == 0)
		r = strcmp(x->name, y->name);
	return opt_reverse ? -r : r;
}

/* What -F puts after a name ('\0': nothing). */
static char classify(mode_t m)
{
	if (!opt_classify)
		return '\0';
	return S_ISDIR(m) ? '/' : S_ISLNK(m) ? '@' : S_ISFIFO(m) ? '|' : S_ISSOCK(m) ? '=' :
	       S_ISREG(m) && (m & 0111) ? '*' : '\0';
}

/* How wide a name shows, with -i's number and -F's mark. */
static int shown_width(const struct entry *e)
{
	int w = strlen(e->name) + (classify(e->st.st_mode) != '\0');
	if (opt_inode)
		w += snprintf(NULL, 0, "%lu ", (unsigned long)e->st.st_ino);
	return w;
}

static void mode_string(mode_t m, char *s)
{
	s[0] = S_ISDIR(m) ? 'd' : S_ISCHR(m) ? 'c' : S_ISBLK(m) ? 'b' : S_ISLNK(m) ? 'l' : '-';
	const char *rwx = "rwxrwxrwx";
	for (int i = 0; i < 9; i++)
		s[i + 1] = m & (0400 >> i) ? rwx[i] : '-';
	if (m & S_ISUID)
		s[3] = s[3] == 'x' ? 's' : 'S';
	if (m & S_ISGID)
		s[6] = s[6] == 'x' ? 's' : 'S';
	if (m & S_ISVTX)
		s[9] = s[9] == 'x' ? 't' : 'T';
	s[10] = '\0';
}

/*
 * The name of a user or group, or its number.  The last one is kept:
 * the entries of a directory mostly share their owner.
 */
static const char *user_name(uid_t uid)
{
	static uid_t last = -1;
	static char name[32];
	if (uid != last) {
		struct passwd *pw = getpwuid(uid);
		if (pw)
			strlcpy(name, pw->pw_name, sizeof(name));
		else
			snprintf(name, sizeof(name), "%u", uid);
		last = uid;
	}
	return name;
}

static const char *group_name(gid_t gid)
{
	static gid_t last = -1;
	static char name[32];
	if (gid != last) {
		struct group *gr = getgrgid(gid);
		if (gr)
			strlcpy(name, gr->gr_name, sizeof(name));
		else
			snprintf(name, sizeof(name), "%u", gid);
		last = gid;
	}
	return name;
}

static void print_name(const struct entry *e)
{
	if (opt_inode && !opt_long)
		printf("%lu ", (unsigned long)e->st.st_ino);
	if (color && S_ISDIR(e->st.st_mode))
		printf("\033[1;34m%s\033[0m", e->name);
	else if (color && S_ISLNK(e->st.st_mode))
		printf("\033[1;36m%s\033[0m", e->name);
	else if (color && S_ISREG(e->st.st_mode) && (e->st.st_mode & 0111))
		printf("\033[1;32m%s\033[0m", e->name);
	else
		fputs(e->name, stdout);
	char mark = classify(e->st.st_mode);
	if (mark)
		putchar(mark);
}

/* A size: bytes, or with -h K M G T with a decimal under 10. */
static void size_string(off_t size, char *buf, size_t len)
{
	static const char units[] = "KMGTP";
	if (!opt_human || size < 1024) {
		snprintf(buf, len, "%ld", (long)size);
		return;
	}
	double v = size;
	int u = -1;
	while (v >= 1024 && u < 4) {
		v /= 1024;
		u++;
	}
	if (v < 10)
		snprintf(buf, len, "%.1f%c", v, units[u]);
	else
		snprintf(buf, len, "%.0f%c", v, units[u]);
}

static void print_long(const struct entry *e)
{
	static const char *months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
					"Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
	char mode[11];
	struct tm tm;

	char size[32];

	mode_string(e->st.st_mode, mode);
	size_string(e->st.st_size, size, sizeof(size));
	localtime_r(&e->st.st_mtime, &tm);
	if (opt_inode)
		printf("%8lu ", (unsigned long)e->st.st_ino);
	printf("%s %2u %-8s %-8s %9s %s %2d %04d %02d:%02d ", mode, (unsigned)e->st.st_nlink,
	       user_name(e->st.st_uid), group_name(e->st.st_gid), size,
	       months[tm.tm_mon], tm.tm_mday, tm.tm_year + 1900, tm.tm_hour, tm.tm_min);
	print_name(e);
	char target[PATH_MAX];
	ssize_t n;
	if (S_ISLNK(e->st.st_mode) && (n = readlink(e->path, target, sizeof(target) - 1)) >= 0)
		printf(" -> %.*s", (int)n, target);
	putchar('\n');
}

static void print_entries(struct entry *v, size_t n)
{
	qsort(v, n, sizeof(*v), cmp);
	if (opt_long) {
		for (size_t i = 0; i < n; i++)
			print_long(&v[i]);
		return;
	}
	struct winsize ws;
	int width = 0, cols = 0;
	if (!opt_one && isatty(1) && ioctl(1, TIOCGWINSZ, &ws) == 0)
		cols = ws.ws_col;
	for (size_t i = 0; i < n; i++)
		if (shown_width(&v[i]) > width)
			width = shown_width(&v[i]);
	width += 2;
	int ncol = cols / width > 0 ? cols / width : 1;
	size_t nrow = (n + ncol - 1) / ncol;
	for (size_t r = 0; r < nrow; r++) {
		for (int c = 0; c < ncol; c++) {
			size_t i = c * nrow + r;
			if (i >= n)
				break;
			print_name(&v[i]);
			if (c + 1 < ncol && i + nrow < n)
				printf("%*s", width - shown_width(&v[i]), "");
		}
		putchar('\n');
	}
}

static void list_dir(const char *path)
{
	DIR *d = opendir(path);
	if (!d) {
		warn("%s", path);
		status = 1;
		return;
	}
	struct entry *v = NULL;
	size_t n = 0, cap = 0;
	struct dirent *de;
	while ((de = readdir(d))) {
		if (de->d_name[0] == '.' && !opt_all &&
		    !(opt_almost && strcmp(de->d_name, ".") && strcmp(de->d_name, "..")))
			continue;
		if (n == cap) {
			cap = cap ? cap * 2 : 64;
			v = realloc(v, cap * sizeof(*v));
		}
		char full[PATH_MAX];
		snprintf(full, sizeof(full), "%s/%s", path, de->d_name);
		v[n].name = strdup(de->d_name);
		v[n].path = strdup(full);
		memset(&v[n].st, 0, sizeof(v[n].st));
		v[n].st.st_mode = de->d_type == DT_DIR ? S_IFDIR : de->d_type == DT_LNK ? S_IFLNK : S_IFREG;
		if (opt_long || color || opt_time || opt_size || opt_classify || opt_inode)
			lstat(full, &v[n].st);
		n++;
	}
	closedir(d);
	print_entries(v, n);
	if (opt_recursive) {
		/* (In the order shown; not . and .., nor links to directories.) */
		for (size_t i = 0; i < n; i++) {
			if (!S_ISDIR(v[i].st.st_mode) || !strcmp(v[i].name, ".") || !strcmp(v[i].name, ".."))
				continue;
			printf("\n%s:\n", v[i].path);
			list_dir(v[i].path);
		}
	}
	for (size_t i = 0; i < n; i++) {
		free(v[i].name);
		free(v[i].path);
	}
	free(v);
}

int main(int argc, char **argv)
{
	int c;

	while ((c = getopt(argc, argv, "1AadFhilRrSt")) != -1) {
		switch (c) {
		case '1': opt_one = true; break;
		case 'A': opt_almost = true; break;
		case 'a': opt_all = true; break;
		case 'd': opt_dir = true; break;
		case 'F': opt_classify = true; break;
		case 'h': opt_human = true; break;
		case 'i': opt_inode = true; break;
		case 'l': opt_long = true; break;
		case 'R': opt_recursive = true; break;
		case 'r': opt_reverse = true; break;
		case 'S': opt_size = true; break;
		case 't': opt_time = true; break;
		default:
			fprintf(stderr, "usage: ls [-1AadFhilRrSt] [file ...]\n");
			return 2;
		}
	}
	color = isatty(1);
	static char *dot[] = { ".", NULL };
	char **names = optind < argc ? argv + optind : dot;
	int nnames = optind < argc ? argc - optind : 1;

	/* The files named (and with -d, directories) first, sorted together. */
	struct entry *files = calloc(nnames, sizeof(*files)), *dirs = calloc(nnames, sizeof(*dirs));
	size_t nfiles = 0, ndirs = 0;
	for (int i = 0; i < nnames; i++) {
		struct stat st;
		if ((opt_long || opt_dir ? lstat : stat)(names[i], &st) < 0) {
			warn("%s", names[i]);
			status = 1;
			continue;
		}
		struct entry e = { names[i], names[i], st };
		if (S_ISDIR(st.st_mode) && !opt_dir)
			dirs[ndirs++] = e;
		else
			files[nfiles++] = e;
	}
	if (nfiles)
		print_entries(files, nfiles);
	qsort(dirs, ndirs, sizeof(*dirs), cmp);
	for (size_t i = 0; i < ndirs; i++) {
		if (nnames > 1 || opt_recursive)
			printf("%s%s:\n", nfiles || i ? "\n" : "", dirs[i].name);
		list_dir(dirs[i].name);
	}
	free(files);
	free(dirs);
	return status;
}
