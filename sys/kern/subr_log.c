/*
 * The kernel's message buffer (see <sys/klog.h>): a ring of records,
 * the system calls that write and read it, and the log handle.
 *
 * The records are kept one after another in a ring of bytes, each
 * padded to KLOG_ALIGN; one may wrap around the end.  klog_head and
 * klog_tail count bytes ever written, so a record's place is its count
 * modulo the size.  A new record that does not fit pushes the oldest
 * out.  klog_lock, a spinlock taken with interrupts off, guards it all:
 * printf may be called from anywhere, interrupt handlers included.
 */
#include <sys/cons.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/klog.h>
#include <sys/kobj.h>
#include <sys/machdep.h>
#include <sys/proc.h>
#include <sys/spinlock.h>
#include <sys/sysproto.h>
#include <sys/systm.h>
#include <sys/ucred.h>
#include <vm/vm_map.h>
#include <machine/frame.h>
#include <lib/libkern/libkern.h>

#define MAX_WATCHERS    4               /* endpoints told of new records */
#define WRITE_MAX       1024            /* bytes taken by one klog_write */
#define RATE_NS         (1000000000ull / KLOG_RATE)

static char klog[CONFIG_KERNEL_LOG_SIZE] __aligned(KLOG_ALIGN);
static uint64_t klog_head;              /* bytes ever written */
static uint64_t klog_tail;              /* where the oldest record starts */
static uint64_t klog_seq;               /* the next record's number */
static int console_level = CONFIG_CONSOLE_LEVEL; /* the consoles show records this urgent */
static bool unseen;                     /* records the watchers have not been told of */
static spinlock_t lock = SPINLOCK_INIT;

static char kline[KLOG_TEXT_MAX];       /* the kernel's line, so far */
static size_t kline_len;
static int kernel_level = LOG_INFO;     /* printf's lines' */
static int kline_level = -1;            /* log's, for this line; else printf's */

static struct {
	struct kobj *ep;                /* (a reference) NULL: free */
	uint64_t bits;
} watchers[MAX_WATCHERS];

/* The log handles' object: there is one, never freed (the kernel's reference). */
static struct kobj log_obj = { .ko_type = KOBJ_LOG, .ko_refs = 1 };

unsigned long klog_lock(void)
{
	unsigned long flags = irq_save();
	spin_lock(&lock);
	return flags;
}

void klog_unlock(unsigned long flags)
{
	spin_unlock(&lock);
	irq_restore(flags);
}

void klog_lock_reset(void)
{
	lock = (spinlock_t)SPINLOCK_INIT;
}

/* --------------------------------------------------------- the ring */

static void ring_put(uint64_t at, const void *src, size_t n)
{
	size_t off = at % sizeof(klog), first = MIN(n, sizeof(klog) - off);
	memcpy(klog + off, src, first);
	memcpy(klog, (const char *)src + first, n - first);
}

static void ring_get(uint64_t at, void *dst, size_t n)
{
	size_t off = at % sizeof(klog), first = MIN(n, sizeof(klog) - off);
	memcpy(dst, klog + off, first);
	memcpy((char *)dst + first, klog, n - first);
}

static void get_header(uint64_t at, struct klog_rec *r)
{
	ring_get(at, r, sizeof(*r));
}

/*
 * Add a record (under the lock), pushing out the oldest to make room,
 * and show it on the consoles if it is urgent enough.
 */
static void add(int pid, const char *name, int pri, const char *text, size_t len)
{
	struct klog_rec r = { .seq = klog_seq++, .time = nanouptime(), .pid = pid,
			      .len = MIN(len, KLOG_TEXT_MAX), .pri = pri };
	uint64_t size = KLOG_REC_SIZE(r.len);

	strlcpy(r.name, name, sizeof(r.name));
	while (klog_head + size - klog_tail > sizeof(klog)) {
		struct klog_rec old;
		get_header(klog_tail, &old);
		klog_tail += KLOG_REC_SIZE(old.len);
	}
	ring_put(klog_head, &r, sizeof(r));
	ring_put(klog_head + sizeof(r), text, r.len);
	klog_head += size;
	unseen = true;

	/* (A panic is shown, whatever the level.) */
	if (KLOG_LEVEL(pri) <= console_level || panicking) {
		console_write(text, r.len);
		console_write("\n", 1);
	}
}

void klog_putc(char c)
{
	if (c != '\n')
		kline[kline_len++] = c;
	if (c == '\n' || kline_len == sizeof(kline)) {
		int level = kline_level >= 0 ? kline_level : kernel_level;
		add(0, "kernel", LOG_KERN | level, kline, kline_len);
		kline_len = 0;
		if (c == '\n')
			kline_level = -1;
	}
}

void klog_line_level(int level)
{
	kline_level = level & 7;
}

void klog_kernel_level(int level)
{
	kernel_level = level & 7;
}

/* The records a console registered now should show (under the lock). */
/* The next record's number.  (Under klog_lock.) */
uint64_t klog_next_seq(void)
{
	return klog_seq;
}

void klog_replay(void (*write)(void *arg, const char *buf, size_t len), void *arg)
{
	char text[KLOG_TEXT_MAX];
	struct klog_rec r;

	for (uint64_t at = klog_tail; at < klog_head; at += KLOG_REC_SIZE(r.len)) {
		get_header(at, &r);
		if (KLOG_LEVEL(r.pri) > console_level)
			continue;
		ring_get(at + sizeof(r), text, r.len);
		write(arg, text, r.len);
		write(arg, "\n", 1);
	}
}

/*
 * Copy whole records numbered *seq or later (from the oldest kept, if
 * that one is gone) into buf, as many as fit in size; *seq becomes the
 * number after the last.  Returns the bytes copied.
 */
static size_t read_records(char *buf, size_t size, uint64_t *seq)
{
	struct klog_rec r;
	size_t n = 0;
	uint64_t at = klog_tail;

	for (; at < klog_head; at += KLOG_REC_SIZE(r.len)) {
		get_header(at, &r);
		if (r.seq >= *seq)
			break;
	}
	for (; at < klog_head; at += KLOG_REC_SIZE(r.len)) {
		get_header(at, &r);
		if (n + KLOG_REC_SIZE(r.len) > size)
			break;
		ring_get(at, buf + n, KLOG_REC_SIZE(r.len));
		n += KLOG_REC_SIZE(r.len);
		*seq = r.seq + 1;
	}
	return n;
}

/* ------------------------------------------------------- the readers */

static void unwatch(int i)
{
	kobj_unref(watchers[i].ep);
	watchers[i].ep = NULL;
}

/*
 * The clock, on CPU 0, under the kernel lock: tell the watchers of
 * records added since.  (Not done as they are added: printf runs in
 * places, under locks, where an endpoint cannot be touched.)
 */
void klog_tick(void)
{
	if (!__atomic_exchange_n(&unseen, false, __ATOMIC_RELAXED))
		return;
	for (int i = 0; i < MAX_WATCHERS; i++) {
		if (!watchers[i].ep)
			continue;
		if (ipc_endpoint_alive(watchers[i].ep))
			ipc_notify_obj(watchers[i].ep, watchers[i].bits);
		else
			unwatch(i);
	}
}

/* ------------------------------------------------------ system calls */

void klog_give(struct proc *p)
{
	if (handle_install(p, &log_obj, 0) != KLOG_HANDLE_INIT)
		panic("cannot give init its log handle");
}

/*
 * May p write a line now?  KLOG_RATE a second, after a burst of
 * KLOG_BURST: p_klog_tat is when it would have written them all, at
 * that rate (the "generic cell rate algorithm"), and a line is allowed
 * while that is less than the burst ahead of now.
 */
static bool rate_ok(struct proc *p, uint64_t now)
{
	uint64_t tat = MAX(p->p_klog_tat, now);
	if (tat - now > (KLOG_BURST - 1) * RATE_NS)
		return false;
	p->p_klog_tat = tat + RATE_NS;
	return true;
}

/* One of p's lines (under the lock); dropped if it writes too many. */
static void add_line(struct proc *p, int pri, const char *text, size_t len)
{
	if (!rate_ok(p, nanouptime())) {
		p->p_klog_dropped++;
		return;
	}
	if (p->p_klog_dropped) {
		char note[64];
		int n = snprintf(note, sizeof(note), "(%u lines not logged: too many)",
				 p->p_klog_dropped);
		add(p->p_pid, p->p_name, (pri & ~7) | LOG_WARNING, note, n);
		p->p_klog_dropped = 0;
	}
	add(p->p_pid, p->p_name, pri, text, len);
}

/*
 * (log handle, pri, buf, len) -> bytes taken: a record for each line,
 * the last whether or not a newline ends it.  At most WRITE_MAX bytes
 * are taken, ending at a newline if there is one.
 */
long sys_klog_write(struct trap_frame *f)
{
	char buf[WRITE_MAX];
	unsigned pri = frame_arg(f, 1);
	size_t len = MIN(frame_arg(f, 3), sizeof(buf));
	struct proc *p = curproc;

	if (!handle_get(p, frame_arg(f, 0), KOBJ_LOG, NULL))
		return -EPERM;
	if (pri >= KLOG_PRI_MAX)
		return -EINVAL;
	if (copyin((const void *)frame_arg(f, 2), buf, len))
		return -EFAULT;
	if (len < frame_arg(f, 3))      /* (the rest of a line cut here comes next) */
		for (size_t n = len; n > 0; n--)
			if (buf[n - 1] == '\n') {
				len = n;
				break;
			}

	unsigned long flags = klog_lock();
	for (size_t start = 0, i = 0; i < len; start = i) {
		while (i < len && buf[i] != '\n' && i - start < KLOG_TEXT_MAX)
			i++;
		add_line(p, pri, buf + start, i - start);
		if (i < len && buf[i] == '\n')
			i++;
	}
	klog_unlock(flags);
	return len;
}

/* (buf, len, uint64_t *seq) -> bytes: records from *seq on (read_records). */
long sys_klog_read(struct trap_frame *f)
{
	static char buf[CONFIG_KERNEL_LOG_SIZE];        /* (under the kernel lock) */
	uint64_t seq, *useq = (uint64_t *)frame_arg(f, 2);

	if (copyin(useq, &seq, sizeof(seq)))
		return -EFAULT;
	unsigned long flags = klog_lock();
	size_t n = read_records(buf, MIN(frame_arg(f, 1), sizeof(buf)), &seq);
	klog_unlock(flags);
	if (copyout(buf, (void *)frame_arg(f, 0), n) || copyout(&seq, useq, sizeof(seq)))
		return -EFAULT;
	return n;
}

/*
 * (endpoint, bits): notify it with bits when there are new records;
 * bits 0 stops that.  Root's alone: there are only MAX_WATCHERS.
 */
long sys_klog_watch(struct trap_frame *f)
{
	struct kobj *ep = handle_get(curproc, frame_arg(f, 0), KOBJ_ENDPOINT, NULL);
	uint64_t bits = frame_arg(f, 1);
	int i, free = -1;

	if (!cred_is_root(&curproc->p_cred))
		return -EPERM;
	if (!ep)
		return -EBADF;
	for (i = 0; i < MAX_WATCHERS; i++) {
		if (watchers[i].ep && !ipc_endpoint_alive(watchers[i].ep))
			unwatch(i);
		if (watchers[i].ep == ep)
			break;
		if (!watchers[i].ep && free < 0)
			free = i;
	}
	if (i < MAX_WATCHERS) {
		if (bits)
			watchers[i].bits = bits;
		else
			unwatch(i);
		return 0;
	}
	if (!bits)
		return 0;
	if (free < 0)
		return -ENOSPC;
	kobj_ref(ep);
	watchers[free].ep = ep;
	watchers[free].bits = bits;
	return 0;
}

/* (level, or -1) -> the consoles' level before: set it (root alone), or ask. */
long sys_klog_level(struct trap_frame *f)
{
	long level = frame_arg(f, 0), old = console_level;

	if (level < 0)
		return old;
	if (level > LOG_DEBUG)
		return -EINVAL;
	if (!cred_is_root(&curproc->p_cred))
		return -EPERM;
	console_level = level;
	return old;
}
