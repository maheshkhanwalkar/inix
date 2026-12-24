/*
 * ls: list directory contents.
 *   -l  long format    -a  include dot files    -1  one per line
 * Output is in columns on a terminal, one name per line otherwise.
 * Symbolic links are listed as themselves (with their target, in the
 * long format); one named as an argument is followed, unless -l.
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

static bool opt_long, opt_all, opt_one;
static bool color;
static int status;

static int cmp(const void *a, const void *b)
{
	return strcmp(((const struct entry *)a)->name, ((const struct entry *)b)->name);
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
	if (color && S_ISDIR(e->st.st_mode))
		printf("\033[1;34m%s\033[0m", e->name);
	else if (color && S_ISLNK(e->st.st_mode))
		printf("\033[1;36m%s\033[0m", e->name);
	else if (color && S_ISREG(e->st.st_mode) && (e->st.st_mode & 0111))
		printf("\033[1;32m%s\033[0m", e->name);
	else
		fputs(e->name, stdout);
}

static void print_long(const struct entry *e)
{
	static const char *months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
					"Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
	char mode[11];
	struct tm tm;

	mode_string(e->st.st_mode, mode);
	localtime_r(&e->st.st_mtime, &tm);
	printf("%s %2u %-8s %-8s %9ld %s %2d %04d %02d:%02d ", mode, (unsigned)e->st.st_nlink,
	       user_name(e->st.st_uid), group_name(e->st.st_gid), (long)e->st.st_size,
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
		if ((int)strlen(v[i].name) > width)
			width = strlen(v[i].name);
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
				printf("%*s", width - (int)strlen(v[i].name), "");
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
		if (de->d_name[0] == '.' && !opt_all)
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
		if (opt_long || color)
			lstat(full, &v[n].st);
		n++;
	}
	closedir(d);
	print_entries(v, n);
	for (size_t i = 0; i < n; i++) {
		free(v[i].name);
		free(v[i].path);
	}
	free(v);
}

int main(int argc, char **argv)
{
	int i = 1;
	for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
		for (char *o = argv[i] + 1; *o; o++) {
			switch (*o) {
			case 'l': opt_long = true; break;
			case 'a': opt_all = true; break;
			case '1': opt_one = true; break;
			default:
				fprintf(stderr, "usage: ls [-la1] [file ...]\n");
				return 2;
			}
		}
	}
	color = isatty(1);
	if (i == argc) {
		list_dir(".");
		return status;
	}
	for (int first = i; i < argc; i++) {
		struct stat st;
		if ((opt_long ? lstat : stat)(argv[i], &st) < 0) {
			warn("%s", argv[i]);
			status = 1;
			continue;
		}
		if (S_ISDIR(st.st_mode)) {
			if (argc - first > 1)
				printf("%s%s:\n", i > first ? "\n" : "", argv[i]);
			list_dir(argv[i]);
		} else {
			struct entry e = { argv[i], argv[i], st };
			print_entries(&e, 1);
		}
	}
	return status;
}
