/*
 * The terminal line discipline (see <inix/ldisc.h>).
 */
#include <errno.h>
#include <signal.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <inix/ldisc.h>
#include <inix/proto.h>
#include <inix/sys.h>

void ldisc_init(struct ldisc *t, void (*echo)(struct ldisc *t, const char *s, size_t len),
		void *arg, int dev, int cols, int rows)
{
	memset(t, 0, sizeof(*t));
	t->echo = echo;
	t->arg = arg;
	t->dev = dev;
	t->cols = cols;
	t->rows = rows;
	t->onlcr = true;
}

/* ----------------------------------------------------------------- input */

static size_t input_count(const struct ldisc *t)
{
	return t->in_head - t->in_tail;
}

static void input_push(struct ldisc *t, const char *s, size_t len)
{
	for (size_t i = 0; i < len && input_count(t) < LDISC_INPUT; i++)
		t->input[t->in_head++ % LDISC_INPUT] = s[i];
}

/* How much one read may take now: in cooked mode, up to the end of a line. */
static size_t readable(const struct ldisc *t, size_t max)
{
	size_t n = 0, avail = input_count(t);
	while (n < avail && n < max) {
		char c = t->input[(t->in_tail + n++) % LDISC_INPUT];
		if (!t->raw && c == '\n')
			break;
	}
	return n;
}

/* ^C, ^\ and ^Z: signal the foreground process group. */
static void interrupt(struct ldisc *t, int sig, const char *echoed)
{
	t->echo(t, echoed, 3);
	t->line_len = 0;
	if (t->fg_pgrp > 0)
		sys_kill(-t->fg_pgrp, sig);
}

/* Erase the last character of the line being edited (its UTF-8 bytes). */
static void erase_char(struct ldisc *t)
{
	if (t->line_len == 0)
		return;
	while (t->line_len > 1 && (t->line[t->line_len - 1] & 0xc0) == 0x80)
		t->line_len--;
	t->line_len--;
	t->echo(t, "\b \b", 3);
}

static void input_byte(struct ldisc *t, char c)
{
	if (t->raw) {
		input_push(t, &c, 1);
		return;
	}
	/* Cooked mode does not edit with cursor keys: drop escape sequences. */
	if (t->esc_state) {
		if (t->esc_state == 1)
			t->esc_state = c == '[' || c == 'O' ? 2 : 0;
		else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '~')
			t->esc_state = 0;
		return;
	}
	switch (c) {
	case '\033':
		t->esc_state = 1;
		break;
	case '\r':
	case '\n':
		t->line[t->line_len++] = '\n';
		t->echo(t, "\n", 1);
		input_push(t, t->line, t->line_len);
		t->line_len = 0;
		break;
	case '\b':
	case 0x7f:
		erase_char(t);
		break;
	case 0x15:                      /* ^U */
		while (t->line_len > 0)
			erase_char(t);
		break;
	case 0x04:                      /* ^D */
		if (t->line_len == 0)
			t->pending_eofs++;
		input_push(t, t->line, t->line_len);
		t->line_len = 0;
		break;
	case 0x03:                      /* ^C */
		interrupt(t, SIGINT, "^C\n");
		break;
	case 0x1c:                      /* ^\ */
		interrupt(t, SIGQUIT, "^\\\n");
		break;
	case 0x1a:                      /* ^Z */
		interrupt(t, SIGTSTP, "^Z\n");
		break;
	default:
		if ((unsigned char)c >= 0x20 && t->line_len < LDISC_LINE - 1) {
			t->line[t->line_len++] = c;
			t->echo(t, &c, 1);
		}
		break;
	}
}

void ldisc_input(struct ldisc *t, const char *buf, size_t len)
{
	for (size_t i = 0; i < len; i++)
		input_byte(t, buf[i]);
}

/* --------------------------------------------------------------- readers */

/*
 * May this reader have input now?  Job control is among the groups of
 * the terminal's session, that of whoever set its foreground group: a
 * process of another session (a terminal multiplexer's server, reading
 * its client's terminal) reads when it likes, as on Unix a process
 * whose controlling terminal this is not.
 */
static bool foreground(const struct ldisc *t, const struct ldisc_reader *r)
{
	return t->fg_pgrp <= 0 || r->pgid == t->fg_pgrp || r->sid != t->sid;
}

static void drop_reader(struct ldisc *t, int i)
{
	memmove(t->readers + i, t->readers + i + 1, (--t->nreaders - i) * sizeof(t->readers[0]));
}

/* What epoll sees (once the readers have been served). */
static unsigned ready(const struct ldisc *t)
{
	return EPOLLOUT | (input_count(t) || t->pending_eofs || t->hungup ? EPOLLIN : 0) |
	       (t->hungup ? EPOLLHUP : 0);
}

/*
 * Answer waiting readers while there is input (or an end of file).  A
 * reader may have gone away meanwhile (killed, or interrupted by a
 * signal); then the input stays for the next one.
 */
void ldisc_serve(struct ldisc *t)
{
	char buf[LDISC_INPUT];

	for (int r = 0; r < t->nreaders;) {
		if (!foreground(t, &t->readers[r]) && !t->hungup) {
			r++;            /* (it waits) */
			continue;
		}
		size_t n = readable(t, t->readers[r].max);
		if (n == 0 && t->pending_eofs == 0 && !t->hungup)
			break;
		for (size_t i = 0; i < n; i++)
			buf[i] = t->input[(t->in_tail + i) % LDISC_INPUT];
		struct ipc_msg m = { .w = { n }, .sbuf = buf, .slen = n };
		if (ipc_reply(t->readers[r].token, &m) == 0) {
			t->in_tail += n;
			if (n == 0 && t->pending_eofs)
				t->pending_eofs--;
		}
		drop_reader(t, r);
	}
	if (t->watchers.first && (ready(t) & (EPOLLIN | EPOLLHUP)))
		server_wake(&t->watchers, ready(t));
}

/* Forget readers that stopped waiting (ipc_cred knows only live callers). */
static void prune_readers(struct ldisc *t)
{
	struct cred cr;
	for (int i = t->nreaders - 1; i >= 0; i--)
		if (sys_ipc_cred(t->readers[i].token, &cr) < 0)
			drop_reader(t, i);
}

/* ------------------------------------------------------------- requests */

long ldisc_request(struct ldisc *t, struct ipc_msg *req, struct ipc_msg *reply)
{
	switch (IPC_LABEL(req->tag)) {
	case FILE_READ: {
		struct cred cr;
		int pid = sys_ipc_cred(req->token, &cr);
		if (pid < 0)
			return SERVER_DEFER;    /* gone already */
		if (t->nreaders == LDISC_READERS)
			prune_readers(t);
		if (t->nreaders == LDISC_READERS)
			return -EAGAIN;
		struct ldisc_reader r = { req->token,
					  req->w[1] < LDISC_INPUT ? req->w[1] : LDISC_INPUT,
					  sys_getpgid(pid), sys_getsid(pid) };
		if (!foreground(t, &r) && !t->hungup) {
			sys_kill(-r.pgid, SIGTTIN);     /* a background job: stop it */
			if (req->w[2] & IO_NOWAIT)
				return -EAGAIN;
		}
		/* Not waiting: only if it can be answered now, before any other. */
		if ((req->w[2] & IO_NOWAIT) && (t->nreaders > 0 ||
		    (readable(t, LDISC_INPUT) == 0 && t->pending_eofs == 0 && !t->hungup)))
			return -EAGAIN;
		t->readers[t->nreaders++] = r;
		return SERVER_DEFER;    /* answered by ldisc_serve() */
	}
	case FILE_POLL:
		return server_poll(&t->watchers, req, ready(t));
	case FILE_STAT: {
		static struct io_stat st;
		st = (struct io_stat){ .mode = S_IFCHR | 0620, .blksize = 1024, .rdev = t->dev };
		reply->sbuf = &st;
		reply->slen = sizeof(st);
		return 0;
	}
	case FILE_IOCTL:
		switch (req->w[0]) {
		case IOCTL_TTY_SIZE:
			reply->w[1] = t->cols;
			reply->w[2] = t->rows;
			reply->w[3] = t->onlcr ? 0 : TTY_NO_ONLCR;
			return 0;
		case IOCTL_TTY_RAW:
			t->raw = req->w[1] != 0;
			return 0;
		case IOCTL_TTY_ONLCR:
			t->onlcr = req->w[1] != 0;
			return 0;
		case IOCTL_TTY_SETPGRP: {
			struct cred cr;
			int pid = sys_ipc_cred(req->token, &cr);
			t->fg_pgrp = req->w[1];
			t->sid = pid > 0 ? sys_getsid(pid) : 0;
			return 0;
		}
		case IOCTL_TTY_GETPGRP:
			reply->w[1] = t->fg_pgrp;
			return 0;
		default:
			return -ENOTTY;
		}
	default:
		return -ENOSYS;
	}
}

void ldisc_resize(struct ldisc *t, int cols, int rows)
{
	if (cols == t->cols && rows == t->rows)
		return;
	t->cols = cols;
	t->rows = rows;
	if (t->fg_pgrp > 0)
		sys_kill(-t->fg_pgrp, SIGWINCH);
}

void ldisc_hangup(struct ldisc *t)
{
	if (t->hungup)
		return;
	t->hungup = true;
	if (t->fg_pgrp > 0) {
		sys_kill(-t->fg_pgrp, SIGHUP);
		sys_kill(-t->fg_pgrp, SIGCONT);         /* (a stopped job hears it too) */
	}
	ldisc_serve(t);
}
