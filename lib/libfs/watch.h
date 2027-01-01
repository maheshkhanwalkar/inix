/* Watches (watch.c), for fs.c: FILE_WATCH, inotify's server half. */
#ifndef _LIBFS_WATCH_H_
#define _LIBFS_WATCH_H_

#include <stdbool.h>
#include <stdint.h>
#include <inix/ipc.h>

struct fs_watch;

/*
 * Is anything watched?  Finding the directory and name an event is for
 * costs lookups, done only then.  (Read alone, as events are made.)
 */
bool watching(void);

/* A new watch of inode ino, for the events in mask (NOTIFY_*), or NULL. */
struct fs_watch *watch_new(uint64_t ino, unsigned mask);

/* Its handle is gone: it is forgotten. */
void watch_free(struct fs_watch *w);

/* A request on a watch's handle (FILE_READ, FILE_POLL, FILE_WATCH); buf holds a reply. */
long watch_request(struct fs_watch *w, struct ipc_msg *req, char *buf, struct ipc_msg *reply);

/*
 * An event for the watches of inode ino: of the inode itself (name
 * NULL), or of its entry 'name' (a directory's; len bytes).  A deleted
 * inode's (NOTIFY_DELETE_SELF) ends its watches.
 */
void watch_event(uint64_t ino, unsigned mask, uint32_t cookie, const char *name, size_t len);

#endif
