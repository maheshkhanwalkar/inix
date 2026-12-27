/*
 * syslog(3), from musl's src/misc/syslog.c, with Inix's second way to
 * the system's log.  A process holding a log handle (the system's
 * servers and drivers, which init gives one; <inix/sys/klog.h>) writes
 * to the kernel's message buffer, which never waits and needs no
 * server: they log while syslogd, the local socket server or the file
 * systems are not there, or are themselves the ones logging.  Others
 * send to syslogd's socket, /dev/log, as on Linux.
 *
 * In the kernel's buffer the kernel keeps the time and the process id,
 * so a line is "ident: message" alone; the ident is the program's name
 * if openlog gave none.
 */
#include <stdarg.h>
#include <sys/socket.h>
#include <stdio.h>
#include <unistd.h>
#include <syslog.h>
#include <time.h>
#include <signal.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <fcntl.h>
#include <inix/sys.h>
#include "lock.h"
#include "fork_impl.h"
#include "locale_impl.h"
#include "../../syscall/fd.h"

static volatile int lock[1];
static char log_ident[32];
static int log_opt;
static int log_facility = LOG_USER;
static int log_mask = 0xff;
static int log_fd = -1;
volatile int *const __syslog_lockptr = lock;

extern char *__progname;

int setlogmask(int maskpri)
{
	LOCK(lock);
	int ret = log_mask;
	if (maskpri) log_mask = maskpri;
	UNLOCK(lock);
	return ret;
}

static const struct {
	short sun_family;
	char sun_path[9];
} log_addr = {
	AF_UNIX,
	"/dev/log"
};

void closelog(void)
{
	int cs;
	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cs);
	LOCK(lock);
	close(log_fd);
	log_fd = -1;
	UNLOCK(lock);
	pthread_setcancelstate(cs, 0);
}

static void __openlog()
{
	if (__log_handle) return;       /* (the kernel's buffer: nothing to open) */
	log_fd = socket(AF_UNIX, SOCK_DGRAM|SOCK_CLOEXEC, 0);
	if (log_fd >= 0) connect(log_fd, (void *)&log_addr, sizeof log_addr);
}

void openlog(const char *ident, int opt, int facility)
{
	int cs;
	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cs);
	LOCK(lock);

	if (ident) {
		size_t n = strnlen(ident, sizeof log_ident - 1);
		memcpy(log_ident, ident, n);
		log_ident[n] = 0;
	} else {
		log_ident[0] = 0;
	}
	log_opt = opt;
	log_facility = facility;

	if ((opt & LOG_NDELAY) && log_fd<0) __openlog();

	UNLOCK(lock);
	pthread_setcancelstate(cs, 0);
}

static int is_lost_conn(int e)
{
	return e==ECONNREFUSED || e==ECONNRESET || e==ENOTCONN || e==EPIPE;
}

/* To the kernel's message buffer; false if it would not have it. */
static int to_kernel(int priority, const char *message, va_list ap)
{
	char buf[1024];
	int errno_save = errno;
	int l = snprintf(buf, sizeof buf, "%s: ", log_ident[0] ? log_ident : __progname);
	errno = errno_save;
	int l2 = vsnprintf(buf+l, sizeof buf - l, message, ap);
	if (l2 < 0) return 1;
	l = l2 >= (int)sizeof buf - l ? (int)sizeof buf - 1 : l + l2;
	for (int done = 0, r; done < l; done += r)
		if ((r = sys_klog_write(__log_handle, priority, buf+done, l-done)) <= 0)
			return 0;
	if (log_opt & LOG_PERROR) dprintf(2, "%.*s\n", l, buf);
	return 1;
}

static void _vsyslog(int priority, const char *message, va_list ap)
{
	char timebuf[16];
	time_t now;
	struct tm tm;
	char buf[1024];
	int errno_save = errno;
	int pid;
	int l, l2;
	int hlen;
	int fd;

	if (!(priority & LOG_FACMASK)) priority |= log_facility;

	if (__log_handle) {
		va_list ap2;
		va_copy(ap2, ap);
		int done = to_kernel(priority, message, ap2);
		va_end(ap2);
		if (done) return;
		errno = errno_save;
	}

	if (log_fd < 0) __openlog();

	now = time(NULL);
	gmtime_r(&now, &tm);
	strftime_l(timebuf, sizeof timebuf, "%b %e %T", &tm, C_LOCALE);

	pid = (log_opt & LOG_PID) ? getpid() : 0;
	l = snprintf(buf, sizeof buf, "<%d>%s %n%s%s%.0d%s: ",
		priority, timebuf, &hlen, log_ident, &"["[!pid], pid, &"]"[!pid]);
	errno = errno_save;
	l2 = vsnprintf(buf+l, sizeof buf - l, message, ap);
	if (l2 >= 0) {
		if (l2 >= (int)sizeof buf - l) l = sizeof buf - 1;
		else l += l2;
		if (buf[l-1] != '\n') buf[l++] = '\n';
		if (send(log_fd, buf, l, 0) < 0 && (!is_lost_conn(errno)
		    || connect(log_fd, (void *)&log_addr, sizeof log_addr) < 0
		    || send(log_fd, buf, l, 0) < 0)
		    && (log_opt & LOG_CONS)) {
			fd = open("/dev/console", O_WRONLY|O_NOCTTY|O_CLOEXEC);
			if (fd >= 0) {
				dprintf(fd, "%.*s", l-hlen, buf+hlen);
				close(fd);
			}
		}
		if (log_opt & LOG_PERROR) dprintf(2, "%.*s", l-hlen, buf+hlen);
	}
}

static void __vsyslog(int priority, const char *message, va_list ap)
{
	int cs;
	if (!(log_mask & LOG_MASK(priority&7)) || (priority&~0x3ff)) return;
	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cs);
	LOCK(lock);
	_vsyslog(priority, message, ap);
	UNLOCK(lock);
	pthread_setcancelstate(cs, 0);
}

void syslog(int priority, const char *message, ...)
{
	va_list ap;
	va_start(ap, message);
	__vsyslog(priority, message, ap);
	va_end(ap);
}

weak_alias(__vsyslog, vsyslog);
