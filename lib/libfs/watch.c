/*
 * Watches: what changes in a file system, as it happens (FILE_WATCH,
 * <inix/proto.h>), for libc's inotify.
 *
 * A watch is an open file of its own (fs.c keeps its handle, as any
 * open file's), of an inode: it keeps the events for it that are not yet
 * read, as the records a read gives, and the pollers waiting for them.
 * fs.c makes the events, in the requests that change things, all of
 * which run alone; so does making and freeing a watch.  The table of
 * watches is then only ever used alone, and needs no lock; a watch's
 * events and pollers, which reads and polls (running together) use too,
 * have one of their own.
 *
 * A watch names its inode by number, holding no node: an inode deleted
 * ends its watches (NOTIFY_DELETE_SELF, then NOTIFY_IGNORED), so one
 * made later with the number again is not reported to them.
 */
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <inix/proto.h>
#include <inix/server.h>
#include "watch.h"

#define BUCKETS         64
#define QUEUE_MAX       16384           /* a watch's unread events, in bytes */
#define RECORD(len)     (sizeof(struct io_notify) + (len))

struct fs_watch {
	struct fs_watch *next;          /* in its bucket */
	uint64_t ino;
	unsigned mask;                  /* NOTIFY_* wanted, and NOTIFY_ONESHOT */
	bool over;                      /* NOTIFY_IGNORED is queued: nothing after it */
	pthread_mutex_t lock;           /* for what follows */
	bool lost;                      /* NOTIFY_Q_OVERFLOW is queued: nothing after it */
	size_t len;                     /* of queue: whole records */
	char *queue;
	struct watchers pollers;
};

static struct fs_watch *table[BUCKETS];
static int count;

bool watching(void)
{
	return count > 0;
}

struct fs_watch *watch_new(uint64_t ino, unsigned mask)
{
	struct fs_watch *w = calloc(1, sizeof(*w));
	if (!w || !(w->queue = malloc(QUEUE_MAX + RECORD(0)))) {
		free(w);
		return NULL;
	}
	w->ino = ino;
	w->mask = mask;
	pthread_mutex_init(&w->lock, NULL);
	w->next = table[ino % BUCKETS];
	table[ino % BUCKETS] = w;
	count++;
	return w;
}

void watch_free(struct fs_watch *w)
{
	for (struct fs_watch **p = &table[w->ino % BUCKETS]; *p; p = &(*p)->next) {
		if (*p == w) {
			*p = w->next;
			break;
		}
	}
	count--;
	server_unwatch(&w->pollers);
	pthread_mutex_destroy(&w->lock);
	free(w->queue);
	free(w);
}

/*
 * Queue a record (lock held).  One that does not fit is lost, and
 * NOTIFY_Q_OVERFLOW takes its place (room is kept for it), once, until
 * the queue is read.
 */
static void queue(struct fs_watch *w, unsigned mask, uint32_t cookie, const char *name,
		  size_t len)
{
	size_t padded = name ? (len + 1 + 3) & ~(size_t)3 : 0;
	if (w->lost)
		return;
	if (w->len + RECORD(padded) > QUEUE_MAX) {
		w->lost = true;
		mask = NOTIFY_Q_OVERFLOW;
		cookie = 0;
		padded = 0;
	}
	struct io_notify *r = (struct io_notify *)(w->queue + w->len);
	*r = (struct io_notify){ 0, mask, cookie, padded };
	if (padded) {
		memcpy(r->name, name, len);
		memset(r->name + len, 0, padded - len);
	}
	w->len += RECORD(padded);
}

void watch_event(uint64_t ino, unsigned mask, uint32_t cookie, const char *name, size_t len)
{
	for (struct fs_watch *w = table[ino % BUCKETS]; w; w = w->next) {
		bool gone = mask & NOTIFY_DELETE_SELF;
		if (w->ino != ino || w->over || (!(w->mask & mask & NOTIFY_EVENTS) && !gone))
			continue;
		pthread_mutex_lock(&w->lock);
		if (w->mask & mask & NOTIFY_EVENTS)
			queue(w, mask, cookie, name, len);
		if (gone || (w->mask & NOTIFY_ONESHOT)) {
			w->over = true;
			queue(w, NOTIFY_IGNORED, 0, NULL, 0);
		}
		server_wake(&w->pollers, EPOLLIN);
		pthread_mutex_unlock(&w->lock);
	}
}

/* Read: the records that fit in max bytes (none fitting: EINVAL), into buf. */
static long take(struct fs_watch *w, char *buf, size_t max, struct ipc_msg *reply)
{
	size_t n = 0;
	while (n < w->len) {
		const struct io_notify *r = (const struct io_notify *)(w->queue + n);
		if (n + RECORD(r->len) > max)
			break;
		n += RECORD(r->len);
	}
	if (n == 0)
		return w->len ? -EINVAL : -EAGAIN;
	memcpy(buf, w->queue, n);
	memmove(w->queue, w->queue + n, w->len - n);
	w->len -= n;
	if (w->len == 0)
		w->lost = false;
	reply->sbuf = buf;
	reply->slen = n;
	return n;
}

long watch_request(struct fs_watch *w, struct ipc_msg *req, char *buf, struct ipc_msg *reply)
{
	long r;

	switch (IPC_LABEL(req->tag)) {
	case FILE_READ:
		pthread_mutex_lock(&w->lock);
		r = take(w, buf, req->w[1] < IPC_MAX_BULK ? req->w[1] : IPC_MAX_BULK, reply);
		pthread_mutex_unlock(&w->lock);
		return r;
	case FILE_POLL:
		pthread_mutex_lock(&w->lock);
		r = server_poll(&w->pollers, req, w->len ? EPOLLIN : 0);
		pthread_mutex_unlock(&w->lock);
		return r;
	case FILE_WATCH:                /* (alone) */
		w->mask = req->w[0] & (NOTIFY_EVENTS | NOTIFY_ONESHOT);
		return 0;
	case FILE_STAT:
		return -ENOSYS;
	default:
		return -EINVAL;
	}
}
