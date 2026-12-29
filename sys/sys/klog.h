/*
 * The kernel's message buffer: the system's log until syslogd has it.
 *
 * The buffer is a ring of records, one line each: the kernel's own
 * (printf), and those of the processes holding a log handle, the
 * system's servers and drivers, which init gives one.  Writing one
 * (klog_write) never waits and needs no server, so a driver can log
 * from its first instruction, and vfs in the middle of a request; the
 * kernel adds the time, and the writer's process id and name, which it
 * cannot choose.  Programs without a handle log through /dev/log
 * instead (syslog(3)).
 *
 * Readers (klog_read) take records after the last they had, by number:
 * syslogd, which writes them to the files /etc/syslog.conf names, the
 * console, and dmesg.  The oldest records go to make room, so a reader
 * that finds the first record it is given numbered later than it asked
 * knows how many it missed.  klog_watch has an endpoint notified when
 * there are new ones (on the next clock tick).
 *
 * The kernel's consoles (the serial port; the screen until the console
 * server has it) show the records at the console level or more urgent,
 * as the console server shows them on its first terminal.
 *
 * A process writes at most KLOG_RATE lines a second, after a burst of
 * KLOG_BURST: one in a loop cannot push everyone else's records out.
 * What is dropped is counted, in a record of its own when it may write
 * again.
 */
#ifndef _SYS_KLOG_H_
#define _SYS_KLOG_H_

#include <stdint.h>

/*
 * A record, as klog_read gives them, one after another: the header,
 * then len bytes of text (no newline, no NUL), padded to KLOG_ALIGN.
 */
struct klog_rec {
	uint64_t seq;           /* its number: one more than the one before */
	uint64_t time;          /* when: ns since boot */
	int32_t pid;            /* who wrote it: 0 the kernel */
	uint16_t len;           /* of the text */
	uint8_t pri;            /* as syslog(3)'s: facility | level */
	uint8_t reserved;
	char name[16];          /* the writer's process name, NUL-terminated */
	char text[];
};

#define KLOG_ALIGN      8
#define KLOG_REC_SIZE(len) \
	((sizeof(struct klog_rec) + (len) + KLOG_ALIGN - 1) & ~(uint64_t)(KLOG_ALIGN - 1))
#define KLOG_NEXT(r)    ((const struct klog_rec *)((const char *)(r) + KLOG_REC_SIZE((r)->len)))

#define KLOG_TEXT_MAX   256     /* a longer line is cut into records this long */
#define KLOG_LEVEL(pri) ((pri) & 7)
#define KLOG_PRI_MAX    (24 << 3)       /* facilities 0..23, as syslog(3)'s */
#define KLOG_RATE       50      /* lines a second a process may write ... */
#define KLOG_BURST      200     /* ... after this many at once */

/* The log handle the kernel gives init, which hands out copies. */
#define KLOG_HANDLE_INIT 5

/*
 * console_release(what): the console server has the screen, or the
 * serial port, and the kernel stops writing there (but for a panic).
 * It returns the next record's number: the server shows those from
 * there on, so that each is written once, by one writer.
 */
#define CONSOLE_SCREEN  1
#define CONSOLE_SERIAL  2

#ifdef _KERNEL
#include <sys/types.h>

struct proc;
void klog_give(struct proc *p);         /* init's log handle */
void klog_tick(void);                   /* (the clock, on CPU 0) tell the readers */

/*
 * For printf (subr_prf.c), under klog_lock: a character of the kernel's
 * line, a record when it ends; and the records a new console shows.
 */
unsigned long klog_lock(void);          /* (interrupts off: returns how they were) */
void klog_unlock(unsigned long flags);
void klog_lock_reset(void);             /* (panic: whoever had it has stopped) */
void klog_putc(char c);
void klog_line_level(int level);        /* (log's: the line's level, until its end) */
uint64_t klog_next_seq(void);
void klog_replay(void (*write)(void *arg, const char *buf, size_t len), void *arg);
#endif

#endif
