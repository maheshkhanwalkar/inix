/*
 * The system's IPC protocols.  Message labels are grouped by protocol so
 * a message sent to the wrong kind of server is recognisably wrong.
 *
 * Conventions for every protocol: requests put their arguments in w[]
 * and bulk data; replies put the result in w[0], a value >= 0 or a
 * negative errno, and return data in bulk.  Handles travel in w[3] with
 * IPC_TAG_HANDLE.
 *
 * Servers hand out badged handles.  Badge BADGE_SERVICE marks a handle
 * to the service itself (what the name service gives out); other badges
 * identify server objects such as open files.  Badge 0 is never given
 * away, because an unbadged handle can mint badges.
 */
#ifndef _INIX_PROTO_H_
#define _INIX_PROTO_H_

#include <stdint.h>

#define BADGE_SERVICE   1

/*
 * Server start-up: a server spawned with spawn_server() sends its
 * endpoint (badged BADGE_SERVICE) to its parent's boot endpoint.
 */
#define SRV_ANNOUNCE    0x0010  /* w3: endpoint handle */

/*
 * Name service (init).  Names are bulk strings without a terminator.
 *
 * The names are files in /srv (share/doc/namespaces.md), and a process
 * sends these to its namespace, the VFS, which passes them on to what
 * is mounted at /srv/<name> for it: init's name service (on its
 * BADGE_MOUNT handle, with the caller's credentials in front as for any
 * file system), or a server of the process's own.  INIT_REBOOT goes to
 * the name "init" (badge BADGE_CONTROL).
 */
#define BADGE_MOUNT     2       /* init's handle for the VFS */
#define BADGE_CONTROL   3       /* init's handle for INIT_REBOOT */
#define NS_REGISTER     0x0100  /* bulk: name, w3: handle */
#define NS_LOOKUP       0x0101  /* bulk: name, w0: wait until registered -> w3: handle */
#define NS_LIST         0x0102  /* w0: index -> bulk: the name, -ENOENT past the end */
#define INIT_REBOOT     0x0103  /* w0: RB_* (<sys/reboot.h>): unmount all, then restart
				   or stop; root only, and no reply if it works */

/*
 * Files: what every open file, directory or device understands.
 * The badge of the handle identifies the open file.  A file is open
 * while anyone holds a handle to it: servers watch the badges
 * (<sys/ipc.h>), and the kernel tells them when the last handle goes,
 * closed or with its holder killed.  FILE_CLOSE only says that the
 * caller closes a descriptor of the file, which lets go of its POSIX
 * locks on it; it closes nothing, and libc sends it only from a process
 * that has set such locks.
 */
#define FILE_READ       0x0200  /* w0: offset, w1: length, w2: IO_NOWAIT -> bulk */
#define FILE_WRITE      0x0201  /* w0: offset (-1: append), w2: IO_NOWAIT, bulk
				   -> w0: bytes written */
#define FILE_STAT       0x0202  /* -> bulk: struct io_stat */
#define FILE_READDIR    0x0203  /* w0: cookie, w1: max bytes -> bulk: struct io_dirent...,
                                   w1: next cookie */
#define FILE_CLOSE      0x0204  /* the caller closes a descriptor of it (see above) */
#define FILE_TRUNCATE   0x0205  /* w0: length */
#define FILE_SYNC       0x0206
#define FILE_IOCTL      0x0207  /* w0: request, w1: argument -> w1, w2: results; or a
				   Linux request (_IOC) with its struct as bulk, there
				   and back as _IOC_DIR says, w2: IO_NOWAIT
				   (<inix/ioctl.h>) */
#define FILE_POLL       0x0209  /* w0: EPOLL* events (| POLL_EDGE), w1: bits, w2: watcher,
                                   w3: endpoint (with bits) -> w0: the events ready */
#define FILE_LOCK       0x020a  /* w0: IO_LOCK_*, w1: IO_LOCK_RD, _WR or _UN,
				   w2: start, w3: length (0: to the end) */
#define FILE_SEEK       0x020b  /* w0: offset, w1: SEEK_SET, _CUR or _END -> the position */
#define FILE_MAP        0x020c  /* w0: offset, w1: length, w2: PROT_READ | PROT_WRITE
				   (| FILE_MAP_COPY) -> w3: a memory object, w1: where
				   offset is in it */
#define FILE_WATCH      0x020d  /* w0: NOTIFY_* events wanted -> w3: a watch of the
				   file (below); on a watch, its events changed */

/*
 * IO_NOWAIT (O_NONBLOCK): a read or write that would wait fails with
 * EAGAIN instead, or a write puts in what fits now (but a pipe takes a
 * write of at most PIPE_BUF bytes whole or not at all).  Files that
 * never wait, such as disk files, ignore it.
 */
#define IO_NOWAIT       1

/*
 * IO_POSITION (in w2, with FILE_READ and FILE_WRITE): at the open
 * file's position rather than w0, moving it past what is read or
 * written (an append moves it to the end).  The reply has the new
 * position in w1, and IO_POSITION in w2 from a server that keeps
 * positions; one that does not uses w0.  Everyone holding the open file
 * (as a child given a descriptor does) shares its position, which is
 * how POSIX has an open file description's offset shared.  FILE_SEEK
 * sets and reads it.
 */
#define IO_POSITION     2

/*
 * FILE_LOCK: get (-> w0: the holder's pid, w1-w3: its lock, or w1
 * IO_LOCK_UN if nothing is in the way), set (EAGAIN if something is), or
 * set and wait until it can be.  The locks are the calling process's
 * (POSIX record locks), or with IO_LOCK_FILE the open file's (whole-file
 * locks, as flock); the two kinds do not conflict.  A process's locks go
 * when it closes the file or dies, an open file's when it is closed.
 */
#define IO_LOCK_GET     0
#define IO_LOCK_SET     1
#define IO_LOCK_WAIT    2
#define IO_LOCK_OP      3
#define IO_LOCK_FILE    4
#define IO_LOCK_RD      0       /* (F_RDLCK, F_WRLCK, F_UNLCK as Linux has them) */
#define IO_LOCK_WR      1
#define IO_LOCK_UN      2

/*
 * FILE_POLL: which of the events (<sys/epoll.h>: EPOLLIN, EPOLLOUT, and
 * always EPOLLERR and EPOLLHUP) have happened.  With bits, and none
 * has, the server also watches the
 * file for the caller and, the first time one happens, sends the bits
 * to the endpoint as a notification (once: the watch is then gone).
 * 'watcher' names the caller's watch on this file: a new FILE_POLL
 * replaces it, one without bits just removes it.  POLL_EDGE watches even
 * when events are ready, for the next thing to happen.  A server that
 * does not understand FILE_POLL has files that never wait.
 */
#define POLL_EDGE       0x10000

/*
 * FILE_MAP: memory the file is, for mmap(MAP_SHARED): a device's
 * buffer, which the server keeps in a memory object (<sys/memobj.h>)
 * and gives a handle to, read-only (MEMOBJ_RDONLY) unless PROT_WRITE
 * was asked for and allowed.  The offset in it is page aligned.  Files
 * whose server does not understand it (ENOSYS) are copied instead,
 * where a copy will do: mapped privately, or read only.
 *
 * With FILE_MAP_COPY, the object is to be copied (vm_map_copy): a
 * read-only handle to the file's contents as they are now, which no
 * later write changes.  So a disk file's server (libfs) gives the
 * object for every process mapping a program or library, which share
 * its pages; it answers nothing else.
 */
#define FILE_MAP_COPY   0x100

/* FILE_IOCTL requests. */
#define IOCTL_TTY_SIZE  1       /* -> w1: columns, w2: rows, w3: TTY_NO_ONLCR or 0 */
#define IOCTL_TTY_RAW   2       /* w1: 1 raw, 0 cooked (line editing, echo) */
#define IOCTL_TTY_SETPGRP 3     /* w1: the foreground process group (gets ^C) */
#define IOCTL_TTY_GETPGRP 4     /* -> w1: the foreground process group */
#define IOCTL_TTY_SETSIZE 5     /* w1: columns, w2: rows (a pty's master) */
#define IOCTL_TTY_ONLCR 6       /* w1: 1 output's newlines are \r\n (the default), 0 not */
#define TTY_NO_ONLCR    1       /* (IOCTL_TTY_SIZE's w3: newlines are left alone) */

/*
 * A file's status as FILE_STAT, VFS_STAT and VFS_LSTAT return it, and
 * its file system's as VFS_STATFS does (<inix/iostat.h> makes them of
 * a struct stat and struct statvfs).
 */
struct io_stat {
	uint64_t dev, ino;
	uint32_t mode, nlink;
	uint32_t uid, gid;
	uint64_t rdev;
	int64_t size;
	int64_t blksize;
	int64_t blocks;             /* 512 byte units */
	int64_t atime, mtime, ctime;
};

struct io_statvfs {
	uint64_t bsize;             /* preferred I/O size */
	uint64_t frsize;            /* the unit of the block counts */
	uint64_t blocks, bfree, bavail;
	uint64_t files, ffree, favail;
	uint64_t fsid;
	uint64_t flag;              /* ST_RDONLY 1, ST_NOSUID 2 */
	uint64_t namemax;
};

/* Directory entries as FILE_READDIR returns them, 8 byte aligned. */
struct io_dirent {
	unsigned long long ino;
	unsigned short reclen;      /* size of this record */
	unsigned char type;         /* DT_* (<dirent.h>) */
	unsigned char namelen;
	char name[];                /* not terminated */
};

/*
 * Watches (FILE_WATCH): a file's changes, or a directory's and its
 * entries', as they happen, for inotify (libc).  A watch is a handle of
 * its own, as long as it is held: FILE_READ of it gives the events that
 * have come, whole records as many as fit (EAGAIN if none: it never
 * waits; EINVAL if the first does not fit), and FILE_POLL says when
 * there are some.  The events
 * are inotify's (Linux's IN_* values, <sys/inotify.h>), and a record is
 * struct inotify_event's: wd (0 here: the reader's to fill), mask, cookie
 * (pairing a rename's MOVED_FROM and MOVED_TO) and the name's length,
 * then the name, of an entry of a directory watched, terminated and
 * padded to 4 bytes.  When the watched file goes (deleted, or its file
 * system unmounted) the last event is NOTIFY_IGNORED.  Events that do
 * not fit in what is kept unread are lost, NOTIFY_Q_OVERFLOW in their
 * place.  A file system that does not keep watches answers
 * FILE_WATCH with ENOSYS.  (Not reported: IN_ACCESS, IN_OPEN and
 * IN_CLOSE_NOWRITE.)
 */
#define NOTIFY_MODIFY       0x00000002  /* written, or truncated */
#define NOTIFY_ATTRIB       0x00000004  /* mode, owner or times changed */
#define NOTIFY_CLOSE_WRITE  0x00000008  /* opened for writing, now closed */
#define NOTIFY_MOVED_FROM   0x00000040  /* an entry renamed: its old name */
#define NOTIFY_MOVED_TO     0x00000080  /* ... and its new (the same cookie) */
#define NOTIFY_CREATE       0x00000100  /* an entry made */
#define NOTIFY_DELETE       0x00000200  /* an entry removed */
#define NOTIFY_DELETE_SELF  0x00000400  /* the file watched, deleted */
#define NOTIFY_MOVE_SELF    0x00000800  /* the file watched, renamed */
#define NOTIFY_UNMOUNT      0x00002000  /* its file system is going */
#define NOTIFY_Q_OVERFLOW   0x00004000  /* events were lost */
#define NOTIFY_IGNORED      0x00008000  /* the watch is over */
#define NOTIFY_ONESHOT      0x80000000  /* (wanted) only the first event */
#define NOTIFY_ISDIR        0x40000000  /* (in an event) the entry is a directory */
#define NOTIFY_EVENTS       0x00000fff  /* the events a watch may want */

struct io_notify {
	int wd;
	unsigned mask, cookie, len; /* len: of name, padded */
	char name[];
};

/*
 * File systems and the VFS.  Paths are bulk strings: absolute for the
 * VFS, relative to the file system root for a file system server.
 *
 * The VFS asks the kernel who each client is and passes path requests
 * on with the client's credentials (struct cred, <sys/ucred.h>) in front
 * of the path; file systems check permissions against them.  They can
 * trust them because only the VFS holds a handle to their service.
 *
 * A handle to the VFS is a namespace (share/doc/namespaces.md): its
 * badge says which mount table the request's paths are resolved in.
 * BADGE_SERVICE is the system's; VFS_NS_FORK and VFS_NS_NEW make
 * others.  Mounting, binding and unmounting change the namespace they
 * come on: root's alone in the system's, anyone's who holds it in the
 * others.  A namespace goes when no handle to it is left.
 *
 * Symbolic links are followed by the VFS, so that a link may lead to
 * another file system.  A file system that meets one on a path answers
 * FS_FOLLOW, with the link's target as bulk data, in w1 how many
 * components of the path come after the link, and in w2 which path of
 * the request it was on (0, or 1 for the second of rename and link).
 * The VFS puts the target in the link's place and asks again.  Links
 * on the way to a node are always followed, and the last component is
 * followed by open (unless O_NOFOLLOW, or O_CREAT with O_EXCL), stat,
 * chmod and chown.
 */
#define VFS_OPEN        0x0300  /* bulk: path, w0: flags, w1: mode -> w3: file handle */
#define VFS_MOUNT       0x0301  /* bulk: "path\0description", w3: file system handle;
				   w0: VFS_MOUNT_FILE: an open file instead, shown at
				   path itself (open gives a copy, stat its status);
				   VFS_MOUNT_SERVICE: a service's handle; with
				   VFS_MOUNT_REPLACE, in place of what is mounted
				   there (the root on disk over the initrd's) */
#define VFS_UNMOUNT     0x0302  /* bulk: path, w0: 1 to unmount even with files open */
#define VFS_UNLINK      0x0303  /* bulk: path */
#define VFS_MKDIR       0x0304  /* bulk: path, w1: mode */
#define VFS_RMDIR       0x0305  /* bulk: path */
#define VFS_RENAME      0x0306  /* bulk: "old\0new" */
#define VFS_STATFS      0x0307  /* bulk: path -> bulk: struct io_statvfs */
#define VFS_MOUNTS      0x0308  /* w0: index, w1: pid (0: ours) -> bulk:
				   "path\0description", of the namespace of
				   process pid (its user's or root's to see) */
#define VFS_STAT        0x0309  /* bulk: path -> bulk: struct io_stat */
#define VFS_CHMOD       0x030a  /* bulk: path, w1: mode */
#define VFS_CHOWN       0x030b  /* bulk: path, w0: uid, w1: gid (either -1:
				   unchanged), w2: IO_NOFOLLOW for a link itself */
#define VFS_BIND        0x030c  /* bulk: "path\0directory": show directory at path too;
				   w0: 0 in place of what is there, or
				   VFS_BIND_BEFORE or _AFTER: in a union with it */
#define VFS_LSTAT       0x030d  /* bulk: path -> bulk: struct io_stat (of a link itself) */
#define VFS_READLINK    0x030e  /* bulk: path -> w0: length, bulk: a link's target */
#define VFS_SYMLINK     0x030f  /* bulk: "path\0target": make a symbolic link */
#define VFS_LINK        0x0310  /* bulk: "old\0new": another name for old (a hard link) */
#define VFS_UTIMES      0x0311  /* bulk: path, w0: atime, w1: mtime (seconds, or IO_TIME_*),
				   w2: IO_NOFOLLOW (of a link itself) */
#define VFS_NS_FORK     0x0312  /* -> w3: a new namespace, layered on this one: it sees
				   through to it, and its own entries shadow it */
#define VFS_NS_NEW      0x0313  /* bulk: "path\0path..." -> w3: a new namespace with only
				   those paths, each bound where it is in this one */
#define VFS_SYNC        0x0314  /* write back every file system this namespace sees
				   (FILE_SYNC to each), as sync(2) */
#define VFS_REMOUNT     0x0315  /* bulk: path: the file system mounted there, read-only,
				   made writable in place (mount -u); to the file
				   system, no path */

/*
 * VFS_UTIMES's times: the time now (which whoever may write the file may
 * set), or the time unchanged.  Others are for the owner and root.
 */
#define IO_TIME_NOW     INT64_MIN
#define IO_TIME_OMIT    (INT64_MIN + 1)
#define IO_NOFOLLOW     1

#define VFS_MOUNT_FILE  1
#define VFS_MOUNT_SERVICE 2     /* a service's handle, shown at path itself as a
				   name in /srv is (NS_LOOKUP there gives a copy) */
#define VFS_MOUNT_REPLACE 0x100 /* (or'ed in) the old mount let go, its server told to go */
#define VFS_BIND_BEFORE 1       /* in front: searched first, and new names made there */
#define VFS_BIND_AFTER  2       /* behind */

#define FS_FOLLOW       (-512)  /* (an answer, not an error: see above) */

/*
 * Authentication (authd).  Strings are '\0'-separated in the bulk data.
 * A password sent is always checked; root may leave it out.
 */
#define AUTH_BECOME     0x0700  /* bulk: "user[\0password]": the caller becomes user */
#define AUTH_PASSWD     0x0701  /* bulk: "user\0new[\0old]": change a password */
#define AUTH_CHECK      0x0705  /* bulk: "user\0password": is it theirs? (root's, or theirs) */
/*
 * sudo (servers/authd/sudo.c).  The caller's descriptors 0-2 come first,
 * one each (a message carries one handle); then AUTH_SUDO_RUN, answered
 * with the process id and handle of the command authd started, or
 * EPERM (no rule allows it), EAGAIN (send the password too) or EACCES.
 */
#define AUTH_SUDO_FD    0x0702  /* w0: fd | SUDO_FD_*, w1: flags, w2: offset; its handle */
#define AUTH_SUDO_RUN   0x0703  /* bulk: "user\0password\0cwd\0TERM\0path\0argv..."; w0: our
				   process group, w1: the fds sent (bits) -> pid, a process handle */
#define AUTH_SUDO_LIST  0x0704  /* -> bulk: the rules for the caller, one a line */
#define SUDO_FD_MEMOBJ  0x100   /* (AUTH_SUDO_FD) the handle is a memory object's */
#define SUDO_FD_KLOG    0x200   /* ... a log handle */
#define SUDO_FD_NUM     0xff

/*
 * The time server (timed, /srv/time), which alone changes the time of
 * day (<inix/sys/clock.h>); changes are the machine's root's to ask for.
 * NTP servers are named "host[:port]".  Results are struct time_status
 * (<inix/timed.h>).
 */
#define TIME_SET        0x0f00  /* w0: the time of day (ns since 1970): step to it */
#define TIME_ADJUST     0x0f01  /* w0: ns, w1: CLOCK_STEP or CLOCK_SLEW -> w1: the
				   slew that was left (ns) */
#define TIME_SYNC       0x0f02  /* bulk: an NTP server, w0: TIME_* -> bulk: how it went */
#define TIME_STATUS     0x0f03  /* -> bulk: the clock and the last synchronization */

#define TIME_QUERY      1       /* TIME_SYNC: only ask; change nothing */
#define TIME_FORCE_STEP 2       /* ... step, however small the offset */

/*
 * cron (/srv/cron): users' crontabs (crontab(5)), which cron keeps in
 * /var/cron/tabs.  Each user may read and change their own, and the
 * machine's root anyone's.  The user is named first in the bulk data.
 */
#define CRON_GET        0x1000  /* bulk: user -> bulk: the crontab (ENOENT: none) */
#define CRON_PUT        0x1001  /* bulk: "user\0crontab" -> w1: the first bad line (EINVAL) */
#define CRON_REMOVE     0x1002  /* bulk: user */

/*
 * Network interfaces.  Ethernet drivers register each controller as
 * nic/en0, ...; the switch (servers/switch) attaches to them and
 * registers a port of its own for each as net/en0, ..., with the
 * controller's address, for the Internet server, and makes more ports
 * on request, each with an address of its own (SWITCH_PORT: a jail's).
 * An interface has one client, which attaches with an endpoint to be
 * notified on when frames come in, then fetches them in batches.
 * Frames are without the FCS.
 */
#define NET_INFO        0x0800  /* -> w0: link up, w1: MTU, w2: MAC (byte 0 lowest) */
#define NET_ATTACH      0x0801  /* w3: endpoint, w0: bits to notify it with,
				   w1: NET_PROMISC: frames for any address too */
#define NET_SEND        0x0802  /* bulk: one frame */
#define NET_RECV        0x0803  /* -> w1: frames, bulk: each a uint16_t length and the
				   frame, padded to an even length; w0: 0 if none */
#define NET_PROMISC     1

/*
 * Wireless interfaces (<inix/wlan.h>): a driver registers each as
 * wlan/wl0, ..., besides nic/wl0, ... for the frames, which are
 * Ethernet frames there as on any interface.  It scans and joins
 * networks; the keys are a supplicant's work (wpa_supplicant, a port),
 * which speaks EAPOL through WLAN_EAPOL and WLAN_EVENTS, sets the keys,
 * and opens the port: then the link is up, and frames go through nic/.
 * Anyone may ask WLAN_SCAN and WLAN_STATUS; the rest is root's.
 */
#define WLAN_SCAN       0x1100  /* scan now (a few seconds) -> w1: networks, bulk: each a
				   struct wlan_bss and its elements, padded to 4 bytes */
#define WLAN_STATUS     0x1101  /* -> bulk: struct wlan_status */
#define WLAN_ASSOC      0x1102  /* bulk: struct wlan_assoc and the elements for the
				   request (a second or so): -> w1: the 802.11 status
				   code if refused; WLAN_EV_ASSOC or _REJECT follows */
#define WLAN_DISCONNECT 0x1103  /* w0: 802.11 reason code */
#define WLAN_SETKEY     0x1104  /* bulk: struct wlan_key */
#define WLAN_SETPORT    0x1105  /* w0: 1 to open the port (the link up), 0 to close it */
#define WLAN_EAPOL      0x1106  /* w0: WLAN_TX_*, bulk: an Ethernet frame (EAPOL), sent
				   whether the port is open or not */
#define WLAN_ATTACH     0x1107  /* w3: endpoint, w0: bits to notify it with of events */
#define WLAN_EVENTS     0x1108  /* -> w1: events, bulk: each a struct wlan_event and
				   its data, padded to 4 bytes */

#define SWITCH_PORT     0x0c00  /* w0: the interface's index (0: the first) -> w3: a new
				   port, w2: its MAC; gone when its handles are (root) */
/*
 * On a port: make its link a bad one, for testing (netem's job on
 * Linux).  Frames to and from the port are lost, duplicated or held
 * back (reordered: overtaken by those after them) at random, each so
 * many in a million, and delayed each way.  The randomness starts from
 * the seed given, so a run can be repeated.  All 0: a good link again.
 */
#define SWITCH_IMPAIR   0x0c01  /* w0: loss, w1: duplicates, w2: reordered (each per
				   million frames), w3: delay (µs each way) | seed << 32 */

/*
 * The Internet server (inet).  INET_SOCKET makes a socket, which is an
 * open file: FILE_READ and FILE_WRITE receive and send on it, and
 * FILE_STAT works as on any file.  An address
 * travels in three words, as a struct inet_addr (<inix/inet.h>).
 * Requests that wait (receiving, sending into a full buffer, accepting,
 * connecting) are answered when they can be.
 */
#define INET_SOCKET     0x0900  /* w0: SOCK_STREAM or SOCK_DGRAM, w1: protocol,
				   w2: AF_INET or AF_INET6 -> w3: socket handle */
#define INET_IFLIST     0x0901  /* w0: index -> bulk: struct inet_if; -ENOENT past the end */
#define INET_IFSET      0x0902  /* bulk: struct inet_if, chosen by name: flags, address
				   and mask (root) */
#define INET_CONF       0x0903  /* -> bulk: struct inet_conf */
#define INET_SETCONF    0x0904  /* bulk: struct inet_conf (root) */
#define INET_SOCKLIST   0x0905  /* w0: index -> bulk: struct inet_sockinfo, w1: next index */

#define SOCK_BIND       0x0910  /* w0-w2: address */
#define SOCK_CONNECT    0x0911  /* w0-w2: address (AF_UNSPEC: dissolve a datagram one) */
#define SOCK_LISTEN     0x0912  /* w0: backlog */
#define SOCK_ACCEPT     0x0913  /* -> w3: the connection's socket handle,
				   bulk: its address (struct inet_addr) */
#define SOCK_SEND       0x0914  /* w0: MSG_* flags, w1-w3: address (AF_UNSPEC: the
				   connected one), bulk: data -> w0: bytes sent */
#define SOCK_RECV       0x0915  /* w0: MSG_* flags, w1: most bytes -> bulk: data,
				   w1-w3: sender's address */
#define SOCK_SHUTDOWN   0x0916  /* w0: SHUT_* */
#define SOCK_NAME       0x0917  /* w0: 0 for ours, 1 for the peer's -> w1-w3: address */
#define SOCK_SETOPT     0x0918  /* w0: level, w1: option, w2: value (times in µs) */
#define SOCK_GETOPT     0x0919  /* w0: level, w1: option -> w1: value */

/*
 * Local sockets (the local server, AF_UNIX).  LOCAL_SOCKET makes a
 * socket, an open file of the server as the Internet server's are, and
 * the SOCK_* requests work on it, but an address is a name, which
 * travels as bulk data: an absolute path, or an abstract name (a NUL
 * byte first), of at most LOCAL_NAME_MAX bytes.  The server keeps the
 * names, not a file system: a name goes when its socket is closed.
 *
 *   SOCK_BIND, SOCK_CONNECT  bulk: the name (connect, none: dissolve a
 *                            datagram association); w0: MSG_DONTWAIT
 *   SOCK_ACCEPT              w0: MSG_DONTWAIT -> w3: the connection's
 *                            socket handle, bulk: the peer's name
 *   SOCK_SEND                w0: MSG_*, w1: length of the destination's
 *                            name (0: the connected one), bulk: the
 *                            name, then the data -> w0: bytes sent
 *   SOCK_RECV                w0: MSG_* | SOCK_RECV_NAME, w1: most bytes
 *                            -> bulk: the data; with SOCK_RECV_NAME, the
 *                            sender's name first, w1: its length
 *   SOCK_NAME                w0: 0 ours, 1 the peer's -> bulk: the name
 *   SOCK_GETOPT SO_PEERCRED  -> w1: pid, w2: uid, w3: gid of the peer
 *
 * Descriptors pass (SCM_RIGHTS) as handles.  The sender gives each to
 * the server first (SOCK_PASSFD), then sends the data with w2 the
 * number of them: they go with its first byte, which a stream's receive
 * reads apart from what came before it.  A receive with SOCK_RECV_RIGHTS
 * is told in w2 how many came with what it read, and takes each with
 * SOCK_TAKEFD; any other read closes them.  The three words that go
 * with each are libc's (what makes the handle a descriptor).
 *
 *   SOCK_PASSFD              w0-w2: words to keep with it, w3: the
 *                            handle; without one, those given and not
 *                            yet sent are dropped
 *   SOCK_TAKEFD              -> w0-w2: its words, w3: the handle;
 *                            -ENOENT if none is left
 */
#define LOCAL_SOCKET    0x0e00  /* w0: SOCK_STREAM, SOCK_DGRAM or SOCK_SEQPACKET
				   -> w3: socket handle */
#define LOCAL_PAIR      0x0e01  /* on a new socket -> w3: another, connected to it */
#define LOCAL_NAME_MAX  108     /* (sun_path) */
#define SOCK_PASSFD     0x0e02
#define SOCK_TAKEFD     0x0e03
#define SOCK_RECV_NAME  (1ull << 40)
#define SOCK_RECV_RIGHTS (1ull << 41)
#define LOCAL_MAX_RIGHTS 253    /* descriptors given and not yet received, per socket */

/*
 * PCI (the pci server), for drivers.  PCI_FIND gives out each function
 * to one driver at a time, until it gives it back with PCI_RELEASE; the
 * badge of the handle it returns selects the function in the other
 * requests.  Configuration
 * space reads are free, but writes reach only the command register and
 * the function specific registers (0x40 up), so a driver cannot move its
 * registers or take another function's.  Registers are 1, 2 or 4 bytes
 * wide, aligned to their width.
 */
#define PCI_FIND        0x0a00  /* w0: class, w1: subclass, w2: prog if (-1: any),
				   w3: first index to look at -> w3: function handle,
				   w1: vendor | device << 16 | class << 32 |
				   subclass << 40 | prog if << 48, w2: bus << 16 |
				   device << 8 | function | index << 32;
				   -ENOENT if no function is left */
#define PCI_READ        0x0a01  /* w0: register, w1: width -> w1: value */
#define PCI_WRITE       0x0a02  /* w0: register, w1: width, w2: value */
#define PCI_BAR         0x0a03  /* w0: BAR index -> w3: a device resource for it
				   (memory or I/O ports), w1: address, w2: size */
#define PCI_MSI         0x0a04  /* w3: endpoint, w0: bits: deliver the function's
				   interrupt there as a notification, through MSI
				   (or MSI-X's first vector) */
#define PCI_RELEASE     0x0a05  /* give the function back */
#define PCI_DEVICE      0x0a06  /* -> w3: a device resource naming the function
				   (DEVRES_PCI), for vm_alloc_dma */
#define PCI_LIST        0x0a07  /* -> bulk: every function, bridges too, as struct
				   pci_info (<inix/pci.h>); the result: how many */
#define PCI_VBT         0x0a08  /* -> bulk: an Intel GPU's Video BIOS Table, which
				   the firmware left in its OpRegion; the result:
				   its length (-ENODEV: none) */

/* Block devices.  The badge selects the device (a disk or partition). */
#define BLK_INFO        0x0400  /* -> w1: sectors, w2: sector size, bulk: description */
#define BLK_READ        0x0401  /* w0: first sector, w1: count -> bulk */
#define BLK_WRITE       0x0402  /* w0: first sector, w1: count, bulk */
#define BLK_SYNC        0x0403  /* write the disk's cache to the medium */
#define BLK_CLAIM       0x0404  /* -> w3: a handle to the device, ours alone to write:
				   -EBUSY if it, or a device overlapping it, is
				   claimed already.  Until the handle's last copy is
				   closed, other claims of it or of what overlaps it
				   fail, and so do writes through other handles */
#define BLK_RESCAN      0x0405  /* a whole disk's: read its partition table again
				   (root's; -EBUSY while anything on it is claimed) */

/* Pipes (the pipe server). */
#define PIPE_CREATE     0x0600  /* -> w3: read end handle, w1: pipe id */
#define PIPE_WRITER     0x0601  /* on the read end -> w3: write end handle */
#define PIPE_EVENTFD    0x0602  /* w0: count, w1: PIPE_EVENT_* -> w3: an eventfd's
				   handle (FILE_READ, FILE_WRITE of 8 bytes) */
#define  PIPE_EVENT_SEMAPHORE 1 /* a read takes one (EFD_SEMAPHORE) */

/*
 * Pseudo-terminals (the pty server): the master is read and written by
 * a terminal emulator; the slave is a terminal (FILE_IOCTL: IOCTL_TTY_*).
 */
#define PTY_OPEN        0x0d00  /* -> w3: a master handle, w1: pty number */
#define PTY_SLAVE       0x0d01  /* on the master -> w3: a slave handle */

/*
 * The console: terminals 0 to n - 1, each a badged handle; the service
 * handle, which only root may use, is terminal 0 too.  Terminal 0 is
 * also the serial line.  These go on the service handle.
 */
#define CON_OPEN        0x0502  /* w0: terminal -> w3: a handle to it (an open file) */
#define CON_TERMS       0x0503  /* -> w0: how many terminals there are */
#define CON_SEAT        0x0505  /* w3: a session of the seat: take keyboard input from it */
#define CON_DISPLAY     0x0506  /* w3: a graphics card (an open /dev/dri/card0): draw the
				   terminals on it (servers/console) */

/*
 * The seat (servers/seat): the input devices, and which session has
 * them: the console, which owns virtual terminals,
 * numbered from 1; the one shown has the input.  Events are struct
 * input_event (<inix/input.h>).  On the service handle (root's):
 */
#define SEAT_DRIVER     0x0b00  /* -> w3: a handle for an input driver */
#define SEAT_SESSION    0x0b01  /* w0: first terminal, w1: how many (0: a monitor, which
				   sees every device's events), w2: SEAT_QUIET -> w3: a
				   session handle (it lasts while a handle to it does) */
#define SEAT_QUIET      1       /* SEAT_SESSION: told of the screen alone (EV_SEAT) */
#define SEAT_KEYMAP     0x0b06  /* bulk: the keymap for every session (keymap(5)) -> w1:
				   the line of an error */
/* On a driver's handle: */
#define SEAT_EVENTS     0x0b02  /* bulk: events */
/* On a session's handle: */
#define SEAT_ATTACH     0x0b03  /* w3: endpoint, w0: bits: notify it there when there
				   are events to fetch */
#define SEAT_FETCH      0x0b04  /* -> bulk: events (as many as fit) */
#define SEAT_ACTIVATE   0x0b05  /* w0: terminal: show it (-ENXIO: no session has it);
				   on the service handle too */
#define SEAT_GET_KEYMAP 0x0b07  /* -> bulk: the keymap (none: the built-in US one) */

/*
 * Services (svcd, /srv/svc): the daemons /etc/svc.conf lists, kept
 * running.  A service's name in the bulk data; answers are text, for
 * svc(8).  All but SVC_STATUS are the machine's root's.
 */
#define SVC_STATUS      0x1200  /* bulk: a name, or none for all -> bulk: a line each */
#define SVC_START       0x1201  /* bulk: name */
#define SVC_STOP        0x1202  /* bulk: name (SIGTERM; SIGKILL after 10 s) */
#define SVC_RESTART     0x1203  /* bulk: name */
#define SVC_RELOAD      0x1204  /* read /etc/svc.conf again -> bulk: what changed */
#define SVC_SHUTDOWN    0x1205  /* stop them all (shutdown(8)), answered once they are */

#endif
