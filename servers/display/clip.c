/*
 * The clipboard (see <inix/display.h>): who offers it, in what types,
 * and the pastes waiting for its owner to take their pipes.
 *
 * The display never holds the data, only the write ends of pastes'
 * pipes, between DPY_RECEIVE and the owner's DPY_TRANSFER.
 */
#include <errno.h>
#include <string.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/sys.h>
#include "display.h"

#define TYPES_MAX       256     /* the types offered, NUL after each */
#define MAX_TRANSFERS   16      /* pastes not yet taken by the owner */

static struct client *owner;            /* NULL: the clipboard is empty */
static uint32_t offer;                  /* the owner's name for it */
static char types[TYPES_MAX];
static size_t types_len;

static struct transfer {
	uint32_t id;                    /* 0: a free slot */
	struct client *owner;
	int handle;                     /* the pipe's write end */
	char type[64];
} transfers[MAX_TRANSFERS];
static uint32_t next_transfer;

/* A paste the owner will never take: its pipe is closed (the paster reads its end). */
static void drop(struct transfer *t)
{
	struct ipc_msg m = { .tag = FILE_CLOSE };       /* (for the FILE_DUP sent with it) */
	ipc_call(t->handle, &m);
	sys_handle_close(t->handle);
	t->id = 0;
}

/* Is type, len bytes, one of those offered? */
static bool offered(const char *type, size_t len)
{
	for (size_t i = 0; i < types_len; i += strlen(types + i) + 1)
		if (strlen(types + i) == len && memcmp(types + i, type, len) == 0)
			return true;
	return false;
}

static void changed(void)
{
	send_all(&(struct dpy_event){ .type = DPY_EV_SELECTION, .a = owner != NULL });
}

bool clip_offer(struct client *c, uint32_t id, const char *list, size_t len)
{
	size_t end = len;                       /* (the last word is padded with NULs) */
	while (end && list[end - 1] == '\0')
		end--;
	if (id && (!end || end == len || end + 1 > TYPES_MAX))
		return false;                   /* none, or the last not ended */
	len = end + 1;
	if (!id) {                              /* given up: only by its owner */
		if (owner != c)
			return true;
		owner = NULL;
		changed();
		return true;
	}
	if (owner && (owner != c || offer != id))
		send_event(owner, &(struct dpy_event){ .type = DPY_EV_CANCELLED, .id = offer });
	owner = c;
	offer = id;
	memcpy(types, list, len);
	types_len = len;
	changed();
	return true;
}

long clip_types(struct ipc_msg *reply)
{
	if (!owner)
		return -ENOENT;
	reply->sbuf = types;
	reply->slen = types_len;
	return 0;
}

long clip_receive(struct ipc_msg *req, const char *type, size_t len)
{
	while (len && type[len - 1] == '\0')
		len--;
	if (!owner)
		return -ENOENT;
	if (!offered(type, len) || len >= sizeof(transfers[0].type))
		return -EINVAL;
	struct transfer *t = NULL;
	for (int i = 0; i < MAX_TRANSFERS && !t; i++)
		if (!transfers[i].id)
			t = &transfers[i];
	if (!t)
		return -EBUSY;
	int h = server_take_handle(req);
	if (h < 0)
		return -EINVAL;
	if (++next_transfer == 0)
		next_transfer = 1;
	*t = (struct transfer){ next_transfer, owner, h, "" };
	memcpy(t->type, type, len);
	send_event(owner, &(struct dpy_event){ .type = DPY_EV_SEND, .id = offer, .b = t->id });
	return 0;
}

long clip_transfer(struct client *c, uint32_t id, struct ipc_msg *reply)
{
	for (int i = 0; i < MAX_TRANSFERS; i++) {
		struct transfer *t = &transfers[i];
		if (t->id != id || t->owner != c)
			continue;
		reply->tag |= IPC_TAG_HANDLE;   /* (moved: the reply closes ours) */
		reply->w[3] = t->handle;
		reply->sbuf = t->type;
		reply->slen = strlen(t->type);
		t->id = 0;
		return 0;
	}
	return -ENOENT;
}

void clip_gone(struct client *c)
{
	for (int i = 0; i < MAX_TRANSFERS; i++)
		if (transfers[i].id && transfers[i].owner == c)
			drop(&transfers[i]);
	if (owner == c) {
		owner = NULL;
		changed();
	}
}
