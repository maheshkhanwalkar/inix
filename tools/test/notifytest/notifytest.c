/*
 * notifytest: inotify (libc's, over the file systems' watches): the
 * events of a directory's entries and of a file, renames paired, a
 * watch's end, reading, polling and epoll, and a watch added while
 * another thread waits.  In a directory of its own under the one given
 * (default /tmp), removed at the end.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/stat.h>

static int failures;

static void check(const char *what, int ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		failures++;
}

static char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
static size_t len, at;          /* what the last read gave, and where we are in it */

/* The next event (waiting up to ms for one), or NULL. */
static struct inotify_event *next(int in, int ms)
{
	if (at >= len) {
		struct pollfd p = { in, POLLIN, 0 };
		if (poll(&p, 1, ms) != 1)
			return NULL;
		ssize_t n = read(in, buf, sizeof(buf));
		if (n <= 0)
			return NULL;
		len = n;
		at = 0;
	}
	struct inotify_event *ev = (struct inotify_event *)(buf + at);
	at += sizeof(*ev) + ev->len;
	return ev;
}

/* Is the next event mask (and name, if given) of wd? */
static bool expect(int in, int wd, unsigned mask, const char *name)
{
	struct inotify_event *ev = next(in, 1000);
	if (!ev) {
		printf("     (no event)\n");
		return false;
	}
	bool ok = ev->wd == wd && ev->mask == mask &&
		  (name ? ev->len && strcmp(ev->name, name) == 0 : ev->len == 0);
	if (!ok)
		printf("     (wd %d, mask %#x, name %s)\n", ev->wd, ev->mask,
		       ev->len ? ev->name : "-");
	return ok;
}

static bool nothing(int in)
{
	return next(in, 200) == NULL;
}

struct waiter {
	int in;
	int woken;
};

static void *waiter(void *arg)
{
	struct waiter *w = arg;
	struct pollfd p = { w->in, POLLIN, 0 };
	w->woken = poll(&p, 1, 5000) == 1;
	return NULL;
}

int main(int argc, char **argv)
{
	char dir[256], path[400], path2[400], sub[300];
	const char *top = argc > 1 ? argv[1] : "/tmp";
	setvbuf(stdout, NULL, _IOLBF, 0);

	snprintf(dir, sizeof(dir), "%s/notifytest.%d", top, getpid());
	snprintf(path, sizeof(path), "%s/a", dir);
	snprintf(path2, sizeof(path2), "%s/b", dir);
	snprintf(sub, sizeof(sub), "%s/d", dir);
	check("a directory to watch", mkdir(dir, 0755) == 0);

	int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	check("inotify_init1", in >= 0);
	char c[64];
	check("nothing to read yet: EAGAIN", read(in, c, sizeof(c)) < 0 && errno == EAGAIN);
	int wd = inotify_add_watch(in, dir, IN_ALL_EVENTS & ~(IN_ACCESS | IN_OPEN | IN_CLOSE_NOWRITE));
	check("a watch of it", wd > 0);
	check("the same directory again: the same watch",
	      inotify_add_watch(in, dir, IN_ALL_EVENTS & ~(IN_ACCESS | IN_OPEN | IN_CLOSE_NOWRITE)) ==
	      wd);

	/* Its entries. */
	int fd = open(path, O_WRONLY | O_CREAT, 0644);
	check("a file made: IN_CREATE", expect(in, wd, IN_CREATE, "a"));
	write(fd, "x", 1);
	check("written: IN_MODIFY", expect(in, wd, IN_MODIFY, "a"));
	close(fd);
	check("closed: IN_CLOSE_WRITE", expect(in, wd, IN_CLOSE_WRITE, "a"));
	chmod(path, 0600);
	check("its mode changed: IN_ATTRIB", expect(in, wd, IN_ATTRIB, "a"));

	rename(path, path2);
	struct inotify_event *from = next(in, 1000);
	uint32_t cookie = from ? from->cookie : 0;
	check("renamed: IN_MOVED_FROM the old name",
	      from && from->mask == IN_MOVED_FROM && strcmp(from->name, "a") == 0 && cookie);
	struct inotify_event *to = next(in, 1000);
	check("and IN_MOVED_TO the new, the same cookie",
	      to && to->mask == IN_MOVED_TO && strcmp(to->name, "b") == 0 && to->cookie == cookie);

	mkdir(sub, 0755);
	check("a directory made: IN_CREATE | IN_ISDIR", expect(in, wd, IN_CREATE | IN_ISDIR, "d"));

	/* A file's own watch, and its end. */
	int fwd = inotify_add_watch(in, path2, IN_MODIFY | IN_DELETE_SELF);
	check("a watch of the file", fwd > 0 && fwd != wd);
	fd = open(path2, O_WRONLY | O_APPEND);
	write(fd, "y", 1);
	struct inotify_event *e1 = next(in, 1000), *e2 = next(in, 1000);
	check("written: IN_MODIFY to both watches",
	      e1 && e2 && e1->mask == IN_MODIFY && e2->mask == IN_MODIFY &&
	      ((e1->wd == fwd && e2->wd == wd) || (e1->wd == wd && e2->wd == fwd)));
	close(fd);
	check("closed: IN_CLOSE_WRITE to the directory's only", expect(in, wd, IN_CLOSE_WRITE, "b"));
	unlink(path2);
	e1 = next(in, 1000);
	e2 = next(in, 1000);
	struct inotify_event *e3 = next(in, 1000);
	bool del = false, self = false, ign = false;
	for (struct inotify_event *e[] = { e1, e2, e3 }, **p = e; p < e + 3; p++) {
		if (!*p)
			continue;
		del |= (*p)->wd == wd && (*p)->mask == IN_DELETE && strcmp((*p)->name, "b") == 0;
		self |= (*p)->wd == fwd && (*p)->mask == IN_DELETE_SELF;
		ign |= (*p)->wd == fwd && (*p)->mask == IN_IGNORED;
	}
	check("deleted: IN_DELETE, IN_DELETE_SELF and IN_IGNORED", del && self && ign);
	check("its watch is gone", inotify_rm_watch(in, fwd) < 0 && errno == EINVAL);
	rmdir(sub);
	check("a directory removed: IN_DELETE | IN_ISDIR", expect(in, wd, IN_DELETE | IN_ISDIR, "d"));
	check("and nothing else", nothing(in));

	/* A read too small for the next event; epoll. */
	close(open(path, O_RDONLY | O_CREAT, 0644));
	check("a read too small: EINVAL",
	      read(in, c, sizeof(struct inotify_event)) < 0 && errno == EINVAL);
	int ep = epoll_create1(0);
	struct epoll_event ee = { .events = EPOLLIN };
	epoll_ctl(ep, EPOLL_CTL_ADD, in, &ee);
	check("epoll: readable", epoll_wait(ep, &ee, 1, 1000) == 1);
	check("IN_CREATE", expect(in, wd, IN_CREATE, "a"));
	check("epoll: not readable once read", epoll_wait(ep, &ee, 1, 100) == 0);
	unlink(path);
	check("epoll: woken by the next", epoll_wait(ep, &ee, 1, 1000) == 1);
	check("IN_DELETE", expect(in, wd, IN_DELETE, "a"));
	close(ep);

	/* A watch added while another thread waits: its events wake it. */
	struct waiter w = { in, 0 };
	pthread_t t;
	mkdir(sub, 0755);
	check("IN_CREATE", expect(in, wd, IN_CREATE | IN_ISDIR, "d"));
	inotify_rm_watch(in, wd);
	check("removed: IN_IGNORED", expect(in, wd, IN_IGNORED, NULL));
	pthread_create(&t, NULL, waiter, &w);
	usleep(200000);
	int swd = inotify_add_watch(in, sub, IN_CREATE);
	snprintf(path, sizeof(path), "%s/e", sub);
	close(open(path, O_RDONLY | O_CREAT, 0644));
	pthread_join(t, NULL);
	check("a watch added while a poll waits wakes it", w.woken);
	check("its IN_CREATE", expect(in, swd, IN_CREATE, "e"));

	/* Not a directory, with IN_ONLYDIR; a blocking read. */
	check("IN_ONLYDIR of a file: ENOTDIR",
	      inotify_add_watch(in, path, IN_ALL_EVENTS | IN_ONLYDIR) < 0 && errno == ENOTDIR);
	int in2 = inotify_init();
	int wd2 = inotify_add_watch(in2, sub, IN_DELETE);
	if (fork() == 0) {
		usleep(200000);
		unlink(path);
		_exit(0);
	}
	ssize_t n = read(in2, buf, sizeof(buf));
	struct inotify_event *ev = (struct inotify_event *)buf;
	check("a read waits for the event (made by a child)",
	      n > 0 && ev->wd == wd2 && ev->mask == IN_DELETE && strcmp(ev->name, "e") == 0);
	close(in2);
	close(in);

	rmdir(sub);
	rmdir(dir);
	printf("notifytest: %d failed\n", failures);
	return failures != 0;
}
