/*
 * crontab: show, change or remove a user's crontab (crontab(5)).
 *
 *	crontab [-u user] file
 *	crontab [-u user] -e | -l | -r
 *
 * cron keeps the crontabs, and does what we ask if we may (our own, or
 * root anyone's): Inix has no set-user-id programs to write its spool.
 * A file of "-" is the standard input; -e edits with $VISUAL, $EDITOR
 * or vi.
 */
#include <errno.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/spawn.h>

#define MAX_TAB (32 * 1024)

static int cron;
static const char *user;

static void usage(void)
{
	fprintf(stderr, "usage: crontab [-u user] file\n"
		"       crontab [-u user] -e | -l | -r\n");
	exit(2);
}

static void fail(const char *what, long r)
{
	fprintf(stderr, "crontab: %s: %s\n", what, strerror(-r));
	exit(1);
}

/* The user's crontab into buf; its length, or -errno. */
static long get(char *buf, size_t max)
{
	struct ipc_msg m = { .tag = CRON_GET, .sbuf = user, .slen = strlen(user), .rbuf = buf,
			     .rmax = max };
	long r = ipc_rpc(cron, &m);
	return r < 0 ? r : (long)m.rlen;
}

/* Install text; 0, or -errno with the first bad line in *bad. */
static long put(const char *text, size_t len, int *bad)
{
	static char msg[32 + MAX_TAB + 1];
	size_t ulen = strlen(user) + 1;
	if (len > MAX_TAB)
		return -EFBIG;
	memcpy(msg, user, ulen);
	memcpy(msg + ulen, text, len);
	struct ipc_msg m = { .tag = CRON_PUT, .sbuf = msg, .slen = ulen + len };
	long r = ipc_rpc(cron, &m);
	*bad = r == -EINVAL ? (int)m.w[1] : 0;
	return r;
}

/* A whole file (or the standard input), up to MAX_TAB + 1 bytes. */
static size_t slurp(FILE *f, char *buf)
{
	size_t len = fread(buf, 1, MAX_TAB + 1, f);
	if (ferror(f))
		fail("reading", -errno);
	return len;
}

static int install(const char *text, size_t len, const char *name)
{
	int bad;
	long r = put(text, len, &bad);
	if (r == -EINVAL && bad) {
		fprintf(stderr, "crontab: %s, line %d: not a job or a setting\n", name, bad);
		return 1;
	}
	if (r < 0)
		fail(name, r);
	return 0;
}

static int edit(void)
{
	static char buf[MAX_TAB + 1];
	char tmp[] = "/tmp/crontab.XXXXXX";
	long n = get(buf, sizeof(buf) - 1);
	if (n == -ENOENT)
		n = 0;
	else if (n < 0)
		fail(user, n);
	int fd = mkstemp(tmp);
	if (fd < 0 || write(fd, buf, n) != n)
		fail(tmp, -errno);
	close(fd);

	const char *editor = getenv("VISUAL");
	if (!editor || !*editor)
		editor = getenv("EDITOR");
	if (!editor || !*editor)
		editor = "vi";
	char *argv[] = { (char *)editor, tmp, NULL };
	int proc = spawnvp(editor, argv, NULL);
	if (proc < 0)
		fail(editor, proc);
	int status = proc_wait(proc);
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		fprintf(stderr, "crontab: %s failed: %s left as it was\n", editor, tmp);
		return 1;
	}
	FILE *f = fopen(tmp, "r");
	if (!f)
		fail(tmp, -errno);
	size_t len = slurp(f, buf);
	fclose(f);
	int r = install(buf, len, tmp);
	if (r == 0)
		unlink(tmp);
	else
		fprintf(stderr, "crontab: your changes are in %s\n", tmp);
	return r;
}

int main(int argc, char **argv)
{
	static char buf[MAX_TAB + 1];
	int c, op = 0;

	while ((c = getopt(argc, argv, "elru:")) != -1) {
		switch (c) {
		case 'e':
		case 'l':
		case 'r':
			if (op)
				usage();
			op = c;
			break;
		case 'u':
			user = optarg;
			break;
		default:
			usage();
		}
	}
	argv += optind;
	argc -= optind;
	if (op ? argc != 0 : argc != 1)
		usage();
	if (!user) {
		struct passwd *pw = getpwuid(getuid());
		if (!pw) {
			fprintf(stderr, "crontab: who are you?\n");
			return 1;
		}
		user = strdup(pw->pw_name);
	}
	if ((cron = ns_lookup("cron", false)) < 0)
		fail("cron", cron);

	switch (op) {
	case 'l': {
		long n = get(buf, sizeof(buf));
		if (n == -ENOENT) {
			fprintf(stderr, "crontab: no crontab for %s\n", user);
			return 1;
		}
		if (n < 0)
			fail(user, n);
		fwrite(buf, 1, n, stdout);
		return 0;
	}
	case 'r': {
		struct ipc_msg m = { .tag = CRON_REMOVE, .sbuf = user, .slen = strlen(user) };
		long r = ipc_rpc(cron, &m);
		if (r == -ENOENT) {
			fprintf(stderr, "crontab: no crontab for %s\n", user);
			return 1;
		}
		if (r < 0)
			fail(user, r);
		return 0;
	}
	case 'e':
		return edit();
	}

	FILE *f = strcmp(argv[0], "-") == 0 ? stdin : fopen(argv[0], "r");
	if (!f)
		fail(argv[0], -errno);
	size_t len = slurp(f, buf);
	if (len > MAX_TAB)
		fail(argv[0], -EFBIG);
	return install(buf, len, strcmp(argv[0], "-") == 0 ? "(standard input)" : argv[0]);
}
