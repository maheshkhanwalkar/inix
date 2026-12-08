/*
 * The name service: a table from names to handles.  Servers register
 * the (badged) handles clients should use; lookups get a copy.  A lookup
 * may wait for a name that is not registered yet, which keeps the boot
 * order simple: clients can start before the servers they need.
 *
 * It also takes INIT_REBOOT, which ends the system (see init.c).
 *
 * The table is shared with init's boot thread, which registers the
 * servers it starts; a spinlock protects it.  Only root may register:
 * clients trust what they look up (the disks, the authentication
 * server), so a user must not be able to put a name there first.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/sys.h>
#include "init.h"

#define NAME_MAX_LEN 64

struct name {
	struct name *next;
	char name[NAME_MAX_LEN];
	int handle;
};

struct waiter {
	struct waiter *next;
	char name[NAME_MAX_LEN];
	uint64_t token;
};

static struct name *names;
static struct waiter *waiters;
static volatile int lock;

static void acquire(void)
{
	while (__atomic_exchange_n(&lock, 1, __ATOMIC_ACQUIRE))
		sys_yield();
}

static void release(void)
{
	__atomic_store_n(&lock, 0, __ATOMIC_RELEASE);
}

static struct name *find(const char *name)
{
	for (struct name *n = names; n; n = n->next)
		if (strcmp(n->name, name) == 0)
			return n;
	return NULL;
}

static void reply_handle(uint64_t token, int handle)
{
	struct ipc_msg m = { .tag = IPC_TAG_HANDLE, .w = { 0, 0, 0, handle } };
	ipc_reply(token, &m);
}

/* Register (or replace) a name; takes over the handle. */
void ns_add(const char *name, size_t len, int handle)
{
	char key[NAME_MAX_LEN];

	if (len >= sizeof(key)) {
		sys_handle_close(handle);
		return;
	}
	memcpy(key, name, len);
	key[len] = '\0';

	acquire();
	struct name *n = find(key);
	if (n) {
		sys_handle_close(n->handle);
	} else if ((n = calloc(1, sizeof(*n)))) {
		strcpy(n->name, key);
		n->next = names;
		names = n;
	} else {
		release();
		sys_handle_close(handle);
		return;
	}
	n->handle = handle;

	/* Answer everyone who was waiting for this name. */
	for (struct waiter **wp = &waiters; *wp;) {
		struct waiter *w = *wp;
		if (strcmp(w->name, key) == 0) {
			reply_handle(w->token, handle);
			*wp = w->next;
			free(w);
		} else {
			wp = &w->next;
		}
	}
	release();
}

/* Returns true if the reply must wait (the token was kept). */
static bool lookup(const char *key, bool wait, uint64_t token, struct ipc_msg *m)
{
	bool deferred = false;

	acquire();
	struct name *n = find(key);
	if (n) {
		/* A copy, since the name may be replaced before we reply. */
		int h = sys_handle_dup(n->handle, 0);
		*m = h < 0 ? (struct ipc_msg){ .w = { h } }
			   : (struct ipc_msg){ .tag = IPC_TAG_HANDLE, .w = { 0, 0, 0, h } };
	} else if (wait) {
		struct waiter *w = calloc(1, sizeof(*w));
		if (w) {
			strcpy(w->name, key);
			w->token = token;
			w->next = waiters;
			waiters = w;
			deferred = true;
		} else {
			*m = (struct ipc_msg){ .w = { -ENOMEM } };
		}
	} else {
		*m = (struct ipc_msg){ .w = { -ENOENT } };
	}
	release();
	return deferred;
}

/* The i-th name (in no particular order), for listings. */
static void list(uint64_t i, struct ipc_msg *m, char *out)
{
	*m = (struct ipc_msg){ .w = { -ENOENT } };
	acquire();
	for (struct name *n = names; n; n = n->next) {
		if (i-- == 0) {
			strcpy(out, n->name);
			*m = (struct ipc_msg){ .sbuf = out, .slen = strlen(out) };
			break;
		}
	}
	release();
}

void ns_serve(int ep)
{
	struct ipc_msg m = { 0 };
	char key[NAME_MAX_LEN], out[NAME_MAX_LEN];
	uint64_t token = 0;

	for (;;) {
		/* A handle sent with the reply is ours to close once it went out. */
		int sent = token && (m.tag & IPC_TAG_HANDLE) ? (int)m.w[3] : 0;
		m.rbuf = key;
		m.rmax = sizeof(key) - 1;
		long r = ipc_reply_recv(token, ep, &m);
		if (sent)
			sys_handle_close(sent);
		if (r < 0) {
			token = 0;
			m = (struct ipc_msg){ 0 };
			continue;
		}
		token = m.token;
		if (m.tag & IPC_TAG_TRUNCATED) {
			if (m.tag & IPC_TAG_HANDLE)
				sys_handle_close(m.w[3]);
			m = (struct ipc_msg){ .w = { -ENAMETOOLONG } };
			continue;
		}
		key[m.rlen] = '\0';

		switch (IPC_LABEL(m.tag)) {
		case NS_REGISTER: {
			struct ucred cr;
			if (!(m.tag & IPC_TAG_HANDLE)) {
				m = (struct ipc_msg){ .w = { -EINVAL } };
				break;
			}
			if (sys_ipc_cred(token, &cr) < 0 || cr.uid != 0) {
				sys_handle_close(m.w[3]);
				m = (struct ipc_msg){ .w = { -EPERM } };
				break;
			}
			ns_add(key, m.rlen, m.w[3]);
			m = (struct ipc_msg){ 0 };
			break;
		}
		case NS_LOOKUP:
			if (lookup(key, m.w[0], token, &m))
				token = 0;      /* answered when the name appears */
			break;
		case NS_LIST:
			list(m.w[0], &m, out);
			break;
		case INIT_REBOOT: {
			struct ucred cr;
			long r = sys_ipc_cred(token, &cr) < 0 || cr.uid != 0 ? -EPERM
								     : shutdown_system(m.w[0]);
			m = (struct ipc_msg){ .w = { r } };
			break;
		}
		default:
			if (m.tag & IPC_TAG_HANDLE)
				sys_handle_close(m.w[3]);
			m = (struct ipc_msg){ .w = { -ENOSYS } };
			break;
		}
	}
}
