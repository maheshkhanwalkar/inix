/*
 * procfs: the processes, as files, mounted at /proc.
 *
 *   /proc/N/status   what the process is, a "key value" line each:
 *                    name, pid, ppid, pgid, uid, gid, threads, memory
 *                    (bytes), state (running, stopped, exiting, zombie),
 *                    domain (its process domain), cputime (ms),
 *                    priority (0 the most urgent, 16 the usual)
 *   /proc/N/ns       its namespace's mount table, as mount(8) lists it
 *                    (the one it said is its own: SYS_proc_setns)
 *   /proc/N/ctl      write a command: kill, stop, cont, term, int, hup,
 *                    or "signal N"
 *
 * Each file belongs to the process's user.  status is anyone's to read
 * (as ps always was), ns only the user's (and root's), and ctl only the
 * user's to write, which is who may signal the process anyway.  We are
 * root, so libfs's check at open is the check: a write to ctl also
 * makes sure the process still has the user it had when opened, in case
 * its pid has gone to someone else's since.
 *
 * Each process sees the processes of its own process domain and the
 * domains nested in it (<sys/proc.h>), as the kernel would show them to
 * it: a node remembers the domain of whoever looked it up.
 *
 * Nothing is kept: every lookup asks the kernel (proc_info), every read
 * makes the text anew, and a process that is gone is ESRCH.
 */
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inix/fs.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/sys/ucred.h>

enum kind { K_ROOT, K_DIR, K_STATUS, K_NS, K_CTL };

static const struct {
	const char *name;
	enum kind kind;
	mode_t mode;
} files[] = {
	{ "status", K_STATUS, S_IFREG | 0444 },
	{ "ns", K_NS, S_IFREG | 0400 },
	{ "ctl", K_CTL, S_IFREG | 0200 },
};
#define NFILES (sizeof(files) / sizeof(files[0]))

struct fs_node {
	enum kind kind;
	int pid;
	uid_t uid;                      /* the process's, when looked up */
	gid_t gid;
	uint32_t domain;                /* whose view: the looker's domain */
};

/* Process pid's information, as domain sees it; false if there is no such process. */
static bool info(uint32_t domain, int pid, struct proc_info *pi)
{
	return pid > 0 && sys_proc_info_in(domain, pid - 1, pi) == pid;
}

/* A pid: digits only, no leading zero. */
static int parse_pid(const char *s, size_t len)
{
	long pid = 0;
	if (len == 0 || len > 9 || s[0] == '0')
		return -1;
	for (size_t i = 0; i < len; i++) {
		if (s[i] < '0' || s[i] > '9')
			return -1;
		pid = pid * 10 + (s[i] - '0');
	}
	return pid;
}

static int p_lookup(const char *path, struct fs_node **node)
{
	struct proc_info pi = { 0 };
	enum kind kind = K_ROOT;
	const struct cred *cr = fs_caller();
	uint32_t domain = cr ? cr->domain : 0;
	int pid = 0;

	size_t len = strcspn(path, "/");
	if (*path) {
		kind = K_DIR;
		pid = parse_pid(path, len);
		if (pid < 0 || !info(domain, pid, &pi))
			return -ENOENT;
	}
	if (path[len]) {
		const char *name = path + len + 1;
		size_t i;
		for (i = 0; i < NFILES && strcmp(name, files[i].name) != 0; i++)
			;
		if (i == NFILES)
			return -ENOENT;
		kind = files[i].kind;
	}
	struct fs_node *n = malloc(sizeof(*n));
	if (!n)
		return -ENOMEM;
	*n = (struct fs_node){ kind, pid, pi.uid, pi.gid, domain };
	*node = n;
	return 0;
}

static void p_put(struct fs_node *n)
{
	free(n);
}

static int p_stat(struct fs_node *n, struct stat *st)
{
	mode_t mode = S_IFDIR | 0555;
	if (n->kind != K_ROOT && n->kind != K_DIR)
		for (size_t i = 0; i < NFILES; i++)
			if (files[i].kind == n->kind)
				mode = files[i].mode;
	*st = (struct stat){
		.st_ino = n->kind == K_ROOT ? 1 : (ino_t)n->pid * 8 + n->kind,
		.st_mode = mode, .st_nlink = S_ISDIR(mode) ? 2 : 1,
		.st_uid = n->uid, .st_gid = n->gid, .st_blksize = 4096,
	};
	return 0;
}

/* A growing string, for the text of a file. */
struct text {
	char *s;
	size_t len, cap;
};

static bool add(struct text *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static bool add(struct text *t, const char *fmt, ...)
{
	va_list ap;
	for (;;) {
		size_t room = t->cap - t->len;
		va_start(ap, fmt);
		int n = vsnprintf(t->s ? t->s + t->len : NULL, room, fmt, ap);
		va_end(ap);
		if (n < 0)
			return false;
		if ((size_t)n < room) {
			t->len += n;
			return true;
		}
		size_t cap = t->cap ? t->cap * 2 : 512;
		while (cap - t->len <= (size_t)n)
			cap *= 2;
		char *s = realloc(t->s, cap);
		if (!s)
			return false;
		t->s = s;
		t->cap = cap;
	}
}

static const char *state(const struct proc_info *pi)
{
	return pi->flags & PI_ZOMBIE ? "zombie" : pi->flags & PI_EXITING ? "exiting" :
	       pi->flags & PI_STOPPED ? "stopped" : "running";
}

/* The file's text, made now: 0, or -errno. */
static int make_text(const struct fs_node *n, struct text *t)
{
	struct proc_info pi;
	char path[PATH_MAX], what[128];

	if (!info(n->domain, n->pid, &pi))
		return -ESRCH;
	if (n->kind == K_STATUS) {
		bool ok = add(t, "name %s\npid %d\nppid %d\npgid %d\nuid %u\ngid %u\n"
				 "threads %u\nmemory %llu\nresident %llu\nstate %s\ndomain %u\n"
				 "cputime %llu\npriority %u\n",
			      pi.name, pi.pid, pi.ppid, pi.pgid, pi.uid, pi.gid, pi.nthreads,
			      (unsigned long long)pi.mem, (unsigned long long)pi.resident,
			      state(&pi), pi.domain, (unsigned long long)(pi.cpu_ns / 1000000),
			      pi.prio);
		return ok ? 0 : -ENOMEM;
	}
	for (int i = 0;; i++) {
		if (vfs_getmount_of(n->pid, i, path, sizeof(path), what, sizeof(what)) < 0)
			return errno == ENOENT && i > 0 ? 0 : -errno;
		if (!add(t, "%-20s %s\n", path, what))
			return -ENOMEM;
	}
}

static ssize_t p_read(struct fs_node *n, off_t off, void *buf, size_t len)
{
	struct text t = { 0 };

	if (n->kind == K_ROOT || n->kind == K_DIR)
		return -EISDIR;
	if (n->kind == K_CTL)
		return -EBADF;
	int r = make_text(n, &t);
	if (r < 0) {
		free(t.s);
		return r;
	}
	if (off < 0 || (size_t)off >= t.len)
		len = 0;
	else if (len > t.len - off)
		len = t.len - off;
	if (len)
		memcpy(buf, t.s + off, len);
	free(t.s);
	return len;
}

/* A ctl command's signal, or 0. */
static int command(const char *cmd)
{
	static const struct {
		const char *name;
		int sig;
	} cmds[] = {
		{ "kill", SIGKILL }, { "stop", SIGSTOP }, { "cont", SIGCONT },
		{ "term", SIGTERM }, { "int", SIGINT }, { "hup", SIGHUP },
	};
	for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++)
		if (strcmp(cmd, cmds[i].name) == 0)
			return cmds[i].sig;
	if (strncmp(cmd, "signal ", 7) == 0) {
		char *end;
		long sig = strtol(cmd + 7, &end, 10);
		if (*end == '\0' && end != cmd + 7 && sig > 0 && sig < NSIG)
			return sig;
	}
	return 0;
}

static ssize_t p_write(struct fs_node *n, off_t off, const void *buf, size_t len)
{
	struct proc_info pi;
	char cmd[32];
	size_t given = len;

	(void)off;
	if (n->kind != K_CTL)
		return n->kind == K_ROOT || n->kind == K_DIR ? -EISDIR : -EBADF;
	if (len >= sizeof(cmd))
		return -EINVAL;
	memcpy(cmd, buf, len);
	while (len > 0 && (cmd[len - 1] == '\n' || cmd[len - 1] == ' '))
		len--;
	cmd[len] = '\0';
	int sig = command(cmd);
	if (!sig)
		return -EINVAL;
	/* (Not a pid that has since gone to someone else.) */
	if (!info(n->domain, n->pid, &pi) || pi.uid != n->uid || (pi.flags & PI_ZOMBIE))
		return -ESRCH;
	if (kill(n->pid, sig) < 0)
		return -errno;
	return given;
}

/* Opening ctl for writing truncates (echo kill > ctl): nothing to cut. */
static int p_truncate(struct fs_node *n, off_t len)
{
	(void)len;
	return n->kind == K_CTL ? 0 : -EPERM;
}

/*
 * The root lists the processes, its cookie the last pid listed (so that
 * processes coming and going do not upset a listing under way); a
 * process's directory, its files by index.
 */
static int p_readdir(struct fs_node *n, uint64_t *cookie, struct fs_dirbuf *b)
{
	struct proc_info pi;
	char name[16];

	if (n->kind == K_DIR) {
		for (; *cookie < NFILES; (*cookie)++) {
			const char *f = files[*cookie].name;
			if (!fs_dirbuf_add(b, (ino_t)n->pid * 8 + files[*cookie].kind, DT_REG,
					   f, strlen(f)))
				break;
		}
		return 0;
	}
	if (n->kind != K_ROOT)
		return -ENOTDIR;
	long pid;
	while ((pid = sys_proc_info_in(n->domain, *cookie, &pi)) > 0) {
		int len = snprintf(name, sizeof(name), "%ld", pid);
		if (!fs_dirbuf_add(b, (ino_t)pid * 8 + K_DIR, DT_DIR, name, len))
			break;
		*cookie = pid;
	}
	return 0;
}

static int p_sync(void)
{
	return 0;                       /* (nothing is kept) */
}

static const struct fs_ops procfs_ops = {
	.lookup = p_lookup,
	.put = p_put,
	.stat = p_stat,
	.read = p_read,
	.write = p_write,
	.truncate = p_truncate,
	.readdir = p_readdir,
	.sync = p_sync,
};

int main(void)
{
	fs_serve(&procfs_ops);
}
