/*
 * openpty: a pseudo-terminal from the pty server (found through the
 * name service), where musl opens /dev/ptmx.  The master is what a
 * terminal emulator reads and writes; the slave, the terminal, has no
 * name (name, if given, is made empty).
 */
#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <stdbool.h>
#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>

/* Close a served file's handle we have not made a descriptor of. */
static void drop(int h)
{
	struct ipc_msg m = { .tag = FILE_CLOSE };
	ipc_call(h, &m);
	sys_handle_close(h);
}

int openpty(int *pm, int *ps, char *name, const struct termios *tio, const struct winsize *ws)
{
	static int server;
	struct ipc_msg m;
	long r;

	/* (Again if the server had died.) */
	for (bool again = false;; again = true) {
		int h = ns_service(&server, "pty", false);
		if (h < 0) {
			errno = -h;
			return -1;
		}
		m = (struct ipc_msg){ .tag = PTY_OPEN };
		if ((r = ipc_rpc(h, &m)) >= 0)
			break;
		if (r != -EPIPE || again || !ns_service_lost(&server, h, "pty")) {
			errno = -r;
			return -1;
		}
	}
	int mh = m.w[3];
	m = (struct ipc_msg){ .tag = PTY_SLAVE };
	if ((r = ipc_rpc(mh, &m)) < 0) {
		drop(mh);
		errno = -r;
		return -1;
	}
	int sh = m.w[3];
	if ((*pm = handle_open(mh, O_RDWR)) < 0) {
		drop(mh);
		drop(sh);
		return -1;
	}
	if ((*ps = handle_open(sh, O_RDWR)) < 0) {
		close(*pm);
		drop(sh);
		return -1;
	}
	if (name)
		*name = '\0';
	if (tio)
		tcsetattr(*ps, TCSANOW, tio);
	if (ws)
		ioctl(*pm, TIOCSWINSZ, ws);
	return 0;
}
