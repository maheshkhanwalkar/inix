# Chapter 14. Namespaces

## 14.1. Synopsis

Every Inix process reaches files and services alike through its own
*namespace*, a mount table it inherits and may change.  The idea is
Plan 9's.  This chapter describes the design: the problem it solves,
how the VFS keeps namespaces, how `/srv` makes services part of them,
how login sessions, unions and made-up directories work, and the
limits that make it safe to let anyone mount.

After reading this chapter, you will know:

- why namespaces replace a global name service and mount table;
- how a namespace is represented, made, layered and freed;
- how `/srv` lookups go through the caller's namespace;
- what a login session's namespace holds, and why becoming another
  user always starts a fresh one;
- how union directories and made-up directories work;
- what keeps unprivileged mounts from harming the system.

Chapter 8 shows namespaces in use.  The code is in `servers/vfs/vfs.c`
(the tables), `sbin/init/ns.c` (`/srv`), `servers/authd/authd.c`
(becoming someone), `lib/libc/syscall/path.c` (`ns_fork`, `ns_new`,
`ns_dup`, `ns_set`) and `bin/ns`; the kernel's part, watched badges, is
in `sys/kern/kern_ipc.c`.  `tools/test/nstest` tests it.

## 14.2. The problem

A process reaches the rest of the system in two ways: by name, through
the name service, and by path, through the VFS's mount table.  If both
are global, every process sees everything, and only root can change
what anyone sees.  There is then no way to run a program with less: no
sandbox, no private `/tmp`, no file system of one's own.

## 14.3. The idea

Every process has a **namespace**: its own mount table, inherited by
its children, which it may change without affecting anyone else.  And
the namespace is how a process reaches **everything**, services
included: the name service is a directory, `/srv`, in it.

What a process cannot name, it cannot reach.  A sandbox is then just a
namespace with less in it, with no new mechanism in the kernel.

## 14.4. A namespace is a badge on the VFS handle

Badges cannot be forged, and only the owner of an endpoint can mint
them.  So the VFS keeps one mount table per namespace, and the badge of
the handle a request comes on says which: **a handle to the VFS is a
namespace**.

- `BADGE_SERVICE`, the handle the VFS announces to init, is the
  **system namespace**, ns 0.  It is never freed.
- Other namespaces get badges `NS_BADGE + id | generation << 32`, the
  generation so that a namespace freed and its slot reused is never
  confused with the old one.

Every path request is resolved in the requester's namespace.  The
mount entries themselves (`struct mount`) are shared between namespaces
and reference-counted.

### 14.4.1. Making namespaces

Two requests, on a namespace handle, make new ones:

- `VFS_NS_FORK` returns a handle to a new namespace **layered** on this
  one.  It starts empty and looks through to its parent: a path is
  resolved by the longest mount point of the child and its ancestors,
  and on a tie the child's wins.  So its own mounts and binds shadow the
  parent's, and it still sees what the parent mounts later (root's
  `sudo mount /mnt`, for a user's session).
- `VFS_NS_NEW`, with bulk data `path\0path\0...`, returns a handle to a
  new namespace **holding only those paths**, each bound at the same
  place from this one.  It has no parent.  A path may name a file as
  well as a directory (`/srv/pipe`), so a sandbox may keep single
  services.  It has no root either: the directories above its mount
  points are made up (Section 14.8).

`VFS_MOUNT`, `VFS_BIND` and `VFS_UNMOUNT` change the namespace they
come on.  In ns 0 they are root's alone.  In any other they are for
whoever holds the handle: it is their own view.  A namespace may
unmount only its own entries, not its parent's.

This is safe because Inix has no set-user-id programs.  A privileged
program never runs in a namespace that someone less privileged built:
`sudo`'s commands are started by authd, in authd's namespace, and
becoming another user starts a fresh namespace (Section 14.6).  On a
Unix with set-user-id programs, letting users rearrange the files a
privileged program sees would be a classic hole, which is why Linux
restricts unprivileged mount namespaces.

### 14.4.2. The C library's calls

    int ns_fork(void);                      /* VFS_NS_FORK on ours */
    int ns_new(const char *const paths[]);  /* VFS_NS_NEW */
    int ns_dup(void);                       /* a copy of ours */
    int ns_set(int handle);                 /* make it ours */

`spawn` passes the parent's `ns` handle to the child, unless
`spawn_opts.ns` gives another.  Plan 9's `rfork(RFNAMEG)` is
`ns_set(ns_fork())`.

## 14.5. The name service is /srv

init's name service is also a small file server, mounted at `/srv` in
ns 0.  Its names are paths below it: `blk/sd0p1` is `/srv/blk/sd0p1`.

Lookups go through the namespace.  The client side (`ns_lookup`,
`ns_register`, `ns_list`) sends `NS_*` requests on the process's `ns`
handle.  The VFS resolves `/srv/<name>` in the namespace and passes the
request on to whatever is mounted there, with the caller's credentials
in front, as for any path request.  So:

- a namespace without `/srv/inet` cannot find the Internet server;
- a namespace may bind just `/srv/pipe` and `/srv/console`;
- a user may mount a server of their own at `/srv`, or below it, to give
  their own programs services of their choosing, to test them or to log
  what a program asks.  Only their own processes see it.

init's endpoint has several kinds of clients, told apart by badge:

- `BADGE_SERVICE`: processes started before the VFS (the console, the
  seat, the keyboard driver, the VFS itself);
- `BADGE_MOUNT`: the VFS alone, for `/srv`.  Requests carry the
  client's credentials in front of the path, which init trusts on this
  badge alone, as libfs does on its service badge;
- `BADGE_CONTROL`: the name `init`, which takes only `INIT_REBOOT`
  (root's);
- a badge for each directory of `/srv` opened, to read it with.

`VFS_MOUNT_SERVICE` mounts a service's handle at a path, which then
behaves as a name in `/srv` does: a lookup gets a copy of the handle.
`jail` puts a jail's own inet at its `/srv/inet` this way.

A lookup that waits for a name holds one of the VFS's threads until the
name is registered, so users other than root may have at most 8
waiting at once; past that, a lookup that would wait fails with
`EAGAIN`.

## 14.6. Becoming someone

`AUTH_BECOME` (login, su) gives the caller a fresh namespace, layered
on ns 0, for root too, and the C library's `auth_become` makes it the
process's own.  So:

- each login session has a namespace of its own: its mounts are its
  own, root's included, while ns 0's (made at boot, or with `sudo
  mount`, since sudo's commands run in ns 0) are seen by all;
- `su` run in a namespace someone has changed (a different `/bin/sh`
  bound in, say) does not run the new user's shell through that change.

This cannot protect a password typed into a fake `su`; Plan 9 cannot
either.  That needs a trusted path, which is a separate problem.

### 14.6.1. A session's /dev/tty and /tmp

After `auth_become`, login and su call `auth_session()`, which puts two
things in the new namespace, as Plan 9's sessions do:

- **`/dev/tty`**: the session's terminal (its descriptor 0, 1 or 2),
  so that each session's `/dev/tty` is its own.  devfs's own `tty` is a
  stand-in that fails with `ENXIO`: what servers, and the commands sudo
  runs, find there.
- **`/tmp`**: the user's own `$HOME/tmp` (made, mode 0700, if need be),
  bound over the system's.  Users cannot see, race or plant files in
  each other's temporary files.

The terminal is a **file mount**: `VFS_MOUNT` with `VFS_MOUNT_FILE` and
an open file's handle (`vfs_mount_file`).  Opening the path gives a
copy of the handle, if the file still answers, and stat is its
`FILE_STAT`; nothing else may be done through the path.  The VFS's own
copy of the handle is weak (`HANDLE_WEAK`), so it keeps nothing open.
File servers put a generation in each file's badge, so once the
session's terminal is closed the mount reaches nothing, even when its
slot is reused.

## 14.7. Union directories

`mount -a dir path` and `mount -p dir path` (`vfs_union` with
`VFS_BIND_AFTER` or `VFS_BIND_BEFORE`) make `path` a union of what it
shows and `dir`, behind or in front, as Plan 9's `bind -a` and `-b`.  A
union is an entry of up to 8 directories, each a bind:

- **Below it**, a path goes to the first directory that has the path's
  first component, asked in turn with the caller's credentials.  If
  none has it, the first directory gets it, so new names are made
  there.
- **The union point itself** is the first directory's, for stat and the
  like.  Opened, it is a directory the VFS serves: it holds each
  directory open and lists them in turn, leaving out names an earlier
  one has (and the later ones' `.` and `..`).  The directory cookie is
  the directory's index in its top 8 bits and that directory's own
  cookie below, so a listing resumes with nothing kept between reads.
  The open directory's handles are watched, like namespaces', so it is
  freed when the last is closed.
- **Binding a union** elsewhere copies it, and so does `ns_new`.
  Unmounting it takes the whole union away.

Each lookup below a union costs a lookup in each directory before the
one that has the name.

## 14.8. Made-up directories

A namespace from `VFS_NS_NEW` has only the paths it kept, so without
help `/`, and `/srv` above `/srv/pipe`, would not exist: `ls /` would
fail, and a sandbox could not list the services it has.

So a path that no mount point is above, but that is above some mount
point of the namespace (or those it is layered on), is a directory the
VFS makes up:

- stat gives a directory, mode 0555, owned by root, its inode number a
  hash of its path;
- opened, it lists `.`, `..` and the next component of each mount
  point below it, as the table is when it is opened;
- a new name in it fails with `EROFS`, as do chmod, chown and utimes.

It is worked out from the table at each lookup, so a mount made later
makes its parents too (`mount -b /tmp/x /a/b` makes `/a`).  Other
namespaces always have `/` mounted, so they never get here, and a
lookup that finds a mount point costs nothing more.  A made-up
directory cannot be bound elsewhere or kept by `ns_new` (`EINVAL`).

    $ ns -n /bin -n /tmp -n /srv/pipe sh
    $ ls /
    bin  srv  tmp
    $ ls /srv
    pipe

## 14.9. Freeing namespaces: watched badges

The VFS must know when no handle with a namespace's badge is left, to
free the table and drop its mounts' references.  This is what the
kernel's watched badges are for (Chapter 12, Section 12.6.1): the VFS
mints each namespace's badge with `HANDLE_WATCH`, the kernel counts
its handles wherever they go, copies, spawned children, messages, and
notifies the VFS when the last is closed, at exit too.  The mechanism
was built for namespaces, and every server with client-held objects
now uses it.

## 14.10. Limits on unprivileged mounts

Since mounting no longer needs root, the VFS limits what a user's
mounts can tie up:

- **Hanging the VFS.**  A user may mount a server that never answers,
  and send it requests until all of the VFS's threads wait on it.  So
  a mount made by someone other than root may have at most 8 requests
  under way (a quarter of the threads); more fail with `EAGAIN`.
- **Memory.**  At most 1024 namespaces, and 64 for each user.

## 14.11. What is not done

- **Ctrl-C while a request waits on a server that hangs.**  The kernel
  holds the caller's signals while a server works on its call
  (Chapter 12, Section 12.3.1).
- **Remote namespaces**: exporting a namespace over the network, as
  Plan 9 does.
