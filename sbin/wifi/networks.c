/*
 * wifi join, forget, networks: the networks wpa_supplicant joins, in
 * /etc/wpa_supplicant.conf (wpa_supplicant.conf(5)).
 *
 * The file is root's alone (mode 600): it holds the keys.  What else
 * is in it stays as it is; we change only network blocks, and write
 * ours as
 *
 *	network={
 *		ssid="My network"
 *		psk=0123...         (64 hex digits)
 *		priority=2
 *	}
 *
 * The key is worked out from the passphrase here (PBKDF2, as
 * wpa_passphrase does), so the passphrase itself is kept nowhere.  The
 * network joined last gets the highest priority, and wpa_supplicant
 * prefers it among those in reach.  Then wpa_supplicant reads the file
 * again (SIGHUP), or is started if it is not running, and we watch the
 * interface to see the link come up, or say what went wrong.
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inix/sys/spawn.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/wlan.h>
#include <openssl/evp.h>
#include "wifi.h"

#define CONF            "/etc/wpa_supplicant.conf"
#define CONF_NEW        CONF ".new"
#define SUPPLICANT      "/local/bin/wpa_supplicant"
#define MAX_LINES       4096
#define MAX_NETS        256
#define WAIT_S          30              /* for the link, after a join */

/* A network block of the file: lines first..last, and what it says. */
struct net {
	size_t first, last;
	uint8_t ssid[32];
	size_t ssid_len;                /* 0: none we understand */
	long priority;
	bool psk, open;
};

static char *lines[MAX_LINES];          /* the file, a line each (with its newline) */
static size_t nlines;
static struct net nets[MAX_NETS];
static size_t nnets;

/* ------------------------------------------------------------- the file */

/* The value of "key=..." if the line (spaces aside) is one, or NULL. */
static const char *value(const char *line, const char *key)
{
	while (*line == ' ' || *line == '\t')
		line++;
	size_t n = strlen(key);
	if (strncmp(line, key, n) != 0 || line[n] != '=')
		return NULL;
	return line + n + 1;
}

/* A line that is only the word (spaces aside). */
static bool only(const char *line, const char *word)
{
	while (*line == ' ' || *line == '\t')
		line++;
	size_t n = strlen(word);
	if (strncmp(line, word, n) != 0)
		return false;
	for (line += n; *line; line++)
		if (!isspace((unsigned char)*line))
			return false;
	return true;
}

/* An ssid= value: "quoted", or hex digits.  0 if it is neither. */
static size_t parse_ssid(const char *v, uint8_t out[32])
{
	size_t n = 0;
	if (*v == '"') {
		const char *end = strrchr(v + 1, '"');
		if (!end || end - (v + 1) > 32)
			return 0;
		n = end - (v + 1);
		memcpy(out, v + 1, n);
		return n;
	}
	while (isxdigit((unsigned char)v[0]) && isxdigit((unsigned char)v[1]) && n < 32) {
		char hex[3] = { v[0], v[1], 0 };
		out[n++] = strtoul(hex, NULL, 16);
		v += 2;
	}
	return n;
}

/* Read the file (none is no networks), and find its network blocks. */
static int read_conf(void)
{
	FILE *f = fopen(CONF, "r");
	if (!f)
		return errno == ENOENT ? 0 : -errno;
	char *line = NULL;
	size_t cap = 0;
	while (getline(&line, &cap, f) > 0) {
		if (nlines == MAX_LINES) {
			fclose(f);
			return -EFBIG;
		}
		lines[nlines++] = line;
		line = NULL;
		cap = 0;
	}
	free(line);
	fclose(f);

	for (size_t i = 0; i < nlines && nnets < MAX_NETS; i++) {
		if (!only(lines[i], "network={"))
			continue;
		struct net *n = &nets[nnets];
		memset(n, 0, sizeof(*n));
		n->first = i;
		for (i++; i < nlines && !only(lines[i], "}"); i++) {
			const char *v;
			if ((v = value(lines[i], "ssid")))
				n->ssid_len = parse_ssid(v, n->ssid);
			else if ((v = value(lines[i], "priority")))
				n->priority = strtol(v, NULL, 10);
			else if (value(lines[i], "psk"))
				n->psk = true;
			else if ((v = value(lines[i], "key_mgmt")) && strncmp(v, "NONE", 4) == 0)
				n->open = true;
		}
		if (i == nlines)
			break;          /* (not closed: not a block of ours to touch) */
		n->last = i;
		nnets++;
	}
	return 0;
}

static bool same_ssid(const struct net *n, const uint8_t *ssid, size_t len)
{
	return n->ssid_len == len && memcmp(n->ssid, ssid, len) == 0;
}

/* The name as we print it: '?' for what is not printable. */
static void ssid_print(const uint8_t *ssid, size_t len, char out[33])
{
	for (size_t i = 0; i < len; i++)
		out[i] = ssid[i] >= 0x20 && ssid[i] < 0x7f ? ssid[i] : '?';
	out[len] = 0;
}

/* Quoted if plain, else in hex (which wpa_supplicant takes too). */
static void put_ssid(FILE *f, const uint8_t *ssid, size_t len)
{
	bool plain = true;
	for (size_t i = 0; i < len; i++)
		plain &= ssid[i] >= 0x20 && ssid[i] < 0x7f && ssid[i] != '"';
	if (plain) {
		fprintf(f, "\tssid=\"%.*s\"\n", (int)len, (const char *)ssid);
		return;
	}
	fputs("\tssid=", f);
	for (size_t i = 0; i < len; i++)
		fprintf(f, "%02x", ssid[i]);
	fputc('\n', f);
}

/*
 * Write the file again, without the blocks for ssid, and with a new one
 * at the end if psk (NULL: none; "": an open network) says so.  Into a
 * new file, mode 600, put in the old one's place once it is all there.
 */
static int write_conf(const uint8_t *ssid, size_t len, const char *psk, long priority)
{
	unlink(CONF_NEW);
	int fd = open(CONF_NEW, O_WRONLY | O_CREAT | O_EXCL, 0600);
	if (fd < 0)
		return -errno;
	FILE *f = fdopen(fd, "w");
	if (!f) {
		close(fd);
		return -ENOMEM;
	}
	if (nlines == 0)
		fputs("# /etc/wpa_supplicant.conf: the wireless networks to join, with their\n"
		      "# keys (wpa_supplicant.conf(5)).  wifi join and wifi forget change it.\n",
		      f);
	size_t j = 0;
	for (size_t i = 0; i < nlines; i++) {
		while (j < nnets && nets[j].last < i)
			j++;
		bool drop = j < nnets && i >= nets[j].first && same_ssid(&nets[j], ssid, len);
		if (!drop)
			fputs(lines[i], f);
	}
	if (psk) {
		fputs("\nnetwork={\n", f);
		put_ssid(f, ssid, len);
		if (*psk)
			fprintf(f, "\tpsk=%s\n", psk);
		else
			fputs("\tkey_mgmt=NONE\n", f);
		fprintf(f, "\tpriority=%ld\n}\n", priority);
	}
	int err = 0;
	if (fflush(f) != 0 || fsync(fd) < 0)
		err = -errno;
	fclose(f);
	if (!err && rename(CONF_NEW, CONF) < 0)
		err = -errno;
	if (err)
		unlink(CONF_NEW);
	return err;
}

/* ----------------------------------------------------- wpa_supplicant */

/* wpa_supplicant's process id, if it runs (as root), or 0. */
static long find_supplicant(void)
{
	DIR *d = opendir("/proc");
	if (!d)
		return 0;
	struct dirent *e;
	long found = 0;
	while (!found && (e = readdir(d))) {
		if (!isdigit((unsigned char)e->d_name[0]))
			continue;
		char path[300], line[64], name[32] = "";
		long uid = -1;
		snprintf(path, sizeof(path), "/proc/%s/status", e->d_name);
		FILE *f = fopen(path, "r");
		if (!f)
			continue;
		while (fgets(line, sizeof(line), f)) {
			if (strncmp(line, "name ", 5) == 0)
				sscanf(line + 5, "%31s", name);
			else if (strncmp(line, "uid ", 4) == 0)
				uid = strtol(line + 4, NULL, 10);
		}
		fclose(f);
		if (strcmp(name, "wpa_supplicant") == 0 && uid == 0)
			found = strtol(e->d_name, NULL, 10);
	}
	closedir(d);
	return found;
}

/*
 * Have wpa_supplicant read the file again, or start it (start says
 * whether to) as /etc/rc does: on its own, in a process group of its
 * own (the terminal's ^C is not for it), logging to syslog.
 */
static int tell_supplicant(bool start)
{
	long pid = find_supplicant();
	if (pid > 0)
		return kill(pid, SIGHUP) < 0 ? -errno : 0;
	if (!start)
		return 0;
	if (access(SUPPLICANT, X_OK) < 0) {
		fprintf(stderr, "wifi: wpa_supplicant is not installed (the net/wpa_supplicant port)\n");
		return -ENOENT;
	}
	int null = open("/dev/null", O_RDWR | O_CLOEXEC);
	struct spawn_fd fds[3];
	for (int i = 0; i < 3; i++)
		if (null < 0 || spawn_fd(null, &fds[i]) < 0) {
			fprintf(stderr, "wifi: /dev/null: %s\n", strerror(errno));
			return -EIO;
		}
	for (int i = 0; i < 3; i++)
		fds[i].fd = i;
	char *argv[] = { "wpa_supplicant", "-s", "-i", "wl0", "-c", CONF, NULL };
	struct spawn_opts opts = { .flags = SPAWN_SETPGID, .pgid = 0, .fds = fds, .nfds = 3 };
	int proc = spawnv(SUPPLICANT, argv, &opts);
	close(null);
	if (proc < 0) {
		fprintf(stderr, "wifi: %s: %s\n", SUPPLICANT, strerror(-proc));
		return proc;
	}
	sys_handle_close(proc);         /* (it goes on without us) */
	return 0;
}

static bool in_network(const struct wlan_status *st, const uint8_t *ssid, size_t len)
{
	return st->state >= WLAN_STATE_JOINING && st->ssid_len == len &&
	       memcmp(st->ssid, ssid, len) == 0;
}

/*
 * Watch the interface until the link is up in the network, and say so;
 * or say how far it got.  If we were in it already (again says so),
 * the link that counts is the next one: wpa_supplicant, reading the
 * file again, leaves the network first (within a second or two).
 */
static int wait_link(int wlan, const uint8_t *ssid, size_t len, bool again)
{
	char name[33];
	ssid_print(ssid, len, name);
	bool seen = false, associated = false;
	for (int i = 0; i < WAIT_S * 4; i++) {
		struct wlan_status st;
		if (wifi_status(wlan, &st) < 0)
			return 1;
		if (again && (st.state < WLAN_STATE_ASSOCIATED || !in_network(&st, ssid, len) ||
			      i >= 5 * 4))
			again = false;          /* (left it; or did not, in 5 s) */
		if (!again && in_network(&st, ssid, len)) {
			seen = true;
			associated |= st.state >= WLAN_STATE_ASSOCIATED;
			if (st.state == WLAN_STATE_RUNNING) {
				printf("wl0: in \"%s\", link up (an address comes by DHCP)\n", name);
				return 0;
			}
		}
		nanosleep(&(struct timespec){ .tv_nsec = 250000000 }, NULL);
	}
	if (associated)
		fprintf(stderr, "wifi: \"%s\" took us, but the keys never came: "
			"is the passphrase right?\n", name);
	else if (seen)
		fprintf(stderr, "wifi: \"%s\" did not take us (/var/log/messages says more)\n", name);
	else
		fprintf(stderr, "wifi: \"%s\" was not joined: is it in reach (wifi scan)?\n", name);
	fprintf(stderr, "wifi: (wpa_supplicant keeps trying; wifi forget gives up)\n");
	return 1;
}

/* ------------------------------------------------------------ commands */

static bool must_be_root(const char *what)
{
	if (geteuid() == 0)
		return true;
	fprintf(stderr, "wifi: %s: only root may (the keys are root's)\n", what);
	return false;
}

/* A network's name from the command line: 1 to 32 bytes. */
static bool ssid_arg(const char *arg, uint8_t ssid[32], size_t *len)
{
	*len = strlen(arg);
	if (*len == 0 || *len > 32) {
		fprintf(stderr, "wifi: a network's name is 1 to 32 bytes\n");
		return false;
	}
	memcpy(ssid, arg, *len);
	return true;
}

/* The passphrase: asked for at a terminal (not shown), else a line of input. */
static char *ask_passphrase(void)
{
	static char buf[256];
	if (isatty(0))
		return getpass("passphrase (none, for an open network): ");
	if (!fgets(buf, sizeof(buf), stdin))
		return NULL;
	buf[strcspn(buf, "\r\n")] = 0;
	return buf;
}

/*
 * The key, 64 hex digits, from a passphrase of 8 to 63 printable
 * characters (or the key itself, given as 64 hex digits).
 */
static bool make_psk(const char *pass, const uint8_t *ssid, size_t len, char hex[65])
{
	size_t n = strlen(pass);
	bool allhex = n == 64;
	for (size_t i = 0; allhex && i < n; i++)
		allhex = isxdigit((unsigned char)pass[i]);
	if (allhex) {
		for (size_t i = 0; i < 64; i++)
			hex[i] = tolower((unsigned char)pass[i]);
		hex[64] = 0;
		return true;
	}
	bool printable = n >= 8 && n <= 63;
	for (size_t i = 0; printable && i < n; i++)
		printable = pass[i] >= 0x20 && pass[i] < 0x7f;
	if (!printable) {
		fprintf(stderr, "wifi: a passphrase is 8 to 63 printable characters\n");
		return false;
	}
	unsigned char key[32];
	if (!PKCS5_PBKDF2_HMAC_SHA1(pass, n, ssid, len, 4096, sizeof(key), key)) {
		fprintf(stderr, "wifi: working out the key failed\n");
		return false;
	}
	for (size_t i = 0; i < sizeof(key); i++)
		snprintf(hex + 2 * i, 3, "%02x", key[i]);
	explicit_bzero(key, sizeof(key));
	return true;
}

int wifi_join(int wlan, const char *arg)
{
	uint8_t ssid[32];
	size_t len;
	if (!must_be_root("join") || !ssid_arg(arg, ssid, &len))
		return 1;
	char *pass = ask_passphrase();
	if (!pass) {
		fprintf(stderr, "wifi: no passphrase\n");
		return 1;
	}
	char psk[65] = "";
	bool ok = *pass == 0 || make_psk(pass, ssid, len, psk);
	explicit_bzero(pass, strlen(pass));
	if (!ok)
		return 1;

	int err = read_conf();
	long priority = 0;
	for (size_t i = 0; err == 0 && i < nnets; i++)
		if (!same_ssid(&nets[i], ssid, len) && nets[i].priority > priority)
			priority = nets[i].priority;
	if (err == 0)
		err = write_conf(ssid, len, psk, priority + 1);
	explicit_bzero(psk, sizeof(psk));
	if (err) {
		fprintf(stderr, "wifi: %s: %s\n", CONF, strerror(-err));
		return 1;
	}
	struct wlan_status st;
	bool again = wifi_status(wlan, &st) == 0 && st.state >= WLAN_STATE_ASSOCIATED &&
		     in_network(&st, ssid, len);
	if (tell_supplicant(true) < 0)
		return 1;
	return wait_link(wlan, ssid, len, again);
}

int wifi_forget(const char *arg)
{
	uint8_t ssid[32];
	size_t len;
	if (!must_be_root("forget") || !ssid_arg(arg, ssid, &len))
		return 1;
	int err = read_conf();
	bool found = false;
	for (size_t i = 0; err == 0 && i < nnets; i++)
		found |= same_ssid(&nets[i], ssid, len);
	if (err == 0 && !found) {
		fprintf(stderr, "wifi: no network \"%s\" is kept (wifi networks)\n", arg);
		return 1;
	}
	if (err == 0)
		err = write_conf(ssid, len, NULL, 0);
	if (err) {
		fprintf(stderr, "wifi: %s: %s\n", CONF, strerror(-err));
		return 1;
	}
	return tell_supplicant(false) < 0;
}

static int by_priority(const void *a, const void *b)
{
	const struct net *x = a, *y = b;
	return (y->priority > x->priority) - (y->priority < x->priority);
}

int wifi_networks(int wlan)
{
	int err = read_conf();
	if (err) {
		fprintf(stderr, "wifi: %s: %s\n", CONF, strerror(-err));
		return 1;
	}
	if (nnets == 0) {
		printf("no networks kept (wifi join adds one)\n");
		return 0;
	}
	struct wlan_status st;
	bool in = wifi_status(wlan, &st) == 0 && st.state >= WLAN_STATE_ASSOCIATED;
	qsort(nets, nnets, sizeof(nets[0]), by_priority);
	printf("  %-32s  %-8s  %s\n", "NETWORK", "SECURITY", "PRIORITY");
	for (size_t i = 0; i < nnets; i++) {
		const struct net *n = &nets[i];
		char name[33];
		ssid_print(n->ssid, n->ssid_len, name);
		bool here = in && st.ssid_len == n->ssid_len &&
			    memcmp(st.ssid, n->ssid, n->ssid_len) == 0;
		printf("%c %-32s  %-8s  %ld\n", here ? '*' : ' ', n->ssid_len ? name : "(?)",
		       n->open ? "open" : n->psk ? "WPA2" : "other", n->priority);
	}
	return 0;
}
