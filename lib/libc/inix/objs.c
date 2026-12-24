/* Servers' tables of objects, and answering requests put aside (see <inix/server.h>). */
#include <errno.h>
#include <stdlib.h>
#include <inix/ipc.h>
#include <inix/server.h>
#include <inix/sys.h>

int objs_init(struct objs *t, int endpoint, unsigned nslots, unsigned ends)
{
	*t = (struct objs){ .endpoint = endpoint, .nslots = nslots, .ends = ends,
			    .slots = calloc(nslots, sizeof(struct obj_slot)) };
	return t->slots ? 0 : -ENOMEM;
}

int objs_alloc(struct objs *t)
{
	for (unsigned i = 0; i < t->nslots; i++) {
		if (!t->slots[i].used) {
			t->slots[i].used = true;
			t->slots[i].gen++;
			return i;
		}
	}
	return -ENFILE;
}

void objs_free(struct objs *t, int slot)
{
	t->slots[slot].used = false;    /* (the generation stays, for objs_find) */
}

static uint64_t badge(const struct objs *t, int slot, unsigned end)
{
	return 2 + (uint64_t)slot * t->ends + end + ((uint64_t)t->slots[slot].gen << 32);
}

int objs_handle(struct objs *t, int slot, unsigned end)
{
	return sys_handle_dup_watched(t->endpoint, badge(t, slot, end));
}

int objs_find(const struct objs *t, uint64_t b, unsigned *end)
{
	uint32_t low = b;
	if (low < 2 || (low - 2) / t->ends >= t->nslots)
		return -1;
	int slot = (low - 2) / t->ends;
	*end = (low - 2) % t->ends;
	return t->slots[slot].used && b == badge(t, slot, *end) ? slot : -1;
}

void objs_released(struct objs *t, void (*fn)(int slot, unsigned end))
{
	uint64_t b;
	unsigned end;
	while (sys_badge_released(t->endpoint, &b) == 0) {
		int slot = objs_find(t, b, &end);
		if (slot >= 0)
			fn(slot, end);          /* (else gone already) */
	}
}

long server_reply(uint64_t token, long result, const void *data, size_t len)
{
	struct ipc_msg m = { .w = { result }, .sbuf = data, .slen = len };
	return ipc_reply(token, &m);
}

bool server_waiting(uint64_t token)
{
	struct cred cr;
	return sys_ipc_cred(token, &cr) >= 0;
}
