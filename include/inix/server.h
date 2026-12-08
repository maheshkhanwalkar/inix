/* Helpers for servers and their clients (Inix specific). */
#ifndef _INIX_SERVER_H_
#define _INIX_SERVER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <inix/ipc.h>
#include <inix/spawn.h>

/*
 * The name service.  ns_lookup returns a handle to the named service
 * (waiting for it to appear if 'wait'), or a negative errno.
 */
int ns_lookup(const char *name, bool wait);
int ns_register(const char *name, int handle);
/* Copy the i-th registered name into buf; -ENOENT past the end. */
int ns_list(int i, char *buf, size_t len);
/* Set the name service handle (for init, which implements it). */
void ns_set_handle(int handle);

/* Make a descriptor for an open file handle (e.g. one from a server). */
int handle_open(int handle, int flags);

/*
 * Start a server: spawn it and wait until it announces its endpoint
 * with server_announce().  Returns the process handle and stores a
 * handle to the server's endpoint in *ep; fails with -ECHILD if the
 * server dies first.
 */
int spawn_server(const void *image, size_t len, char *const argv[],
		 const struct spawn_opts *opts, int *ep);

/*
 * A server's main loop step: reply to 'token' (if not 0) with *m, then
 * wait for the next message on ep, received into buf.  A handle sent
 * with the reply (IPC_TAG_HANDLE) is closed once it is on its way, so
 * replies move handles rather than copy them.
 */
long server_reply_recv(uint64_t token, int ep, struct ipc_msg *m, void *buf, size_t max);

/* The same, for a server in an executable file. */
int spawnv_server(const char *path, char *const argv[], const struct spawn_opts *opts, int *ep);

/* Tell our parent we are ready to serve 'ep' (an endpoint we own). */
int server_announce(int ep);

/*
 * Mount the file system served by 'fs' at 'path' (see the VFS); 'what'
 * describes it for listings, e.g. "msdosfs blk/sd0p1".
 */
int mount(const char *path, int fs, const char *what);
/* Show directory 'dir' again at 'path' (a bind mount; root only). */
int mount_bind(const char *path, const char *dir);
/* Get the i-th mount: its path and description.  -ENOENT past the end. */
int getmount(int i, char *path, size_t pathlen, char *what, size_t whatlen);
int unmount(const char *path);

#endif
