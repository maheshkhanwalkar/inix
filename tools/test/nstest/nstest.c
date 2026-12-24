/*
 * nstest: per-process namespaces (share/doc/namespaces.md), for make
 * test (as root, in the system's namespace: under sudo, since a login
 * session has one of its own).  One line per check, "ok" or "FAIL", then "nstest: N
 * failed".  The checks run children in namespaces made for them; a
 * child says what it found by its exit status (0: as expected):
 *
 *   nstest see PATH            PATH is there
 *   nstest absent PATH         PATH is not (ENOENT)
 *   nstest bind PATH DIR       binding DIR at PATH works, and shows DIR's marker
 *   nstest nobind PATH DIR     binding is refused (EPERM)
 *   nstest lookup NAME         the name service has NAME
 *   nstest nolookup NAME       it has not (ENOENT)
 *   nstest noregister NAME     registering NAME is refused (EPERM)
 *   nstest become USER PATH    after becoming USER (as root, with no
 *                              password), PATH is not there, and the
 *                              namespace is a new one, ours to change
 *   nstest list PATH N         directory PATH lists N names (not "." or "..")
 *   nstest deep                binding at /x/y in a namespace with no root
 *                              makes /x, listing y
 *   nstest union               a union of two directories of many files
 *                              lists each name once, read a little at a
 *                              time, and its directory, opened and
 *                              closed again and again, is freed
 *   nstest hold                as many namespaces as we may make: their number
 *   nstest hang                a server of ours that never answers, mounted in
 *                              a namespace of ours: how many requests wait on
 *                              it before more fail with EAGAIN
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <inix/auth.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/thread.h>

#define USER 1000

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	failures += !ok;
}

static void ms_sleep(int ms)
{
	sys_sleep(ms * 1000000ull);
}

/* ------------------------------------------------------------- children */

static bool there(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0;
}

static int bind_child(const char *path, const char *dir)
{
	char marker[256];
	snprintf(marker, sizeof(marker), "%s/marker", path);
	return vfs_bind(path, dir) == 0 && there(marker) ? 0 : 1;
}

static int become_child(const char *user, const char *path)
{
	if (auth_become(user, NULL) < 0)
		return 1;
	if (there(path))
		return 2;               /* (the namespace it had followed it) */
	return vfs_bind("/tmp/ns.a", "/tmp/ns.b") == 0 && there("/tmp/ns.a/marker") ? 0 : 3;
}

static int list_child(const char *path, int want)
{
	DIR *d = opendir(path);
	struct dirent *e;
	int n = 0;
	while (d && (e = readdir(d)))
		n += e->d_name[0] != '.';
	if (d)
		closedir(d);
	return d && n == want ? 0 : 1;
}

static int deep_child(void)
{
	struct stat st;
	if (vfs_bind("/x/y", "/tmp/ns.b") < 0)
		return 1;
	return stat("/x", &st) == 0 && S_ISDIR(st.st_mode) && list_child("/x", 1) == 0 &&
	       there("/x/y/marker") ? 0 : 2;
}

/* (Run in a namespace of its own.) */
static int union_child(void)
{
	char path[64];
	int names = 0;

	/* 100 names in each, 50 in both: 150 in the union. */
	mkdir("/tmp/ns.u1", 0755);
	mkdir("/tmp/ns.u2", 0755);
	for (int i = 0; i < 100; i++) {
		snprintf(path, sizeof(path), "/tmp/ns.u1/file-with-a-longish-name-%03d", i);
		close(open(path, O_WRONLY | O_CREAT, 0644));
		snprintf(path, sizeof(path), "/tmp/ns.u2/file-with-a-longish-name-%03d", i + 50);
		close(open(path, O_WRONLY | O_CREAT, 0644));
	}
	if (vfs_union("/tmp/ns.u1", "/tmp/ns.u2", VFS_BIND_AFTER) < 0)
		return 1;
	DIR *d = opendir("/tmp/ns.u1");
	struct dirent *e;
	while (d && (e = readdir(d)))
		names += e->d_name[0] != '.';
	if (d)
		closedir(d);
	int opened = 0;
	for (int i = 0; i < 600 && (d = opendir("/tmp/ns.u1")); i++, opened++)
		closedir(d);
	return names == 150 && opened == 600 ? 0 : names == 150 ? 3 : 2;
}

static int hold_child(void)
{
	int n = 0;
	while (n < 200 && ns_fork() > 0)
		n++;
	return n;
}

/* A server that keeps every request unanswered. */
static int hang_ep;
static volatile int waiting, again;

static void hang_fs(void *arg)
{
	static char buf[IPC_MAX_BULK];
	(void)arg;
	for (;;) {
		struct ipc_msg m = { .rbuf = buf, .rmax = sizeof(buf) };
		if (ipc_recv(hang_ep, &m) == 0)
			__atomic_add_fetch(&waiting, 1, __ATOMIC_SEQ_CST);
	}
}

static void hang_client(void *arg)
{
	(void)arg;
	if (!there("/hang/x") && errno == EAGAIN)
		__atomic_add_fetch(&again, 1, __ATOMIC_SEQ_CST);
}

static int hang_child(void)
{
	hang_ep = sys_endpoint_create();
	if (ns_set(ns_fork()) < 0 || vfs_mount("/hang", sys_handle_dup(hang_ep, BADGE_SERVICE),
					       "nstest") < 0)
		return 255;
	thread_create(hang_fs, NULL, 0);
	for (int i = 0; i < 12; i++)
		thread_create(hang_client, NULL, 0);
	ms_sleep(500);
	return waiting * 16 + again;            /* (we exit: our server goes too) */
}

/* -------------------------------------------------------------- checks */

/* Run a child of ours in namespace ns (0: ours), as uid (0: root); its status. */
static int run(int ns, uid_t uid, const char *a1, const char *a2, const char *a3)
{
	struct cred user = { .uid = uid, .gid = uid };
	struct spawn_opts opts = { .ns = ns, .cred = uid ? &user : NULL, .cwd = "/" };
	int proc = spawnv("/tests/nstest", (char *[]){ "nstest", (char *)a1, (char *)a2,
						       (char *)a3, NULL }, &opts);
	if (proc < 0)
		return -1;
	long status = sys_wait(proc, 0);
	sys_handle_close(proc);
	return status < 0 || (status & 0x7f) ? -1 : (int)(status >> 8 & 0xff);
}

static void setup(void)
{
	mkdir("/tmp/ns.a", 0755);
	mkdir("/tmp/ns.b", 0755);
	mkdir("/tmp/ns.c", 0755);
	close(open("/tmp/ns.b/marker", O_CREAT | O_WRONLY, 0644));
}

static void layered(void)
{
	int ns = ns_fork();
	check("ns_fork: a namespace", ns > 0);
	check("a bind in it works", run(ns, 0, "bind", "/tmp/ns.a", "/tmp/ns.b") == 0);
	check("and is seen by others in it", run(ns, 0, "see", "/tmp/ns.a/marker", NULL) == 0);
	check("but not in the namespace it came from", !there("/tmp/ns.a/marker"));

	/* Later changes to its parent show through, unless its own shadow them. */
	check("the parent binds later", vfs_bind("/tmp/ns.c", "/tmp/ns.b") == 0);
	check("and the layered namespace sees it",
	      run(ns, 0, "see", "/tmp/ns.c/marker", NULL) == 0);
	check("the parent binds where the child has", vfs_bind("/tmp/ns.a", "/tmp/ns.c") == 0);
	check("and the child's own bind wins", run(ns, 0, "see", "/tmp/ns.a/marker", NULL) == 0);
	vfs_unmount("/tmp/ns.a");
	vfs_unmount("/tmp/ns.c");
	sys_handle_close(ns);
}

static void only_some(void)
{
	int ns = ns_new((const char *[]){ "/tests", "/tmp", NULL });
	check("ns_new: a namespace with only some paths", ns > 0);
	check("what it kept is there", run(ns, 0, "see", "/tmp/ns.b/marker", NULL) == 0);
	check("and nothing else", run(ns, 0, "absent", "/etc/passwd", NULL) == 0);
	check("its / is made up, listing what it kept", run(ns, 0, "list", "/", "2") == 0);
	check("as are directories above a later mount", run(ns, 0, "deep", NULL, NULL) == 0);
	sys_handle_close(ns);
	check("ns_new: a path that is not there fails",
	      ns_new((const char *[]){ "/nonesuch", NULL }) < 0 && errno == ENOENT);
}

static void users(void)
{
	int ns = ns_fork();
	check("a user may bind in a namespace of their own",
	      run(ns, USER, "bind", "/tmp/ns.a", "/tmp/ns.b") == 0);
	sys_handle_close(ns);
	check("but not in the system's", run(0, USER, "nobind", "/tmp/ns.a", "/tmp/ns.b") == 0);
	check("a user may make 64 namespaces, no more", run(0, USER, "hold", NULL, NULL) == 64);
	int r = run(0, USER, "hang", NULL, NULL);
	check("a user's server that hangs: 8 requests wait on it, the rest fail (EAGAIN)",
	      r == 8 * 16 + 4);
}

/* Does directory dir have an entry name? */
static bool listed(const char *dir, const char *name)
{
	DIR *d = opendir(dir);
	bool found = false;
	for (struct dirent *e; d && !found && (e = readdir(d));)
		found = strcmp(e->d_name, name) == 0;
	if (d)
		closedir(d);
	return found;
}

static void srv(void)
{
	struct stat st;
	check("/srv is a directory", stat("/srv", &st) == 0 && S_ISDIR(st.st_mode));
	check("a service is a file in it",
	      stat("/srv/auth", &st) == 0 && S_ISSOCK(st.st_mode));
	check("and listed", listed("/srv", "auth") && listed("/srv", "pipe"));
	int ns = ns_new((const char *[]){ "/tests", "/srv/pipe", NULL });
	check("a namespace with one service has it", run(ns, 0, "lookup", "pipe", NULL) == 0);
	check("and no other", run(ns, 0, "nolookup", "auth", NULL) == 0);
	sys_handle_close(ns);
	check("a user may not register a name",
	      run(0, USER, "noregister", "nstest", NULL) == 0);
	check("names must be canonical",
	      ns_lookup("../tests", false) == -EINVAL && ns_lookup("", false) == -EINVAL);
}

/* /dev's devices. */
static void devices(void)
{
	char buf[64];
	int fd = open("/dev/zero", O_RDONLY);
	memset(buf, 1, sizeof(buf));
	bool zeros = fd >= 0 && read(fd, buf, sizeof(buf)) == sizeof(buf);
	for (size_t i = 0; i < sizeof(buf); i++)
		zeros &= buf[i] == 0;
	check("/dev/zero reads zeros", zeros);
	close(fd);
	fd = open("/dev/null", O_RDWR);
	check("/dev/null takes writes and reads nothing",
	      fd >= 0 && write(fd, "x", 1) == 1 && read(fd, buf, 1) == 0);
	close(fd);
	fd = open("/dev/full", O_WRONLY);
	check("/dev/full refuses writes", fd >= 0 && write(fd, "x", 1) < 0 && errno == ENOSPC);
	close(fd);
	char a[16] = { 0 }, b[16] = { 0 };
	fd = open("/dev/random", O_RDONLY);
	check("/dev/random reads", fd >= 0 && read(fd, a, sizeof(a)) == sizeof(a) &&
				   read(fd, b, sizeof(b)) == sizeof(b) && memcmp(a, b, sizeof(a)));
	close(fd);
}

/* Becoming someone leaves behind the namespace one had. */
static void become(void)
{
	int ns = ns_fork();
	check("(a bind in a namespace)", run(ns, 0, "bind", "/tmp/ns.c", "/tmp/ns.b") == 0);
	check("a user become has a fresh namespace, theirs to change",
	      run(ns, 0, "become", "user", "/tmp/ns.c/marker") == 0);
	check("and so does root become",
	      run(ns, 0, "become", "root", "/tmp/ns.c/marker") == 0);
	check("neither bind is in the system's",
	      !there("/tmp/ns.c/marker") && !there("/tmp/ns.a/marker"));
	sys_handle_close(ns);
}

static void unions(void)
{
	int ns = ns_fork();
	int r = run(ns, 0, "union", NULL, NULL);
	check("a union lists each name once, read a little at a time", r == 0 || r == 3);
	check("and its directory, opened and closed 600 times, is freed", r == 0);
	sys_handle_close(ns);
	for (int i = 0; i < 100; i++) {
		char path[64];
		snprintf(path, sizeof(path), "/tmp/ns.u1/file-with-a-longish-name-%03d", i);
		unlink(path);
		snprintf(path, sizeof(path), "/tmp/ns.u2/file-with-a-longish-name-%03d", i + 50);
		unlink(path);
	}
	rmdir("/tmp/ns.u1");
	rmdir("/tmp/ns.u2");
}

static void freed(void)
{
	int made = 0;
	for (int i = 0; i < 1500; i++) {
		int ns = -1;
		for (int tries = 0; tries < 100 && (ns = ns_fork()) < 0 && errno == ENOSPC; tries++)
			ms_sleep(10);           /* (the VFS hears of those let go a moment later) */
		if (ns < 0)
			break;
		made++;
		sys_handle_close(ns);
	}
	check("namespaces let go are freed (1500 made, 1024 at most at once)", made == 1500);
}

int main(int argc, char **argv)
{
	if (argc >= 3 && !strcmp(argv[1], "see"))
		return there(argv[2]) ? 0 : 1;
	if (argc >= 3 && !strcmp(argv[1], "absent"))
		return !there(argv[2]) && errno == ENOENT ? 0 : 1;
	if (argc >= 4 && !strcmp(argv[1], "bind"))
		return bind_child(argv[2], argv[3]);
	if (argc >= 4 && !strcmp(argv[1], "nobind"))
		return vfs_bind(argv[2], argv[3]) < 0 && errno == EPERM ? 0 : 1;
	if (argc >= 3 && !strcmp(argv[1], "lookup"))
		return ns_lookup(argv[2], false) > 0 ? 0 : 1;
	if (argc >= 3 && !strcmp(argv[1], "nolookup"))
		return ns_lookup(argv[2], false) == -ENOENT ? 0 : 1;
	if (argc >= 3 && !strcmp(argv[1], "noregister"))
		return ns_register(argv[2], sys_handle_dup(sys_endpoint_create(), BADGE_SERVICE))
		       == -EPERM ? 0 : 1;
	if (argc >= 4 && !strcmp(argv[1], "become"))
		return become_child(argv[2], argv[3]);
	if (argc >= 4 && !strcmp(argv[1], "list"))
		return list_child(argv[2], atoi(argv[3]));
	if (argc >= 2 && !strcmp(argv[1], "deep"))
		return deep_child();
	if (argc >= 2 && !strcmp(argv[1], "union"))
		return union_child();
	if (argc >= 2 && !strcmp(argv[1], "hold"))
		return hold_child();
	if (argc >= 2 && !strcmp(argv[1], "hang"))
		return hang_child();

	setvbuf(stdout, NULL, _IOLBF, 0);
	setup();
	layered();
	only_some();
	users();
	srv();
	devices();
	become();
	unions();
	freed();
	printf("nstest: %d failed\n", failures);
	return failures != 0;
}
