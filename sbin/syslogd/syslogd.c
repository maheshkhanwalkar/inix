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
 * SIGHUP reads the configuration again and opens the files afresh (as
 * after moving one aside); SIGTERM ends us.  We stay in the foreground:
 * /etc/rc starts us with &.
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#define SYSLOG_NAMES
#include <syslog.h>

#define CONF            "/etc/syslog.conf"
#define SOCKET          "/dev/log"
#define MAX_ACTIONS     32
#define NFACILITIES     (LOG_NFACILITIES)
#define NONE            (-1)            /* a facility not logged */
#define MAX_MSG         2048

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

/* Write a line (with its '\n') to every action that takes pri. */
static void log_line(int pri, const char *line, size_t len)
{
	int fac = LOG_FAC(pri), level = LOG_PRI(pri);
	if (fac >= NFACILITIES)
		return;
	for (int i = 0; i < nactions; i++)
		if (actions[i].level[fac] != NONE && level <= actions[i].level[fac])
			(void)write(actions[i].fd, line, len);
}

/*
 * A message as received: its priority (else user.notice), the sender's
 * time if it has one (we put ours), and the text, with control
 * characters made visible (^X) and the line ended.
 */
static void log_message(const char *msg, size_t n)
{
	int pri = LOG_USER | LOG_NOTICE;
	const char *p = msg, *end = msg + n;
	char line[MAX_MSG + 128], stamp[32];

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

	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	strftime(stamp, sizeof(stamp), "%b %e %H:%M:%S", &tm);
	size_t len = snprintf(line, sizeof(line), "%s %s ", stamp, host);
	for (; p < end && len < sizeof(line) - 3; p++) {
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
	log_line(pri, line, len);
}

/* Our own messages. */
static void say(int pri, const char *text)
{
	char msg[256];
	int n = snprintf(msg, sizeof(msg), "<%d>syslogd: %s", LOG_SYSLOG | pri, text);
	log_message(msg, n);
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

	while (!quit) {
		if (reload) {
			reload = 0;
			gethostname(host, sizeof(host));
			host[strcspn(host, ".")] = '\0';
			configure();
			say(LOG_INFO, "restart");
		}
		ssize_t n = recv(s, msg, sizeof(msg), 0);
		if (n > 0) {
			log_message(msg, n);
		} else if (n < 0 && errno == EPIPE) {
			/* The local server died, and init started it again. */
			close(s);
			if ((s = open_log(path)) < 0)
				break;
			say(LOG_NOTICE, "socket made again: the local server had died");
		} else if (n < 0 && errno != EINTR) {
			break;
		}
	}
	say(LOG_INFO, "exiting");
	return 0;
}
