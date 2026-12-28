/*
 * syslogd: the system's log, as BSD's syslogd keeps it.
 *
 *	syslogd [-f config] [-p socket]
 *
 * Programs log with syslog(3), which sends each message as a datagram
 * to the local socket /dev/log: "<priority>time tag[pid]: text".  We
 * write it, with our time and the host's name, to the files that
 * /etc/syslog.conf names for its facility and level (syslog.conf(5)).
 * /dev/console is the console, our own standard error.
 *
 * The kernel's lines, and the system's servers' and drivers', are in
 * the kernel's message buffer (<inix/sys/klog.h>) instead, which a
 * thread of ours copies to the same files, as the kernel tells it there
 * are new ones: at first, all since boot.  They have the time they were
 * written, and the process id the kernel saw; the consoles have shown
 * them already, so they do not go to /dev/console again.  /var/run/
 * syslogd.klog keeps how far we are, so that started again we go on
 * from there.
 *
 * SIGHUP reads the configuration again and opens the files afresh (as
 * after moving one aside); SIGTERM ends us.  We stay in the foreground:
 * svcd starts us (/etc/svc.conf).
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/un.h>
#define SYSLOG_NAMES
#include <syslog.h>
#include <inix/ipc.h>
#include <inix/sys.h>

#define CONF            "/etc/syslog.conf"
#define SOCKET          "/dev/log"
#define MAX_ACTIONS     32
#define NFACILITIES     (LOG_NFACILITIES)
#define NONE            (-1)            /* a facility not logged */
#define MAX_MSG         2048
#define KLOG_MARK       "/var/run/syslogd.klog"

/* An action: a file, and the least urgent level of each facility for it. */
struct action {
	char path[256];
	int fd;
	signed char level[NFACILITIES];         /* LOG_EMERG..LOG_DEBUG, or NONE */
};

static struct action actions[MAX_ACTIONS];
static int nactions;
static const char *conf = CONF;
static volatile sig_atomic_t reload, quit;
static char host[64];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;  /* actions, host: the threads' */

/* A name in a table of syslog.h's (facilitynames, prioritynames), or -1. */
static int lookup(const CODE *t, const char *name)
{
	for (; t->c_name; t++)
		if (strcmp(t->c_name, name) == 0)
			return t->c_val;
	return -1;
}

/*
 * One selector, "facility[,facility...].level", applied to a in its
 * turn: a later one changes what an earlier said of its facilities.
 * The level is the least urgent logged (a name, or *: all), or "none".
 */
static bool selector(struct action *a, char *sel)
{
	char *dot = strrchr(sel, '.');
	if (!dot)
		return false;
	*dot = '\0';
	int level;
	if (strcmp(dot + 1, "*") == 0)
		level = LOG_DEBUG;
	else if (strcmp(dot + 1, "none") == 0)
		level = NONE;
	else if ((level = lookup(prioritynames, dot + 1)) < 0 || level == INTERNAL_NOPRI)
		return false;
	for (char *f, *rest = sel; (f = strsep(&rest, ","));) {
		if (strcmp(f, "*") == 0) {
			for (int i = 0; i < NFACILITIES; i++)
				a->level[i] = level;
			continue;
		}
		int fac = lookup(facilitynames, f);
		if (fac < 0 || fac == INTERNAL_MARK)
			return false;
		a->level[LOG_FAC(fac)] = level;
	}
	return true;
}

static void close_all(void)
{
	for (int i = 0; i < nactions; i++)
		if (actions[i].fd > 2)
			close(actions[i].fd);
	nactions = 0;
}

/* Read the configuration: "selector[;selector...] <blanks> /path" lines. */
static void configure(void)
{
	FILE *f = fopen(conf, "r");
	char line[1024];
	int n = 0;

	close_all();
	if (!f) {
		fprintf(stderr, "syslogd: %s: %s\n", conf, strerror(errno));
		return;
	}
	while (fgets(line, sizeof(line), f) && nactions < MAX_ACTIONS) {
		n++;
		char *s = line + strspn(line, " \t");
		if (*s == '#' || *s == '\n' || !*s)
			continue;
		size_t sl = strcspn(s, " \t");
		char *path = s + sl + strspn(s + sl, " \t");
		path[strcspn(path, " \t\n")] = '\0';
		s[sl] = '\0';

		struct action *a = &actions[nactions];
		memset(a->level, NONE, sizeof(a->level));
		bool ok = *path == '/' && strlen(path) < sizeof(a->path);
		for (char *sel, *rest = s; ok && (sel = strsep(&rest, ";"));)
			ok = selector(a, sel);
		if (!ok) {
			fprintf(stderr, "syslogd: %s:%d: not a selector and a file\n", conf, n);
			continue;
		}
		strcpy(a->path, path);
		a->fd = strcmp(path, "/dev/console") == 0 ? 2 :
			open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0640);
		if (a->fd < 0)
			fprintf(stderr, "syslogd: %s: %s\n", path, strerror(errno));
		else
			nactions++;
	}
	fclose(f);
}

/*
 * Write a line (with its '\n') to every action that takes pri; not to
 * the console if shown says it has had it.  (Under the lock.)
 */
static void log_line(int pri, const char *line, size_t len, bool shown)
{
	int fac = LOG_FAC(pri), level = LOG_PRI(pri);
	if (fac >= NFACILITIES)
		return;
	for (int i = 0; i < nactions; i++)
		if (actions[i].level[fac] != NONE && level <= actions[i].level[fac] &&
		    !(shown && actions[i].fd == 2))
			(void)write(actions[i].fd, line, len);
}

/*
 * "time host ", then text (n bytes), with control characters made
 * visible (^X) and the line ended; returns its length.
 */
static size_t make_line(char *line, size_t size, time_t t, const char *text, size_t n)
{
	char stamp[32];
	struct tm tm;
	localtime_r(&t, &tm);
	strftime(stamp, sizeof(stamp), "%b %e %H:%M:%S", &tm);
	size_t len = snprintf(line, size, "%s %s ", stamp, host);
	for (const char *p = text, *end = text + n; p < end && len < size - 3; p++) {
		unsigned char c = *p;
		if (c == '\n' && p + 1 == end)
			break;
		if (c < ' ' && c != '\t') {
			line[len++] = '^';
			line[len++] = c ^ 0x40;
		} else {
			line[len++] = c;
		}
	}
	line[len++] = '\n';
	return len;
}

/*
 * A message as received: its priority (else user.notice), the sender's
 * time if it has one (we put ours), and the text.  (Under the lock.)
 */
static void log_message(const char *msg, size_t n)
{
	int pri = LOG_USER | LOG_NOTICE;
	const char *p = msg, *end = msg + n;
	char line[MAX_MSG + 128];

	if (p < end && *p == '<') {
		int v = 0;
		const char *q = p + 1;
		while (q < end && isdigit((unsigned char)*q) && v < 1024)
			v = v * 10 + (*q++ - '0');
		if (q < end && *q == '>' && q > p + 1 && v < 1024) {
			pri = v;
			p = q + 1;
		}
	}
	if (!(pri & LOG_FACMASK))
		pri |= LOG_USER;
	/* "Mmm dd hh:mm:ss ", as syslog(3) sends it */
	if (end - p >= 16 && p[3] == ' ' && p[6] == ' ' && p[9] == ':' && p[12] == ':' &&
	    p[15] == ' ')
		p += 16;

	size_t len = make_line(line, sizeof(line), time(NULL), p, end - p);
	log_line(pri, line, len, false);
}

/* Our own messages.  (Under the lock.) */
static void say(int pri, const char *fmt, ...)
{
	char msg[256];
	va_list ap;
	int n = snprintf(msg, sizeof(msg), "<%d>syslogd: ", LOG_SYSLOG | pri);
	va_start(ap, fmt);
	n += vsnprintf(msg + n, sizeof(msg) - n, fmt, ap);
	va_end(ap);
	log_message(msg, MIN(n, (int)sizeof(msg) - 1));
}

/* ------------------------------------------------- the kernel's buffer */

/*
 * A record of the kernel's buffer: "time host name[pid]: text", the
 * time when it was written (boot, ns since 1970, and the time since).
 * A text starting with the writer's own name ("vfs: ...", as syslog(3)
 * writes them) has the name once.  (Under the lock.)
 */
static void log_record(const struct klog_rec *r, int64_t boot, int console_level)
{
	char text[KLOG_TEXT_MAX + 64], line[KLOG_TEXT_MAX + 192];
	size_t nl = strnlen(r->name, sizeof(r->name));
	const char *t = r->text;
	size_t n = r->len;

	if (n > nl + 1 && memcmp(t, r->name, nl) == 0 && t[nl] == ':' && t[nl + 1] == ' ')
		t += nl + 2, n -= nl + 2;
	if (n == 0)
		return;                 /* (an empty line says nothing) */
	int len = r->pid ? snprintf(text, sizeof(text), "%.*s[%d]: %.*s", (int)nl, r->name,
				    r->pid, (int)n, t)
			 : snprintf(text, sizeof(text), "kernel: %.*s", (int)n, t);
	len = MIN(len, (int)sizeof(text) - 1);
	time_t when = (boot + (int64_t)r->time) / 1000000000;
	size_t ll = make_line(line, sizeof(line), when, text, len);
	log_line(r->pri, line, ll, LOG_PRI(r->pri) <= console_level);
}

/* Where we were in the kernel's buffer, if it was this boot's: else 0. */
static uint64_t mark_read(int64_t boot_time)
{
	FILE *f = fopen(KLOG_MARK, "r");
	long long boot;
	unsigned long long seq;
	bool ok = f && fscanf(f, "%lld %llu", &boot, &seq) == 2 && boot == boot_time;
	if (f)
		fclose(f);
	return ok ? seq : 0;
}

static void mark_write(int64_t boot_time, uint64_t seq)
{
	FILE *f = fopen(KLOG_MARK, "w");
	if (f) {
		fprintf(f, "%lld %llu\n", (long long)boot_time, (unsigned long long)seq);
		fclose(f);
	}
}

/*
 * The thread for the kernel's buffer: its records from where we were,
 * and then the new ones as the kernel tells of them.  A record
 * numbered later than the one wanted means those between were pushed
 * out before we had them.
 */
static void *klog_thread(void *arg)
{
	static char buf[65536] __attribute__((aligned(KLOG_ALIGN)));
	struct sys_sysinfo si;
	(void)arg;

	int ep = sys_endpoint_create();
	if (ep < 0 || sys_klog_watch(ep, 1) < 0 || sys_sysinfo(&si) < 0) {
		pthread_mutex_lock(&lock);
		say(LOG_ERR, "cannot read the kernel's message buffer");
		pthread_mutex_unlock(&lock);
		return NULL;
	}
	uint64_t seq = mark_read(si.boot_time);
	for (;;) {
		uint64_t from = seq;
		long n;
		sys_sysinfo(&si);       /* (boot_time_ns moves as the clock is set) */
		int level = sys_klog_level(-1);
		while ((n = sys_klog_read(buf, sizeof(buf), &seq)) > 0) {
			const struct klog_rec *r = (const void *)buf, *end = (const void *)(buf + n);
			pthread_mutex_lock(&lock);
			if (r->seq > from)
				say(LOG_WARNING, "%llu kernel log lines lost: the buffer was full",
				    (unsigned long long)(r->seq - from));
			for (; r < end; r = KLOG_NEXT(r))
				log_record(r, si.boot_time_ns, level);
			pthread_mutex_unlock(&lock);
			from = seq;
		}
		mark_write(si.boot_time, seq);
		struct ipc_msg m = { 0 };
		while (ipc_recv(ep, &m) < 0 || IPC_LABEL(m.tag) != IPC_LABEL_NOTIFY)
			continue;
	}
}

/* Our socket, bound to path; -1 if it cannot be had. */
static int open_log(const char *path)
{
	struct sockaddr_un sun = { .sun_family = AF_UNIX };
	if (strlen(path) >= sizeof(sun.sun_path)) {
		fprintf(stderr, "syslogd: %s: name too long\n", path);
		return -1;
	}
	strcpy(sun.sun_path, path);
	int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s < 0 || bind(s, (struct sockaddr *)&sun, sizeof(sun)) < 0) {
		fprintf(stderr, "syslogd: %s: %s\n", path, strerror(errno));
		if (s >= 0)
			close(s);
		return -1;
	}
	return s;
}

static void on_signal(int sig)
{
	if (sig == SIGHUP)
		reload = 1;
	else
		quit = 1;
}

int main(int argc, char **argv)
{
	const char *path = SOCKET;
	char msg[MAX_MSG];
	int c;

	while ((c = getopt(argc, argv, "f:p:")) != -1) {
		switch (c) {
		case 'f':
			conf = optarg;
			break;
		case 'p':
			path = optarg;
			break;
		default:
			fprintf(stderr, "usage: syslogd [-f config] [-p socket]\n");
			return 2;
		}
	}

	int s = open_log(path);
	if (s < 0)
		return 1;

	/* No SA_RESTART: a signal ends the wait, and we see to it. */
	struct sigaction sa = { .sa_handler = on_signal };
	sigaction(SIGHUP, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	gethostname(host, sizeof(host));
	host[strcspn(host, ".")] = '\0';
	configure();
	say(LOG_INFO, "start");
	/* (Signals are the main thread's: they end its wait.) */
	sigset_t sigs, old;
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGHUP);
	sigaddset(&sigs, SIGTERM);
	pthread_sigmask(SIG_BLOCK, &sigs, &old);
	pthread_t t;
	if (pthread_create(&t, NULL, klog_thread, NULL) != 0)
		say(LOG_ERR, "cannot read the kernel's message buffer: no thread");
	pthread_sigmask(SIG_SETMASK, &old, NULL);

	while (!quit) {
		if (reload) {
			reload = 0;
			pthread_mutex_lock(&lock);
			gethostname(host, sizeof(host));
			host[strcspn(host, ".")] = '\0';
			configure();
			say(LOG_INFO, "restart");
			pthread_mutex_unlock(&lock);
		}
		ssize_t n = recv(s, msg, sizeof(msg), 0);
		int e = errno;
		pthread_mutex_lock(&lock);
		if (n > 0) {
			log_message(msg, n);
		} else if (n < 0 && e == EPIPE) {
			/* The local server died, and init started it again. */
			close(s);
			if ((s = open_log(path)) >= 0)
				say(LOG_NOTICE, "socket made again: the local server had died");
		}
		pthread_mutex_unlock(&lock);
		if (s < 0 || (n < 0 && e != EINTR && e != EPIPE))
			break;
	}
	pthread_mutex_lock(&lock);
	say(LOG_INFO, "exiting");
	pthread_mutex_unlock(&lock);
	return 0;
}
