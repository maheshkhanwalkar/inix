# Per-process namespaces and /srv

A design note.  Status: implemented (December 2026).  The code is in
`servers/vfs/vfs.c` (the tables), `sbin/init/ns.c` (`/srv`),
`servers/authd/authd.c` (becoming someone), `lib/libc/syscall/path.c`
(`ns_fork`, `ns_new`, `ns_dup`, `ns_set`) and `bin/ns`; the kernel's
part, watched badges, is in `sys/kern/kern_ipc.c`.  `nstest` tests it.

## The problem

A process reaches the rest of the system in two ways, and both are
global:

- the **name service** (init, `sbin/init/ns.c`): a flat table from names
  (`inet`, `auth`, `blk/sd0p1`, ...) to handles.  Anyone may look any
  name up; only root may add one;
- the **VFS mount table** (`servers/vfs`): one for the whole system.
  Only root may mount or bind.

So every process sees everything, and only root can change what anyone
sees.  There is no way to run a program with less: no sandbox, no
private `/tmp`, no file system of one's own.

## The idea (from Plan 9)

Every process has a **namespace**: its own mount table, inherited by
its children, which it may change without affecting anyone else.  And
the namespace is how a process reaches **everything**, services
included: the name service becomes a directory, `/srv`, in it.

What a process cannot name, it cannot reach.  A sandbox is then just a
namespace with less in it, with no new mechanism in the kernel.

## Design

### A namespace is a badge on the VFS handle

Badges cannot be forged, and only the owner of an endpoint can mint
them.  So the VFS keeps one mount table per namespace, and the badge of
the handle a request comes on says which: **a handle to the VFS is a
namespace**.

- `BADGE_SERVICE` (the handle the VFS announces to init) is the
  **system namespace**, ns 0.  It is never freed.
- Other namespaces get badges `NS_BADGE + id | generation << 32`, the
  generation so that a namespace freed and its slot reused is never
  confused with the old one.

Every path request is resolved in the requester's namespace.  The
mount entries themselves (`struct mount`) are shared between namespaces
and counted (they are already, for unmounting under way).

### Making namespaces

Two new requests, on a namespace handle:

- `VFS_NS_FORK` -> a handle to a new namespace **layered** on this one.
  It starts empty and looks through to its parent: a path is resolved
  by the longest mount point of the child and its ancestors, and on a
  tie the child's wins.  So its own mounts and binds shadow the
  parent's, and it still sees what the parent mounts later (root's
  `mount /mnt`, for a user's session).
- `VFS_NS_NEW`, bulk `path\0path\0...` -> a handle to a new namespace
  **holding only those paths**, each bound at the same place from this
  one.  It has no parent.  A path may name a file as well as a
  directory (`/srv/pipe`), so a sandbox may keep single services.
  It has no root either: the directories above its mount points are
  made up (below).

`VFS_MOUNT`, `VFS_BIND` and `VFS_UNMOUNT` change the namespace they
come on.  In ns 0 they are root's alone, as now.  In any other they are
for whoever holds the handle: it is their own view.  A namespace may
unmount only its own entries, not its parent's.

This is safe because Inix has no set-user-id programs.  A privileged
program never runs in a namespace that someone less privileged built:

- `sudo`'s commands are started by authd, in authd's namespace (ns 0);
- becoming another user starts a fresh namespace (below).

### The name service is /srv

init's name service also becomes a small file server, mounted at `/srv`
in ns 0.  Its names are paths below it: `blk/sd0p1` is
`/srv/blk/sd0p1`, so `ls /srv` and `ls /srv/blk` list them.

Lookups go through the namespace.  The client side (`ns_lookup`,
`ns_register`, `ns_list` in libc) does not change: it sends the same
`NS_*` requests on the process's `ns` handle, which is now its
namespace's handle to the VFS.  The VFS resolves `/srv/<name>` in the
namespace and passes the request on to whatever is mounted there, with
the caller's credentials in front, as for any path request.  So:

- a namespace without `/srv/inet` cannot find the Internet server;
- a namespace may bind just `/srv/pipe` and `/srv/console`;
- a user may mount a server of their own at `/srv`, or below it, and
  give their own programs services of their choosing (to test, or to
  log what a program asks).  Only their own processes see it.

init's endpoint has several kinds of clients now, and the badge tells
them apart:

- `BADGE_SERVICE`: processes started before the VFS (the console, the
  seat, the keyboard driver, the VFS itself).  They may use the name
  service directly, with the caller's credentials from the kernel
  (none of them does now);
- `BADGE_MOUNT` (new, 2): the VFS alone, for `/srv`.  Requests carry
  the client's credentials in front of the path, which init trusts on
  this badge alone, as libfs does on its own service badge;
- `BADGE_CONTROL` (new, 3): the name `init`, which takes only
  `INIT_REBOOT` (root's).  `reboot()` looks it up, so it needs `/srv/init`;
- a badge for each directory of `/srv` opened, to read it with.

`vfs` is no longer a name: a process's VFS handle is its `ns` handle.
init starts the VFS right after the console and its input, mounts the
root and `/srv`, and then makes the VFS its own `ns` handle, so that
everything it starts after is in ns 0.  At shutdown it leaves `/srv`
mounted: it is busy shutting down, and there is nothing to write back.

A lookup that waits for a name holds one of the VFS's threads until the
name is registered, so users (not root) may have at most 8 waiting at
once, past which a lookup that would wait fails with `EAGAIN`.

### Starting processes

spawn passes the parent's `ns` handle to the child, as it does now.  A
new option, `spawn_opts.ns`, gives the child another namespace instead.

The process's own namespace can be changed with `ns_set(handle)`; then
Plan 9's `rfork(RFNAMEG)` is `ns_set(ns_fork())`.

New in libc (`<inix/server.h>`):

    int ns_fork(void);                      /* VFS_NS_FORK on ours */
    int ns_new(const char *const paths[]);  /* VFS_NS_NEW */
    int ns_dup(void);                       /* a copy of ours */
    int ns_set(int handle);                 /* make it ours */

### Becoming someone

`AUTH_BECOME` (login, su) now also gives the caller a fresh namespace,
and libc's `auth_become` makes it the process's own: a new one layered
on ns 0, for root too.
So:

- each login session has a namespace of its own: its mounts are its
  own, root's included, while ns 0's (made at boot, or with
  `sudo mount`, since sudo's commands run in ns 0) are seen by all;
- `su` run in a namespace that someone has changed (a different
  `/bin/sh` bound in, say) does not run the new user's shell through
  that change.

This cannot protect a password typed into a fake `su`.  Plan 9 cannot
either: that needs a trusted path, which is a separate problem.

### A session's /dev/tty and /tmp

After `auth_become`, login and su call `auth_session()`, which puts two
things in the new namespace, as Plan 9's sessions do:

- **`/dev/tty`**: the session's terminal (its descriptor 0, 1 or 2), so
  each session's `/dev/tty` is its own.  `/dev` is devfs, mounted by
  init, whose own `tty` is a stand-in that fails with `ENXIO`: what the
  servers, and the commands sudo runs, find there.
- **`/tmp`**: the user's own `$HOME/tmp` (made, mode 0700, if need be),
  bound over the system's.  Users cannot see, race or plant files in
  each other's temporary files.  A home of `/` (nobody's) keeps the
  system's.

The terminal is a **file mount**: `VFS_MOUNT` with `VFS_MOUNT_FILE` and
an open file's handle (`vfs_mount_file`).  Opening the path gives a copy
of the file (a `FILE_DUP` to its server, then the handle), and stat is
its `FILE_STAT`; nothing else may be done through the path.  The VFS's
own handle is not counted by the server, so it holds nothing open.  File
servers put a generation in each file's badge, so once the session's
terminal is closed the mount reaches nothing, even when its slot is
reused.

### When a namespace goes: badge release notifications (kernel)

The VFS must know when no handle with a namespace's badge is left, to
free the table and drop its mounts' references.  Nothing tells a server
that today.  (The same gap is why a process that dies without closing
its files leaves their references behind.)

A small kernel addition:

- `sys_handle_dup(ep, badge, HANDLE_WATCH)`: the owner mints a badge
  that the kernel **counts**.  Every handle with that badge, wherever it
  goes (copies, spawn, IPC transfers), adds one, and every close,
  including at exit, takes one away;
- when the count reaches zero, the badge is queued on the endpoint and
  its owner is sent a notification bit (`IPC_NOTIFY_RELEASED`);
- `sys_badge_released(ep, &badge)` -> 0 and the next released badge,
  or `-EAGAIN`.

Only watched badges are counted: a list on the endpoint, which is empty
(and costs nothing) for every endpoint but the VFS's.  Later, servers
of open files (pipes, sockets, libfs) can use it too and drop the files
of processes that died.

### Limits, since mounting no longer needs root

- **Hanging the VFS.**  A user may mount a server that never answers,
  and send it requests until all of the VFS's threads wait on it.  So
  a mount made outside ns 0 by someone other than root may have at most
  8 requests under way (a quarter of the threads); more fail with
  `EAGAIN`.  Mounts made by root are not limited.
- **Memory.**  At most 1024 namespaces, and 64 for each user.

### Union directories

`mount -a dir path` and `mount -p dir path` (`vfs_union` with
`VFS_BIND_AFTER` or `VFS_BIND_BEFORE`) make `path` a union of what it
shows and `dir`, behind or in front, as Plan 9's `bind -a` and `-b`.
A union is an entry of up to 8 directories (each a bind):

- **Below it**, a path goes to the first directory that has the path's
  first component, asked in turn with the caller's credentials.  If none
  has it, the first directory gets it, so new names are made there.
- **The union point itself** is the first directory's, for stat and the
  like.  Opened, it is a directory the VFS serves: it holds each
  directory open and lists them in turn, leaving out names an earlier
  one has (and the later ones' `.` and `..`).  The cookie is the
  directory's index in its top 8 bits and that directory's own cookie
  below, so a listing resumes with nothing kept between reads.  The
  open directory's handles are watched, like namespaces', so it is
  freed when the last is closed.
- **Binding a union** elsewhere copies it, and so does `ns_new`.
  Unmounting it takes the whole union away.

Each lookup below a union costs a lookup in each directory before the
one that has the name.

### Made-up directories

A namespace from `VFS_NS_NEW` has only the paths it kept, so without
help `/`, and `/srv` above `/srv/pipe`, would not be there: `ls /`
would fail, and a sandbox could not list the services it has.

So a path that no mount point is above, but that is above some mount
point of the namespace (or those it is layered on), is a directory the
VFS makes up:

- stat gives a directory, mode 0555, owned by root, its inode a hash of
  its path;
- opened, it lists `.`, `..` and the next component of each mount point
  below it, as the table is when it is opened (a directory the VFS
  serves, like a union's);
- a new name in it fails with `EROFS`, as do chmod, chown and utimes.

It is worked out from the table at each lookup, so a mount made later
in the namespace makes its parents too (`mount -b /tmp/x /a/b` makes
`/a`).  Other namespaces always have `/` mounted, so they never get
here, and a lookup that finds a mount point costs nothing more.  A
made-up directory cannot be bound elsewhere or kept by `ns_new`
(`EINVAL`): keep what is below it.

    $ ns -n /bin -n /tmp -n /srv/pipe sh
    $ ls /
    bin  srv  tmp
    $ ls /srv
    pipe

## What stays out, for now

- **Ctrl-C while a request waits on a server that hangs.**  The kernel
  holds the caller's signals while a server works on its call.
- **Remote namespaces** (exporting over the network).

## Tools

- `cat /proc/N/ns` lists process N's (see procfs(4)): its user's, or
  root's, to read.
- `mount` (no arguments) lists the caller's namespace.  `mount -b`
  binds in it, without root outside ns 0.  `sudo mount ...` changes
  ns 0, for everyone.
- `VFS_MOUNT_SERVICE` mounts a service's handle at a path, which then
  is a name, as those of init's `/srv` are: a lookup gives a copy of
  the handle.  jail(8) puts a jail's own inet at its `/srv/inet` so.
- `ns [-j] [-n path]... command [arg...]`: run a command in a new
  namespace, layered on ours, or with `-n` holding only the paths
  given.  `-j` (with `-n` only) also puts it in a process domain of its
  own (see kernel.md), which makes a jail: a namespace confines what a
  process can name, not what it can do to other processes by pid, nor
  root.

## How it was built

1. kernel: badge release notifications, with a test;
2. vfs: namespaces (tables, layering, `VFS_NS_FORK` and `VFS_NS_NEW`,
   who may change one, freeing on release, the limits), with libc's
   `ns_fork`, `ns_new`, `ns_set` and `spawn_opts.ns`;
3. `/srv`: init's name service as a file server, the VFS passing `NS_*`
   requests on, `ns` as the process's VFS handle;
4. authd: a fresh namespace when becoming someone;
5. `ns(1)`, the manual pages and the README.

Each step was a commit, tested on its own.
