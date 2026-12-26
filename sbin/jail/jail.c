/*
 * jail: run a command in a jail, a namespace of only the paths given
 * and a process domain of its own (<sys/proc.h>), with, if asked, a
 * network of its own: a port on the switch, with its own address, and
 * an Internet server of its own on it, at the jail's /srv/inet.
 *
 *   jail [-i] [-a addr/len] [-g gateway] [-d dns] [-L link] [-m mem] [-p procs]
 *        [-t threads] -n path [-n path]... command [arg...]
 *
 * -m, -p and -t limit what the jail's processes have together: bytes
 * of memory (k, m or g after the number for KiB, MiB or GiB), processes
 * and threads (<sys/rlimit.h>).  Our copy inside and its inet count too.
 *
 * -L makes the network a bad one, for testing (SWITCH_IMPAIR): a list
 * such as loss=1%,dup=0.1%,reorder=2%,delay=20ms,seed=7.
 *
 * The jail lasts as long as the command: then its inet is stopped, and
 * the port goes with the last handle to it.  But first, what its TCP
 * connections were left to send is let go out (for up to LINGER_S):
 * a program's close() hands its last data to inet, and the program may
 * end before inet has sent it, as a Unix kernel goes on sending for a
 * process that has exited.
 *
 * The command and the jail's inet must be in the same domain, which a
 * process can only start its children in.  So we start ourselves there
 * first (jail -X, "inside"), handing on the namespace and the port as
 * startup handles; that copy starts inet and the command, and waits.
 * It keeps our namespace, to find programs in, which the jail's
 * processes cannot reach: they see only its own processes, and the
 * copy holds nothing they could take.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/wait.h>
#include <inix/inet.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/sys/spawn.h>

#define MAX_PATHS  64
#define DHCP_WAIT  100                  /* tenths of a second for an address */
#define LINGER_S   30                   /* seconds inet has to send what is left */

static const char *paths[MAX_PATHS + 1];
static int npaths;
static bool net, inside;
static in_addr_t addr, mask, gateway, dns;
static struct domain_limits limits;
static uint64_t link_w[4];              /* SWITCH_IMPAIR's words (-L) */
static bool bad_link;

static int usage(void)
{
	fprintf(stderr, "usage: jail [-i] [-a addr/len] [-g gateway] [-d dns] [-L link] "
			"[-m mem] [-p procs]\n"
			"            [-t threads] -n path [-n path]... command [arg...]\n");
	return 2;
}

/* A count, or a size with k, m or g after it; false if it is neither (or 0). */
static bool parse_count(const char *s, uint64_t *n, bool size)
{
	char *end;
	unsigned long long v = strtoull(s, &end, 10);
	int shift = 0;
	if (size && *end && !end[1]) {
		const char *u = strchr("kmg", *end | 0x20);
		shift = u ? 10 * (int)(u - "kmg" + 1) : -1;
		end += u != NULL;
	}
	if (end == s || *end || !v || shift < 0)
		return false;
	*n = (uint64_t)v << shift;
	return true;
}

static bool parse_addr(const char *s, in_addr_t *a)
{
	struct in_addr in;
	if (inet_pton(AF_INET, s, &in) != 1)
		return false;
	*a = in.s_addr;
	return true;
}

/* "a.b.c.d/len" (len 24 if left out) into addr and mask. */
static bool parse_cidr(const char *arg)
{
	char s[32];
	if (strlcpy(s, arg, sizeof(s)) >= sizeof(s))
		return false;
	char *slash = strchr(s, '/');
	long len = 24;
	if (slash) {
		*slash = '\0';
		char *end;
		len = strtol(slash + 1, &end, 10);
		if (*end || len < 1 || len > 32)
			return false;
	}
	mask = htonl(len == 32 ? 0xffffffffu : ~(0xffffffffu >> len));
	return parse_addr(s, &addr);
}

/* A percentage ("0.5%", the % optional) in millionths; false if it is none. */
static bool parse_percent(const char *s, uint64_t *ppm)
{
	char *end;
	double v = strtod(s, &end);
	if (end == s || (*end && strcmp(end, "%")) || v < 0 || v > 100)
		return false;
	*ppm = (uint64_t)(v * 10000 + 0.5);
	return true;
}

/*
 * -L's list: loss=P%,dup=P%,reorder=P%,delay=Nms,seed=N.  (A copy is
 * cut up: our arguments go on to our copy inside as they are.)
 */
static bool parse_link(const char *arg)
{
	uint64_t delay = 0, seed = 1;
	char *list = strdup(arg), *save;
	if (!list)
		return false;
	for (char *item = strtok_r(list, ",", &save); item; item = strtok_r(NULL, ",", &save)) {
		char *v = strchr(item, '=');
		if (!v)
			return false;
		*v++ = '\0';
		char *end;
		if (strcmp(item, "loss") == 0) {
			if (!parse_percent(v, &link_w[0]))
				return false;
		} else if (strcmp(item, "dup") == 0) {
			if (!parse_percent(v, &link_w[1]))
				return false;
		} else if (strcmp(item, "reorder") == 0) {
			if (!parse_percent(v, &link_w[2]))
				return false;
		} else if (strcmp(item, "delay") == 0) {
			delay = strtoull(v, &end, 10);
			if (end == v || (*end && strcmp(end, "ms")) || delay > 10000)
				return false;
		} else if (strcmp(item, "seed") == 0) {
			seed = strtoull(v, &end, 10);
			if (end == v || *end || seed > UINT32_MAX)
				return false;
		} else {
			return false;
		}
	}
	free(list);
	link_w[3] = delay * 1000 | seed << 32;
	bad_link = true;
	return true;
}

/* --------------------------------------------------------------- outside */

/* A port on the switch's first interface, or a negative errno. */
static int make_port(void)
{
	int sw = ns_lookup("switch", false);
	if (sw < 0)
		return -ENETDOWN;
	struct ipc_msg m = { .tag = SWITCH_PORT };
	long r = ipc_rpc(sw, &m);
	sys_handle_close(sw);
	return r < 0 ? (int)r : (int)m.w[3];
}

static int outside(int argc, char **argv)
{
	int ns = ns_new(paths);
	if (ns < 0) {
		fprintf(stderr, "jail: cannot make its namespace: %s\n", strerror(errno));
		return 1;
	}
	struct spawn_handle hs[2] = { { "jailns", ns } };
	int nhs = 1;
	if (net) {
		int port = make_port();
		if (port < 0) {
			fprintf(stderr, "jail: no network for it: %s\n", strerror(-port));
			return 1;
		}
		struct ipc_msg m = { .tag = SWITCH_IMPAIR,
				     .w = { link_w[0], link_w[1], link_w[2], link_w[3] } };
		long r;
		if (bad_link && ((r = ipc_rpc(port, &m)) < 0 || (r = m.w[0]) < 0)) {
			fprintf(stderr, "jail: -L: %s\n", strerror(-r));
			return 1;
		}
		hs[nhs++] = (struct spawn_handle){ "net", port };
	}

	/* Ourselves again, inside: jail -X and the same arguments. */
	char **args = calloc(argc + 2, sizeof(char *));
	if (!args)
		return 1;
	args[0] = "jail";
	args[1] = "-X";
	memcpy(args + 2, argv + 1, (argc - 1) * sizeof(char *));
	int proc = spawnv("/sbin/jail", args, &(struct spawn_opts){
		.flags = SPAWN_ISOLATE, .handles = hs, .nhandles = nhs, .limits = &limits });
	for (int i = 0; i < nhs; i++)
		sys_handle_close(hs[i].handle);         /* (it has its own) */
	if (proc < 0) {
		fprintf(stderr, "jail: /sbin/jail: %s\n", strerror(-proc));
		return 1;
	}
	int status = proc_wait(proc);
	return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
}

/* ---------------------------------------------------------------- inside */

static long call(int h, struct ipc_msg *m)
{
	long r = ipc_rpc(h, m);
	return r < 0 ? r : (long)m->w[0];
}

/* Show the jail's inet (ep) at /srv/inet in its namespace. */
static long mount_inet(int ns, int ep)
{
	static const char what[] = "/srv/inet\0inet vn0";
	struct ipc_msg m = { .tag = VFS_MOUNT | IPC_TAG_HANDLE, .w = { VFS_MOUNT_SERVICE, 0, 0, ep },
			     .sbuf = what, .slen = sizeof(what) - 1 };
	return ipc_rpc(ns, &m);
}

/* Configure it: the address given, or else wait a while for DHCP's. */
static long configure(int ep)
{
	struct inet_if ifc = { .name = "vn0" };
	struct inet_conf conf;
	struct ipc_msg m;

	if (addr) {
		ifc.flags = IFF_UP;
		ifc.addr = addr;
		ifc.mask = mask;
		m = (struct ipc_msg){ .tag = INET_IFSET, .sbuf = &ifc, .slen = sizeof(ifc) };
		long r = ipc_rpc(ep, &m);
		if (r < 0 || (r = m.w[0]) < 0)
			return r;
	} else {
		for (int i = 0;; i++) {
			m = (struct ipc_msg){ .tag = INET_IFLIST, .w = { 1 }, .rbuf = &ifc,
					      .rmax = sizeof(ifc) };
			if (ipc_rpc(ep, &m) == 0 && (long)m.w[0] >= 0 && ifc.addr)
				break;
			if (i == DHCP_WAIT) {
				fprintf(stderr, "jail: no address from DHCP yet\n");
				break;
			}
			sys_sleep(100000000ull);
		}
	}
	if (!gateway && !dns)
		return 0;
	m = (struct ipc_msg){ .tag = INET_CONF, .rbuf = &conf, .rmax = sizeof(conf) };
	long r = ipc_rpc(ep, &m);
	if (r < 0 || (r = m.w[0]) < 0)
		return r;
	if (gateway)
		conf.gateway = gateway;
	if (dns)
		conf.dns[0] = dns, conf.dns[1] = 0;
	m = (struct ipc_msg){ .tag = INET_SETCONF, .sbuf = &conf, .slen = sizeof(conf) };
	return call(ep, &m);
}

/* Whether a connection of inet's (ep) still has something to send. */
static bool sending(int ep)
{
	struct inet_sockinfo si;
	for (uint64_t i = 0;;) {
		struct ipc_msg m = { .tag = INET_SOCKLIST, .w = { i }, .rbuf = &si,
				     .rmax = sizeof(si) };
		if (ipc_rpc(ep, &m) < 0 || (long)m.w[0] < 0)
			return false;
		if (si.protocol == IPPROTO_TCP &&
		    (si.sendq || si.state == TCPS_FIN_WAIT_1 || si.state == TCPS_CLOSING ||
		     si.state == TCPS_LAST_ACK))
			return true;
		i = m.w[1];
	}
}

static int run_inside(char **argv)
{
	int ns = startup_handle("jailns"), port = startup_handle("net");
	int inet = -1, ep, status;

	if (ns < 0)
		return usage();
	if (port > 0) {
		/*
		 * Its output goes to the kernel log, as the system's servers'
		 * does, rather than into whatever our output is.
		 */
		struct spawn_handle h = { "net", port };
		struct spawn_fd log[] = { { .fd = 0, .flags = O_RDONLY }, { .fd = 1, .flags = O_WRONLY },
					  { .fd = 2, .flags = O_WRONLY } };
		inet = spawnv_server("/sbin/inet", (char *[]){ "inet", NULL },
				     &(struct spawn_opts){ .ns = ns, .handles = &h, .nhandles = 1,
							   .fds = log, .nfds = 3 },
				     &ep);
		sys_handle_close(port);         /* (inet has its own) */
		long r = inet;
		if (inet < 0 || (r = mount_inet(ns, ep)) < 0 || (r = configure(ep)) < 0) {
			fprintf(stderr, "jail: its network: %s\n", strerror(-r));
			status = 1;
			goto out;
		}
	}
	int proc = spawnvp(argv[0], argv, &(struct spawn_opts){ .ns = ns });
	sys_handle_close(ns);                   /* (the command has its own) */
	if (proc < 0) {
		fprintf(stderr, "jail: %s: %s\n", argv[0], strerror(-proc));
		status = 127;
		goto out;
	}
	int s = proc_wait(proc);
	status = WIFSIGNALED(s) ? 128 + WTERMSIG(s) : WEXITSTATUS(s);
out:
	if (inet >= 0) {
		for (int i = 0; i < LINGER_S * 20 && sending(ep); i++)
			sys_sleep(50000000ull);
		sys_proc_kill(inet);
		proc_wait(inet);
	}
	return status;
}

int main(int argc, char **argv)
{
	int c;
	uint64_t n;
	while ((c = getopt(argc, argv, "+Xia:g:d:L:m:p:t:n:")) != -1) {
		switch (c) {
		case 'X':
			inside = true;
			break;
		case 'i':
			net = true;
			break;
		case 'a':
			net = true;
			if (!parse_cidr(optarg))
				return usage();
			break;
		case 'g':
			if (!parse_addr(optarg, &gateway))
				return usage();
			break;
		case 'd':
			if (!parse_addr(optarg, &dns))
				return usage();
			break;
		case 'L':
			if (!parse_link(optarg))
				return usage();
			break;
		case 'm':
			if (!parse_count(optarg, &limits.mem, true))
				return usage();
			break;
		case 'p':
		case 't':
			if (!parse_count(optarg, &n, false) || n > UINT32_MAX)
				return usage();
			*(c == 'p' ? &limits.procs : &limits.threads) = n;
			break;
		case 'n':
			if (npaths == MAX_PATHS)
				return usage();
			paths[npaths++] = optarg;
			break;
		default:
			return usage();
		}
	}
	if (optind == argc || !npaths || ((gateway || dns || bad_link) && !net))
		return usage();
	paths[npaths] = NULL;
	return inside ? run_inside(argv + optind) : outside(argc, argv);
}
