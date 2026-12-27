/*
 * TCP (RFC 9293), with the usual refinements:
 *
 *   - retransmission timeouts from measured round trips (RFC 6298),
 *     backing off exponentially;
 *   - slow start, congestion avoidance and fast retransmit (RFC 5681),
 *     the window growing by the bytes acknowledged (RFC 3465);
 *   - Nagle's algorithm (off with TCP_NODELAY);
 *   - segments that arrive early are kept until the gap is filled;
 *   - zero windows are probed;
 *   - acknowledgements are delayed to the end of each batch of received
 *     frames, so one acknowledges everything that came in together;
 *   - window scaling (RFC 7323), so that more than 64 KiB can be in
 *     flight.
 *
 * Not done: timestamps, selective acknowledgements, urgent data,
 * keepalives.
 *
 * A connection is a socket with a TCB.  Its buffers are rings: sent
 * data stays in the send ring until acknowledged.  Both start at 64
 * KiB, which is all most connections need, and grow, up to 1 MiB, for
 * those that move a lot:
 *
 *   - the receive ring, when the peer has sent most of a ring's worth
 *     in a round trip while our reader keeps up (the ring is less than
 *     half full): the window, not the reader, is what holds the peer
 *     back (as Linux's receive buffer tuning judges it);
 *   - the send ring, when a writer would wait for room in it and the
 *     peer's window and the congestion window would both take more
 *     than it holds.
 *
 * The window scale we offer is the one the largest ring needs.
 */
#include <errno.h>
#include <sys/epoll.h>
#include <stdlib.h>
#include <string.h>
#include <inix/sys.h>
#include "inet.h"

#define RING_MIN      65536             /* the rings' size at first */
#define RING_MAX      (1 << 20)         /* and at most */
#define WSCALE        5                 /* our window scale: 65535 << 5 > RING_MAX */
#define SB_LOWAT      16384             /* a blocked writer waits for this much room */
#define MSS_DEFAULT   536               /* when the peer does not say */
#define RTO_INIT      1000              /* ms */
#define RTO_MIN       200
#define RTO_MAX       60000
#define MAX_RETRIES   12                /* retransmissions before giving up */
#define SYN_RETRIES   5
#define TIME_WAIT_MS  15000             /* (2 MSL, shortened) */
#define FIN_WAIT_2_MS 60000             /* for a closed socket whose peer stays silent */
#define OOO_MAX       1024              /* segments kept that came early */

#define SEQ_LT(a, b)  ((int32_t)((a) - (b)) < 0)
#define SEQ_LEQ(a, b) ((int32_t)((a) - (b)) <= 0)
#define SEQ_GT(a, b)  ((int32_t)((a) - (b)) > 0)
#define SEQ_GEQ(a, b) ((int32_t)((a) - (b)) >= 0)

static inline uint32_t umin(uint32_t a, uint32_t b) { return a < b ? a : b; }
static inline uint32_t umax(uint32_t a, uint32_t b) { return a > b ? a : b; }

struct ooo {                            /* a segment that came early */
	struct ooo *next;
	uint32_t seq;
	size_t len;
	bool fin;
	uint8_t data[];
};

struct tcb {
	struct socket *so;
	int state;
	struct tcb *ack_next;           /* in the list of acknowledgements due */
	bool ack_queued;                /* on that list */
	bool ack_due;                   /* an acknowledgement should go out */

	/* Sending. */
	uint32_t iss;
	uint32_t snd_una;               /* oldest unacknowledged */
	uint32_t snd_nxt;               /* next to send */
	uint32_t snd_max;               /* highest sent */
	uint32_t snd_wnd, snd_wl1, snd_wl2;
	uint32_t sb_seq;                /* sequence number of the first byte in the ring */
	uint8_t *sb;
	size_t sb_size, sb_head, sb_len;
	bool fin_queued, fin_acked;
	bool probe;                     /* send one byte into a zero window */
	uint32_t mss;
	uint8_t snd_scale, rcv_scale;   /* window scales: the peer's, ours (0: none) */
	uint32_t cwnd, ssthresh;
	uint32_t ca_acked;              /* bytes acknowledged towards cwnd's next segment */
	int dupacks;

	/* Receiving. */
	uint32_t irs;
	uint32_t rcv_nxt;
	uint32_t rcv_adv;               /* right edge of the window we advertised */
	uint8_t *rb;
	size_t rb_size, rb_head, rb_len;
	bool fin_rcvd;
	struct ooo *ooo;
	int nooo;
	uint32_t rcv_mark;              /* rcv_nxt at rcv_mark_at, to see how much came in */
	uint64_t rcv_mark_at;           /* a round trip (0: not yet) */

	/* Timers (ms since boot, 0: off) and round trip estimates. */
	uint64_t rexmt_at;
	uint64_t close_at;              /* TIME_WAIT and FIN_WAIT_2 */
	uint32_t rto;
	uint32_t srtt8, rttvar4;        /* smoothed round trip x 8, its variation x 4 */
	bool timing;
	uint32_t rtt_seq;
	uint64_t rtt_start;
	int retries;

	/* For netstat -v. */
	uint32_t rexmits;               /* retransmissions: timeouts and fast ones */
	uint64_t heard_at;              /* the last segment from the peer */
};

static struct tcb *ackq;                /* acknowledgements due (tcp_flush) */

static void tcp_output(struct tcb *tp, bool ack);

int tcp_state(const struct socket *so)
{
	return so->tcb ? so->tcb->state : TCPS_CLOSED;
}

size_t tcp_readable(const struct socket *so)
{
	return so->tcb ? so->tcb->rb_len : 0;
}

size_t tcp_unsent(const struct socket *so)
{
	return so->tcb ? so->tcb->sb_len : 0;
}

/* What netstat -v shows of a connection: where it stands, both ways. */
void tcp_info(const struct socket *so, struct inet_sockinfo *si)
{
	const struct tcb *tp = so->tcb;
	if (!tp)
		return;
	si->snd_wnd = tp->snd_wnd;
	si->rcv_wnd = SEQ_GT(tp->rcv_adv, tp->rcv_nxt) ? tp->rcv_adv - tp->rcv_nxt : 0;
	si->cwnd = tp->cwnd;
	si->rto = tp->rto;
	si->rexmits = tp->rexmits;
	si->unacked = tp->snd_max - tp->snd_una;
	size_t bytes = 0;
	for (const struct ooo *o = tp->ooo; o; o = o->next)
		bytes += o->len;
	si->early = bytes;
	si->heard = tp->heard_at ? now_ms - tp->heard_at : 0;
}

/*
 * For poll: EPOLLIN if a read would not wait (data, their FIN, or the
 * end), EPOLLOUT if a write would not (room for SB_LOWAT bytes, or it
 * would fail), EPOLLHUP when both directions are done.  Connecting is
 * neither; a listener is readable with connections to accept.
 */
unsigned tcp_poll(const struct socket *so)
{
	struct tcb *tp = so->tcb;
	if (!tp)
		return EPOLLIN | EPOLLOUT | EPOLLHUP;      /* never connected, or gone */
	switch (tp->state) {
	case TCPS_LISTEN:
		return so->accq ? EPOLLIN : 0;
	case TCPS_SYN_SENT:
	case TCPS_SYN_RECEIVED:
		return 0;
	case TCPS_CLOSED:
		return EPOLLIN | EPOLLOUT | EPOLLHUP;
	default:
		break;
	}
	unsigned ev = tp->rb_len || tp->fin_rcvd ? EPOLLIN : 0;
	bool sending = !tp->fin_queued && (tp->state == TCPS_ESTABLISHED ||
					   tp->state == TCPS_CLOSE_WAIT);
	if (!sending || tp->sb_size - tp->sb_len >= SB_LOWAT)
		ev |= EPOLLOUT;
	if (tp->fin_rcvd && !sending)
		ev |= EPOLLHUP;
	return ev;
}

/* A closed socket that is no listener's: nobody will read from it. */
static bool orphan(const struct socket *so)
{
	return so->closed && !so->listener;
}

static struct tcb *tcb_new(struct socket *so, int state)
{
	struct tcb *tp = calloc(1, sizeof(*tp));
	if (!tp)
		return NULL;
	if (state != TCPS_LISTEN) {
		tp->sb = malloc(tp->sb_size = RING_MIN);
		tp->rb = malloc(tp->rb_size = RING_MIN);
		if (!tp->sb || !tp->rb) {
			free(tp->sb);
			free(tp->rb);
			free(tp);
			return NULL;
		}
	}
	tp->so = so;
	tp->state = state;
	sys_getrandom(&tp->iss, sizeof(tp->iss));
	tp->snd_una = tp->snd_nxt = tp->snd_max = tp->iss;
	tp->sb_seq = tp->iss + 1;           /* the SYN comes first */
	tp->mss = MSS_DEFAULT;
	tp->rto = RTO_INIT;
	tp->ssthresh = 1u << 30;            /* (as large as can be: RFC 5681) */
	so->tcb = tp;
	return tp;
}

void tcp_free(struct socket *so)
{
	struct tcb *tp = so->tcb;
	if (!tp)
		return;
	for (struct tcb **pp = &ackq; *pp; pp = &(*pp)->ack_next) {
		if (*pp == tp) {
			*pp = tp->ack_next;
			break;
		}
	}
	struct ooo *o, *next;
	for (o = tp->ooo; o; o = next) {
		next = o->next;
		free(o);
	}
	free(tp->sb);
	free(tp->rb);
	free(tp);
	so->tcb = NULL;
}

/*
 * Make a ring of size bytes, holding len from head, twice as large (up
 * to RING_MAX), the data moved to its start.  False if it cannot grow.
 */
static bool ring_grow(uint8_t **ring, size_t *size, size_t *head, size_t len)
{
	size_t n = *size * 2;
	uint8_t *new;
	if (n > RING_MAX || !(new = malloc(n)))
		return false;
	size_t first = umin(len, *size - *head);
	memcpy(new, *ring + *head, first);
	memcpy(new + first, *ring, len - first);
	free(*ring);
	*ring = new;
	*size = n;
	*head = 0;
	return true;
}

/* Our MSS: what fits the interface towards the peer. */
static uint32_t our_mss(const struct socket *so)
{
	size_t ip = addr_is4(&so->faddr) ? sizeof(struct ip_hdr) : sizeof(struct ip6_hdr);
	return ip_mtu(&so->faddr, so_via(so)) - ip - sizeof(struct tcp_hdr);
}

/* Acknowledge at the end of the batch (unless data takes it along first). */
static void ack_later(struct tcb *tp)
{
	tp->ack_due = true;
	if (!tp->ack_queued) {
		tp->ack_queued = true;
		tp->ack_next = ackq;
		ackq = tp;
	}
}

void tcp_flush(void)
{
	struct tcb *tp;
	while ((tp = ackq)) {
		ackq = tp->ack_next;
		tp->ack_queued = false;
		if (tp->ack_due)
			tcp_output(tp, true);
	}
}

/* ---------------------------------------------------------------- output */

static uint32_t rcv_window(struct tcb *tp)
{
	uint32_t win = tp->rb_size - tp->rb_len;
	/* Never take back what we advertised. */
	if (SEQ_LT(tp->rcv_nxt + win, tp->rcv_adv))
		win = tp->rcv_adv - tp->rcv_nxt;
	return win;
}

/* One segment: len bytes from offset off of the send ring. */
static void tcp_send(struct tcb *tp, uint32_t seq, uint8_t flags, size_t off, size_t len)
{
	struct socket *so = tp->so;
	struct pkt *p = pkt_alloc();
	if (!p)
		return;
	if (len) {
		size_t start = (tp->sb_head + off) % tp->sb_size;
		size_t first = umin(len, tp->sb_size - start);
		uint8_t *d = pkt_push(p, len);
		memcpy(d, tp->sb + start, first);
		memcpy(d + first, tp->sb, len - first);
	}
	size_t optlen = 0;
	if (flags & TH_SYN) {
		/* Our window scale (if a SYN-ACK, only if the peer offered one). */
		if (tp->state == TCPS_SYN_SENT || tp->rcv_scale) {
			uint8_t *o = pkt_push(p, 4);
			o[0] = 1;       /* (no-op, to align it) */
			o[1] = 3;       /* window scale */
			o[2] = 3;
			o[3] = WSCALE;
			optlen += 4;
		}
		uint32_t mss = our_mss(so);
		uint8_t *o = pkt_push(p, 4);
		o[0] = 2;               /* maximum segment size */
		o[1] = 4;
		o[2] = mss >> 8;
		o[3] = mss;
		optlen += 4;
	}
	/*
	 * The window, scaled (never in a SYN), rounded down: unless that
	 * would take back some of what we advertised before, when up.
	 */
	uint32_t win = rcv_window(tp);
	uint8_t scale = flags & TH_SYN ? 0 : tp->rcv_scale;
	uint32_t field = umin(win >> scale, 65535);
	if (SEQ_LT(tp->rcv_nxt + (field << scale), tp->rcv_adv))
		field = umin((tp->rcv_adv - tp->rcv_nxt + (1u << scale) - 1) >> scale, 65535);
	struct tcp_hdr *th = pkt_push(p, sizeof(*th));
	*th = (struct tcp_hdr){ .sport = htons(so->lport), .dport = htons(so->fport),
				.seq = htonl(seq), .ack = htonl(flags & TH_ACK ? tp->rcv_nxt : 0),
				.off = (sizeof(*th) + optlen) / 4 << 4, .flags = flags,
				.win = htons(field) };
	th->sum = cksum_fold(cksum_add(cksum_pseudo(&so->laddr, &so->faddr, IPPROTO_TCP, p->len),
				       p->data, p->len));
	if (flags & TH_ACK) {
		if (SEQ_GT(tp->rcv_nxt + (field << scale), tp->rcv_adv))
			tp->rcv_adv = tp->rcv_nxt + (field << scale);
		tp->ack_due = false;
	}
	ip_output(p, &so->laddr, &so->faddr, IPPROTO_TCP, so_via(so));
}

/*
 * Send what may be sent now: data and a FIN, and with 'ack' an
 * acknowledgement on its own if it is due and nothing else goes.
 */
static void tcp_output(struct tcb *tp, bool ack)
{
	if (tp->state == TCPS_SYN_SENT || tp->state == TCPS_SYN_RECEIVED) {
		if (tp->snd_nxt == tp->iss) {
			tcp_send(tp, tp->iss, TH_SYN | (tp->state == TCPS_SYN_RECEIVED ? TH_ACK : 0),
				 0, 0);
			tp->snd_nxt = tp->snd_max = tp->iss + 1;
			if (!tp->rexmt_at)
				tp->rexmt_at = now_ms + tp->rto;
		}
		return;
	}
	if (tp->state == TCPS_LISTEN || tp->state == TCPS_CLOSED)
		return;

	for (;;) {
		uint32_t fin_seq = tp->sb_seq + tp->sb_len;
		bool fin_sent = tp->fin_queued && SEQ_GT(tp->snd_nxt, fin_seq);
		size_t off = fin_sent ? tp->sb_len : tp->snd_nxt - tp->sb_seq;
		size_t avail = tp->sb_len - off;
		uint32_t win = umin(tp->snd_wnd, tp->cwnd);
		int32_t usable = (int32_t)(tp->snd_una + win - tp->snd_nxt);
		size_t len = umin(avail, umin(usable > 0 ? usable : 0, tp->mss));

		if (tp->probe && avail && !len) {
			len = 1;                /* zero window probe */
			tp->probe = false;
		}
		bool fin = tp->fin_queued && !fin_sent && off + len == tp->sb_len;
		/* Nagle: hold back a small tail while data is unacknowledged. */
		if (len && len < tp->mss && off + len == tp->sb_len && !tp->so->nodelay &&
		    tp->snd_nxt != tp->snd_una && !fin)
			len = 0;
		if (!len && !fin && !(ack && tp->ack_due)) {
			/* Data waits for a window: make sure the timer probes it. */
			if (avail && !tp->rexmt_at)
				tp->rexmt_at = now_ms + tp->rto;
			break;
		}
		uint8_t flags = TH_ACK | (fin ? TH_FIN : 0) |
				(len && off + len == tp->sb_len ? TH_PUSH : 0);
		tcp_send(tp, tp->snd_nxt, flags, off, len);
		if (len && !tp->timing && tp->snd_nxt == tp->snd_max) {
			tp->timing = true;      /* time this one (never a retransmission) */
			tp->rtt_seq = tp->snd_nxt;
			tp->rtt_start = now_ms;
		}
		tp->snd_nxt += len + fin;
		if (SEQ_GT(tp->snd_nxt, tp->snd_max))
			tp->snd_max = tp->snd_nxt;
		if ((len || fin) && !tp->rexmt_at)
			tp->rexmt_at = now_ms + tp->rto;
		if (!len)
			break;
	}
}

/* A reset for a segment that has no connection. */
static void tcp_reset(const struct ip_rcv *rcv, const struct tcp_hdr *th, size_t plen)
{
	if ((th->flags & TH_RST) || rcv->multicast)
		return;
	struct pkt *p = pkt_alloc();
	if (!p)
		return;
	struct tcp_hdr *r = pkt_push(p, sizeof(*r));
	*r = (struct tcp_hdr){ .sport = th->dport, .dport = th->sport, .off = sizeof(*r) / 4 << 4 };
	if (th->flags & TH_ACK) {
		r->seq = th->ack;
		r->flags = TH_RST;
	} else {
		uint32_t len = plen + !!(th->flags & TH_SYN) + !!(th->flags & TH_FIN);
		r->ack = htonl(ntohl(th->seq) + len);
		r->flags = TH_RST | TH_ACK;
	}
	r->sum = cksum_fold(cksum_add(cksum_pseudo(&rcv->dst, &rcv->src, IPPROTO_TCP, p->len),
				      p->data, p->len));
	ip_output(p, &rcv->dst, &rcv->src, IPPROTO_TCP, rcv_via(rcv));
}

/* ---------------------------------------------------------- closing */

/* The connection is over; the socket goes too if nobody holds it. */
static void tcp_close(struct tcb *tp)
{
	struct socket *so = tp->so;
	tp->state = TCPS_CLOSED;
	tp->rexmt_at = tp->close_at = 0;
	if (so->closed) {
		so_free(so);
		return;
	}
	so_wakeup(so);
}

/* Give up on the connection with error err, telling the peer. */
static void tcp_drop(struct tcb *tp, int err)
{
	if (tp->state >= TCPS_SYN_RECEIVED && tp->state != TCPS_TIME_WAIT)
		tcp_send(tp, tp->snd_nxt, TH_RST | TH_ACK, 0, 0);
	tp->so->error = err;
	tcp_close(tp);
}

void tcp_icmp_error(struct socket *so, int err)
{
	if (so->tcb && so->tcb->state == TCPS_SYN_SENT)
		tcp_drop(so->tcb, err);         /* (later: let retransmission sort it out) */
}

/*
 * The path to the peer takes at most mtu bytes: send smaller segments,
 * and what is outstanding again at once (it was dropped, not lost to
 * congestion).
 */
void tcp_mtu(struct socket *so, size_t mtu)
{
	struct tcb *tp = so->tcb;
	size_t ip = addr_is4(&so->faddr) ? sizeof(struct ip_hdr) : sizeof(struct ip6_hdr);
	size_t least = addr_is4(&so->faddr) ? 576 : 1280;      /* what every path takes */

	if (!tp)
		return;
	if (mtu < least)
		mtu = least;
	uint32_t mss = mtu - ip - sizeof(struct tcp_hdr);
	if (mss >= tp->mss)
		return;
	tp->mss = mss;
	if (tp->state >= TCPS_ESTABLISHED && tp->snd_una != tp->snd_max) {
		tp->snd_nxt = tp->snd_una;
		tp->timing = false;
		tcp_output(tp, false);
	}
}

void tcp_usrclosed(struct socket *so)
{
	struct tcb *tp = so->tcb;
	if (!tp)
		return;
	switch (tp->state) {
	case TCPS_CLOSED:
	case TCPS_LISTEN:
	case TCPS_SYN_SENT:
		tcp_close(tp);
		break;
	case TCPS_SYN_RECEIVED:
		tcp_drop(tp, -ECONNABORTED);
		break;
	case TCPS_ESTABLISHED:
		tp->fin_queued = true;
		tp->state = TCPS_FIN_WAIT_1;
		tcp_output(tp, false);
		break;
	case TCPS_CLOSE_WAIT:
		tp->fin_queued = true;
		tp->state = TCPS_LAST_ACK;
		tcp_output(tp, false);
		break;
	}
}

void tcp_detach(struct socket *so)
{
	struct tcb *tp = so->tcb;
	if (!tp) {
		so_free(so);
		return;
	}
	/* Unread data, or a connection nobody accepted: abort (RFC 2525). */
	if (tp->rb_len || so->listener) {
		tcp_drop(tp, -ECONNABORTED);
		return;
	}
	if (tp->state == TCPS_FIN_WAIT_2)       /* (shut down for writing before) */
		tp->close_at = now_ms + FIN_WAIT_2_MS;
	else
		tcp_usrclosed(so);              /* (may free it) */
}

/* ------------------------------------------------------- user requests */

int tcp_connect(struct socket *so)
{
	struct tcb *tp = tcb_new(so, TCPS_SYN_SENT);
	if (!tp)
		return -ENOBUFS;
	tcp_output(tp, false);
	return 0;
}

int tcp_listen(struct socket *so)
{
	if (so->tcb)
		return 0;                       /* listening already: new backlog only */
	return tcb_new(so, TCPS_LISTEN) ? 0 : -ENOBUFS;
}

long tcp_read(struct socket *so, uint8_t *buf, size_t len, bool peek, bool waitall)
{
	struct tcb *tp = so->tcb;
	if (!tp)
		return so->error ? so->error : so->connected ? 0 : -ENOTCONN;
	if (tp->state == TCPS_SYN_SENT || tp->state == TCPS_SYN_RECEIVED)
		return -EAGAIN;
	bool more = !tp->fin_rcvd && tp->state != TCPS_CLOSED;
	if (tp->rb_len == 0) {
		if (more)
			return -EAGAIN;
		long err = so->error;
		so->error = 0;
		return err;                     /* 0 at the end */
	}
	if (waitall && more && tp->rb_len < len && len <= tp->rb_size)
		return -EAGAIN;
	size_t n = umin(tp->rb_len, len);
	if (buf) {
		size_t first = umin(n, tp->rb_size - tp->rb_head);
		memcpy(buf, tp->rb + tp->rb_head, first);
		memcpy(buf + first, tp->rb, n - first);
	}
	if (!peek) {
		tp->rb_head = (tp->rb_head + n) % tp->rb_size;
		tp->rb_len -= n;
		/* Tell the peer when the window has opened up by enough. */
		uint32_t open = tp->rb_size - tp->rb_len, adv = tp->rcv_adv - tp->rcv_nxt;
		if (tp->state <= TCPS_FIN_WAIT_2 && open >= adv + umin(2 * tp->mss, tp->rb_size / 2))
			ack_later(tp);
	}
	return n;
}

long tcp_write(struct socket *so, const uint8_t *data, size_t len, bool force)
{
	struct tcb *tp = so->tcb;
	if (so->error) {
		long err = so->error;
		so->error = 0;
		return err;
	}
	if (!tp || tp->state == TCPS_LISTEN)
		return so->connected ? -EPIPE : -ENOTCONN;
	if (tp->fin_queued || (tp->state != TCPS_SYN_SENT && tp->state != TCPS_SYN_RECEIVED &&
			       tp->state != TCPS_ESTABLISHED && tp->state != TCPS_CLOSE_WAIT))
		return -EPIPE;
	size_t room = tp->sb_size - tp->sb_len;
	/* The writer would wait for a ring the network could empty faster: grow it. */
	if (room < umin(len, SB_LOWAT) && tp->snd_wnd >= tp->sb_size && tp->cwnd >= tp->sb_size &&
	    ring_grow(&tp->sb, &tp->sb_size, &tp->sb_head, tp->sb_len))
		room = tp->sb_size - tp->sb_len;
	if (room == 0 || (room < umin(len, SB_LOWAT) && !force))
		return -EAGAIN;
	size_t n = umin(len, room);
	size_t tail = (tp->sb_head + tp->sb_len) % tp->sb_size;
	size_t first = umin(n, tp->sb_size - tail);
	memcpy(tp->sb + tail, data, first);
	memcpy(tp->sb, data + first, n - first);
	tp->sb_len += n;
	tcp_output(tp, false);
	return n;
}

/* -------------------------------------------------------------- timers */

static void rtt_sample(struct tcb *tp, uint32_t rtt)
{
	rtt = umax(rtt, 1);                     /* (0 would read as none yet) */
	if (!tp->srtt8) {
		tp->srtt8 = rtt * 8;
		tp->rttvar4 = rtt * 2;
	} else {
		int32_t delta = rtt - tp->srtt8 / 8;
		tp->srtt8 += delta;
		tp->rttvar4 += (delta < 0 ? -delta : delta) - tp->rttvar4 / 4;
	}
	tp->rto = umin(RTO_MAX, umax(RTO_MIN, tp->srtt8 / 8 + umax(TICK_MS, tp->rttvar4)));
}

static void timeout(struct tcb *tp)
{
	tp->rexmt_at = 0;
	bool syn = tp->state == TCPS_SYN_SENT || tp->state == TCPS_SYN_RECEIVED;
	bool zero_window = !syn && tp->snd_wnd == 0;

	if (!syn && tp->snd_una == tp->snd_max && !(zero_window && tp->sb_len))
		return;                         /* nothing outstanding */
	if (!zero_window && ++tp->retries > (syn ? SYN_RETRIES : MAX_RETRIES)) {
		tcp_drop(tp, -ETIMEDOUT);
		return;
	}
	/* Lost: start again from the oldest unacknowledged, slowly. */
	tp->rexmits++;
	uint32_t flight = tp->snd_max - tp->snd_una;
	tp->ssthresh = umax(flight / 2, 2 * tp->mss);
	tp->cwnd = tp->mss;
	tp->rto = umin(tp->rto * 2, RTO_MAX);
	tp->snd_nxt = tp->snd_una;
	tp->timing = false;
	tp->dupacks = 0;
	tp->probe = zero_window;
	tcp_output(tp, false);
	if (!tp->rexmt_at && tp->state != TCPS_CLOSED)
		tp->rexmt_at = now_ms + tp->rto;
}

void tcp_tick(void)
{
	for (int i = 0; i < MAX_SOCKETS; i++) {
		struct socket *so = sockets[i];
		struct tcb *tp = so ? so->tcb : NULL;
		if (!tp)
			continue;
		if (tp->close_at && tp->close_at <= now_ms)
			tcp_close(tp);
		else if (tp->rexmt_at && tp->rexmt_at <= now_ms)
			timeout(tp);
	}
}

/* -------------------------------------------------------------- input */

/* The options of a SYN: its MSS (or the default), and its window scale (-1: none). */
static uint32_t parse_syn(const uint8_t *opt, size_t len, int *scale)
{
	uint32_t mss = MSS_DEFAULT;
	*scale = -1;
	for (size_t i = 0; i < len;) {
		if (opt[i] == 0)
			break;
		if (opt[i] == 1) {
			i++;
			continue;
		}
		if (i + 1 >= len || opt[i + 1] < 2 || i + opt[i + 1] > len)
			break;
		if (opt[i] == 2 && opt[i + 1] == 4)
			mss = opt[i + 2] << 8 | opt[i + 3];
		else if (opt[i] == 3 && opt[i + 1] == 3)
			*scale = opt[i + 2] > 14 ? 14 : opt[i + 2];     /* (RFC 7323: at most 14) */
		i += opt[i + 1];
	}
	return mss;
}

/* The peer's SYN: its MSS, and window scaling if both of us offered it. */
static void syn_options(struct tcb *tp, const uint8_t *opt, size_t optlen)
{
	int scale;
	uint32_t peer = parse_syn(opt, optlen, &scale);
	if (scale >= 0) {
		tp->snd_scale = scale;
		tp->rcv_scale = WSCALE;
	} else {
		tp->snd_scale = tp->rcv_scale = 0;
	}
	tp->mss = umax(64, umin(peer, our_mss(tp->so)));
	tp->cwnd = umin(4 * tp->mss, umax(2 * tp->mss, 4380));     /* RFC 3390 */
}

/* Data in order: into the ring.  Returns the bytes taken. */
static size_t rb_append(struct tcb *tp, const uint8_t *data, size_t len)
{
	len = umin(len, tp->rb_size - tp->rb_len);
	size_t tail = (tp->rb_head + tp->rb_len) % tp->rb_size;
	size_t first = umin(len, tp->rb_size - tail);
	memcpy(tp->rb + tail, data, first);
	memcpy(tp->rb, data + first, len - first);
	tp->rb_len += len;
	tp->rcv_nxt += len;
	return len;
}

static void fin_received(struct tcb *tp)
{
	tp->rcv_nxt++;
	tp->fin_rcvd = true;
	switch (tp->state) {
	case TCPS_SYN_RECEIVED:
	case TCPS_ESTABLISHED:
		tp->state = TCPS_CLOSE_WAIT;
		break;
	case TCPS_FIN_WAIT_1:
		tp->state = tp->fin_acked ? TCPS_TIME_WAIT : TCPS_CLOSING;
		break;
	case TCPS_FIN_WAIT_2:
		tp->state = TCPS_TIME_WAIT;
		break;
	}
	if (tp->state == TCPS_TIME_WAIT) {
		tp->rexmt_at = 0;
		tp->close_at = now_ms + TIME_WAIT_MS;
	}
}

/*
 * Each round trip, whether the peer sent most of a ring's worth in it
 * while the reader kept up: if so, the window holds it back, and the
 * ring grows (when we scale windows, and have a round trip to go by).
 */
static void rcv_tune(struct tcb *tp)
{
	if (!tp->rcv_scale || !tp->srtt8)
		return;
	if (!tp->rcv_mark_at) {
		tp->rcv_mark = tp->rcv_nxt;
		tp->rcv_mark_at = now_ms;
		return;
	}
	if (now_ms - tp->rcv_mark_at < umax(tp->srtt8 / 8, 1))
		return;
	if (tp->rcv_nxt - tp->rcv_mark >= tp->rb_size / 4 * 3 && tp->rb_len < tp->rb_size / 2)
		ring_grow(&tp->rb, &tp->rb_size, &tp->rb_head, tp->rb_len);
	tp->rcv_mark = tp->rcv_nxt;
	tp->rcv_mark_at = now_ms;
}

/* Keep a segment that came early, in sequence order. */
static void ooo_insert(struct tcb *tp, uint32_t seq, const uint8_t *data, size_t len, bool fin)
{
	struct ooo **pp = &tp->ooo;
	while (*pp && SEQ_LT((*pp)->seq, seq))
		pp = &(*pp)->next;
	if ((*pp && (*pp)->seq == seq && (*pp)->len >= len) || tp->nooo >= OOO_MAX)
		return;                         /* have it already, or no room */
	struct ooo *o = malloc(sizeof(*o) + len);
	if (!o)
		return;
	o->seq = seq;
	o->len = len;
	o->fin = fin;
	memcpy(o->data, data, len);
	o->next = *pp;
	*pp = o;
	tp->nooo++;
}

/* Take what the early segments now continue. */
static void ooo_drain(struct tcb *tp)
{
	struct ooo *o;
	while ((o = tp->ooo) && SEQ_LEQ(o->seq, tp->rcv_nxt) && !tp->fin_rcvd) {
		uint32_t skip = tp->rcv_nxt - o->seq;
		if (skip < o->len) {
			size_t n = o->len - skip;
			if (rb_append(tp, o->data + skip, n) < n)
				break;                  /* no room yet: keep it */
		}
		if (o->fin && SEQ_GEQ(tp->rcv_nxt, o->seq + o->len))
			fin_received(tp);
		tp->ooo = o->next;
		tp->nooo--;
		free(o);
	}
}

/* A SYN for a listener: a new connection in SYN_RECEIVED. */
static void listen_input(struct socket *l, const struct ip_rcv *r, const struct tcp_hdr *th,
			 const uint8_t *opt, size_t optlen, size_t plen)
{
	if (th->flags & TH_RST)
		return;
	if (th->flags & TH_ACK) {
		tcp_reset(r, th, plen);
		return;
	}
	if (!(th->flags & TH_SYN) || l->pending >= l->backlog || r->multicast)
		return;
	/* (Charged to the listener's maker, who will have it.) */
	if (so_share_full(l->charged, l->exempt))
		return;
	struct socket *c = so_alloc(SOCK_STREAM, IPPROTO_TCP, l->family);
	if (!c)
		return;
	c->charged = l->charged;
	c->exempt = l->exempt;
	c->v6only = l->v6only;
	c->laddr = r->dst;
	c->lport = l->lport;
	c->faddr = r->src;
	c->scope = rcv_via(r) ? if_index(r->ifp) : 0;
	c->fport = ntohs(th->sport);
	c->bound = c->connected = true;
	c->closed = true;                       /* until accepted */
	c->nodelay = l->nodelay;
	c->uid = l->uid;
	struct tcb *tp = tcb_new(c, TCPS_SYN_RECEIVED);
	if (!tp) {
		so_free(c);
		return;
	}
	c->listener = l;
	l->pending++;
	tp->irs = ntohl(th->seq);
	tp->rcv_nxt = tp->irs + 1;
	tp->rcv_adv = tp->rcv_nxt;              /* nothing advertised yet */
	tp->snd_wnd = ntohs(th->win);
	syn_options(tp, opt, optlen);
	tcp_output(tp, false);                  /* SYN, ACK */
}

/* The answer to our SYN. */
static void syn_sent_input(struct tcb *tp, const struct tcp_hdr *th, const uint8_t *opt,
			   size_t optlen)
{
	uint32_t seq = ntohl(th->seq), ack = ntohl(th->ack);
	bool ack_ok = (th->flags & TH_ACK) && SEQ_GT(ack, tp->iss) && SEQ_LEQ(ack, tp->snd_max);

	if ((th->flags & TH_ACK) && !ack_ok)
		return;                         /* (an old one) */
	if (th->flags & TH_RST) {
		if (ack_ok)
			tcp_drop(tp, -ECONNREFUSED);
		return;
	}
	if (!(th->flags & TH_SYN) || !ack_ok)
		return;                         /* (no simultaneous open) */
	tp->irs = seq;
	tp->rcv_nxt = seq + 1;
	tp->rcv_adv = tp->rcv_nxt;
	tp->snd_una = ack;
	tp->snd_wnd = ntohs(th->win);
	tp->snd_wl1 = seq;
	tp->snd_wl2 = ack;
	syn_options(tp, opt, optlen);
	if (tp->retries == 0)
		rtt_sample(tp, now_ms - (tp->rexmt_at - tp->rto));
	tp->retries = 0;
	tp->rexmt_at = 0;
	tp->state = TCPS_ESTABLISHED;
	ack_later(tp);
	tcp_output(tp, false);                  /* anything written meanwhile */
	so_wakeup(tp->so);
}

/* The acknowledgement field of a segment; false to drop the segment. */
static bool ack_input(struct tcb *tp, uint32_t seq, uint32_t ack, uint32_t win, size_t plen,
		      uint8_t flags)
{
	if (SEQ_GT(ack, tp->snd_max)) {
		ack_later(tp);                  /* acknowledges what we never sent */
		return false;
	}
	if (SEQ_LT(ack, tp->snd_una)) {
		/* old: nothing new */
	} else if (ack == tp->snd_una) {
		if (plen == 0 && !(flags & TH_FIN) && win == tp->snd_wnd &&
		    tp->snd_max != tp->snd_una) {
			if (++tp->dupacks == 3) {
				/* Fast retransmit: the segment after this is lost. */
				tp->rexmits++;
				uint32_t flight = tp->snd_max - tp->snd_una;
				tp->ssthresh = umax(flight / 2, 2 * tp->mss);
				uint32_t nxt = tp->snd_nxt;
				tp->snd_nxt = tp->snd_una;
				tp->cwnd = tp->mss;
				tp->timing = false;
				tcp_output(tp, false);
				tp->snd_nxt = SEQ_GT(nxt, tp->snd_nxt) ? nxt : tp->snd_nxt;
				tp->cwnd = tp->ssthresh + 3 * tp->mss;
				tp->rexmt_at = now_ms + tp->rto;
			} else if (tp->dupacks > 3) {
				tp->cwnd += tp->mss;    /* each one means a segment has left */
				tcp_output(tp, false);
			}
		} else {
			tp->dupacks = 0;
		}
	} else {
		uint32_t acked = ack - tp->snd_una;
		/*
		 * The congestion window grows by the bytes acknowledged
		 * (RFC 3465), not by acknowledgements: an inet peer
		 * acknowledges each batch of frames once, so one may cover
		 * many segments.  In slow start, by what it covers (RFC
		 * 3465's limit of two segments an ACK would undo that);
		 * after, by a segment for each window's worth.
		 */
		if (tp->dupacks >= 3) {
			tp->cwnd = tp->ssthresh;        /* recovered */
		} else if (tp->cwnd < tp->ssthresh) {
			tp->cwnd += acked;
		} else if ((tp->ca_acked += acked) >= tp->cwnd) {
			tp->ca_acked -= tp->cwnd;
			tp->cwnd += tp->mss;
		}
		tp->cwnd = umin(tp->cwnd, 1u << 30);
		tp->dupacks = 0;
		if (tp->timing && SEQ_GT(ack, tp->rtt_seq)) {
			rtt_sample(tp, now_ms - tp->rtt_start);
			tp->timing = false;
		}
		tp->retries = 0;
		/* Take the acknowledged data out of the ring; a FIN counts one more. */
		size_t data = umin(acked, tp->sb_len);
		if (SEQ_LT(tp->snd_una, tp->sb_seq))
			data = umin(data, acked - (tp->sb_seq - tp->snd_una));
		tp->sb_head = (tp->sb_head + data) % tp->sb_size;
		tp->sb_len -= data;
		tp->sb_seq += data;
		if (tp->fin_queued && SEQ_GT(ack, tp->sb_seq + tp->sb_len))
			tp->fin_acked = true;
		tp->snd_una = ack;
		if (SEQ_LT(tp->snd_nxt, tp->snd_una))
			tp->snd_nxt = tp->snd_una;
		tp->rexmt_at = tp->snd_una == tp->snd_max ? 0 : now_ms + tp->rto;
	}
	/* The window, from the newest segment. */
	if (SEQ_LT(tp->snd_wl1, seq) || (tp->snd_wl1 == seq && SEQ_LEQ(tp->snd_wl2, ack))) {
		tp->snd_wnd = win;
		tp->snd_wl1 = seq;
		tp->snd_wl2 = ack;
	}
	return true;
}

static struct socket *lookup(const struct ip_rcv *r, uint16_t sport, uint16_t dport)
{
	struct socket *listener = NULL;
	for (int i = 0; i < MAX_SOCKETS; i++) {
		struct socket *so = sockets[i];
		if (!so || !so->tcb || so->lport != dport)
			continue;
		int st = so->tcb->state;
		if (st == TCPS_LISTEN) {
			if (so_family_ok(so, &r->dst) &&
			    (addr_unspec(&so->laddr) || addr_eq(&so->laddr, &r->dst)))
				listener = so;
		} else if (st != TCPS_CLOSED && so->fport == sport && addr_eq(&so->faddr, &r->src) &&
			   addr_eq(&so->laddr, &r->dst)) {
			return so;
		}
	}
	return listener;
}

void tcp_input(const struct ip_rcv *ip, uint8_t *data, size_t len)
{
	struct tcp_hdr *th = (struct tcp_hdr *)data;
	size_t hl;

	if (len < sizeof(*th) || (hl = (th->off >> 4) * 4) < sizeof(*th) || hl > len)
		return;
	if (cksum_fold(cksum_add(cksum_pseudo(&ip->src, &ip->dst, IPPROTO_TCP, len), data, len)))
		return;
	const uint8_t *opt = data + sizeof(*th);
	size_t optlen = hl - sizeof(*th);
	uint8_t *payload = data + hl;
	size_t plen = len - hl;
	uint32_t seq = ntohl(th->seq), ack = ntohl(th->ack), win;
	uint8_t flags = th->flags;

	struct socket *so = lookup(ip, ntohs(th->sport), ntohs(th->dport));
	if (!so) {
		tcp_reset(ip, th, plen);
		return;
	}
	struct tcb *tp = so->tcb;
	tp->heard_at = now_ms;
	win = ntohs(th->win) << (flags & TH_SYN ? 0 : tp->snd_scale);
	if (tp->state == TCPS_LISTEN) {
		listen_input(so, ip, th, opt, optlen, plen);
		return;
	}
	if (tp->state == TCPS_SYN_SENT) {
		syn_sent_input(tp, th, opt, optlen);
		return;
	}
	if (tp->state == TCPS_TIME_WAIT && (flags & TH_SYN) && !(flags & TH_ACK) &&
	    SEQ_GT(seq, tp->rcv_nxt)) {
		/* A new connection with the same ports: the old one may go. */
		tcp_close(tp);
		if ((so = lookup(ip, ntohs(th->sport), ntohs(th->dport))) &&
		    so->tcb->state == TCPS_LISTEN)
			listen_input(so, ip, th, opt, optlen, plen);
		return;
	}

	/* Trim the segment to the window. */
	bool fin = flags & TH_FIN;
	uint32_t rwnd = tp->rb_size - tp->rb_len;
	int32_t dup = tp->rcv_nxt - seq;
	if (flags & TH_SYN) {
		ack_later(tp);                  /* a SYN now is old, or an attack */
		return;
	}
	if (dup > 0) {
		if ((size_t)dup >= plen + fin) {
			/* All of it seen before (a retransmission): acknowledge again. */
			if (plen || fin)
				ack_later(tp);
			if (!(flags & TH_ACK) || (flags & TH_RST))
				return;
			plen = 0;
			fin = false;
		} else {
			payload += dup;
			plen -= dup;
			seq += dup;
		}
	}
	if (SEQ_GT(seq + plen, tp->rcv_nxt + rwnd)) {
		size_t excess = umin(plen, (seq + plen) - (tp->rcv_nxt + rwnd));
		plen -= excess;
		fin = false;
		ack_later(tp);                  /* (e.g. a probe of our zero window) */
	}

	if (flags & TH_RST) {
		if (seq != tp->rcv_nxt && !(SEQ_GT(seq, tp->rcv_nxt) && SEQ_LT(seq, tp->rcv_nxt + rwnd)))
			return;
		if (so->listener) {
			so_free(so);            /* never accepted: just forget it */
			return;
		}
		so->error = tp->state == TCPS_CLOSE_WAIT || tp->state >= TCPS_CLOSING ? 0 : -ECONNRESET;
		tcp_close(tp);
		return;
	}
	if (!(flags & TH_ACK))
		return;

	if (tp->state == TCPS_SYN_RECEIVED) {
		if (!SEQ_GT(ack, tp->snd_una) || SEQ_GT(ack, tp->snd_max)) {
			tcp_reset(ip, th, plen);
			return;
		}
		tp->state = TCPS_ESTABLISHED;
		tp->snd_una = tp->iss + 1;
		tp->snd_wnd = win;
		tp->snd_wl1 = seq;
		tp->snd_wl2 = ack;
		if (tp->retries == 0 && tp->rexmt_at)
			rtt_sample(tp, now_ms - (tp->rexmt_at - tp->rto));     /* (our SYN, ACK's) */
		tp->retries = 0;
		tp->rexmt_at = 0;
		struct socket *l = so->listener;
		if (l) {
			so->accq_next = NULL;
			*l->accq_tail = so;
			l->accq_tail = &so->accq_next;
			so_wakeup(l);
		}
	}

	uint32_t old_una = tp->snd_una;
	if (!ack_input(tp, seq, ack, win, plen, flags))
		return;
	if (tp->fin_acked) {
		switch (tp->state) {
		case TCPS_FIN_WAIT_1:
			tp->state = TCPS_FIN_WAIT_2;
			if (so->closed)
				tp->close_at = now_ms + FIN_WAIT_2_MS;
			break;
		case TCPS_CLOSING:
			tp->state = TCPS_TIME_WAIT;
			tp->close_at = now_ms + TIME_WAIT_MS;
			break;
		case TCPS_LAST_ACK:
			tcp_close(tp);
			return;
		}
	}
	if (tp->state == TCPS_TIME_WAIT && (plen || fin)) {
		ack_later(tp);                  /* the peer did not hear our last ACK */
		tp->close_at = now_ms + TIME_WAIT_MS;
		return;
	}

	bool readable = false;
	bool receiving = tp->state == TCPS_ESTABLISHED || tp->state == TCPS_FIN_WAIT_1 ||
			 tp->state == TCPS_FIN_WAIT_2;
	if (plen && receiving) {
		if (orphan(so)) {
			tcp_drop(tp, -ECONNABORTED);    /* nobody will read it */
			return;
		}
		if (seq == tp->rcv_nxt) {
			rb_append(tp, payload, plen);
			ooo_drain(tp);
			rcv_tune(tp);
			ack_later(tp);
			readable = true;
		} else {
			ooo_insert(tp, seq, payload, plen, fin);
			ack_later(tp);
			tcp_output(tp, true);   /* acknowledge at once: a duplicate ACK */
			fin = false;
		}
	}
	if (fin && receiving && seq + plen == tp->rcv_nxt && !tp->fin_rcvd) {
		fin_received(tp);
		ack_later(tp);
		readable = true;
	} else if (fin && tp->state == TCPS_CLOSE_WAIT) {
		ack_later(tp);                  /* their FIN again */
	}

	if (tp->snd_una != old_una || readable || tp->snd_wnd)
		tcp_output(tp, false);
	if (tp->state == TCPS_CLOSED)
		return;
	so_wakeup(so);
}
