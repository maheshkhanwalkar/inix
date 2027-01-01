# Chapter 19. The C Library

## 19.1. Synopsis

Inix's C library is musl 1.2.5 (`contrib/musl`, unchanged), over a
layer of Inix's own that does what Linux's kernel would.  Programs are
ordinary POSIX C, built with musl's headers, and never see the
difference unless they want to.  This chapter describes that layer:
the part of a Unix kernel that, on Inix, lives in every process.

After reading this chapter, you will know:

- how musl's Linux system calls become Inix system calls and messages;
- how descriptors, paths and file offsets work without a kernel to keep
  them;
- how processes are started, and what libc adds to the kernel's
  `fork`, `vfork` and `exec`;
- how threads, cancellation and epoll work;
- what is missing, and why.

## 19.2. How it is put together

```
program
  |  POSIX: open, read, pthread_create, getaddrinfo, ...
musl (contrib/musl)
  |  Linux system calls, by Linux's numbers and structures
lib/libc/syscall   __syscall_dispatch: one switch, a function per call
  |  Inix system calls (<inix/sys.h>) and IPC to servers (<inix/proto.h>)
kernel, servers
```

- **musl makes Linux's system calls.**
  `lib/libc/arch/<arch>/syscall_arch.h` makes each one a function call
  to `__syscall_dispatch` (`lib/libc/syscall/dispatch.c`), with Linux's
  number and arguments.
- **The dispatcher** is one switch over about 160 Linux calls, each
  going to an `lx_<name>` function in the file for its subject (`lx.h`
  lists them).  Each returns what Linux would: a result or a negative
  errno.
- **Older forms become newer ones** (`open` becomes `openat`).  Calls
  Inix has nothing for fail with `ENOSYS`, as on a Linux without them,
  and musl copes.  A few that only advise succeed and do nothing.
- **Where the kernel can match Linux, it does**: signals (numbers,
  flags, `sigaction`, frames), futexes, `clone`, `waitpid`'s options,
  the timer calls.  Those pass straight through.
- **Where Inix does something differently,** the musl file is replaced
  by one from `lib/libc/musl/<dir>/` (`MUSL_COPIES` in
  `lib/libc/musl.mk` lists them): process creation (`posix_spawn`,
  `vfork`, and `fork`, which makes libc's own state right around
  musl's), thread cancellation, `__set_thread_area`, `reboot`,
  `getpass`, `openpty`, `if_nametoindex`, the resolver's fallback name
  servers, and `__tz.c`, so that `/etc/localtime` may be a POSIX TZ
  string and a changed zone file is read again (looked at each half
  second), so that programs that run on follow a new time zone.
- **Inix's own functions** are in `lib/libc/inix` and declared in
  `<inix/...>`: the name service and the server loop
  (`<inix/server.h>`), spawn (`<inix/spawn.h>`), authentication
  (`<inix/auth.h>`), password hashing and SHA-256, and the network
  server's own calls (`<inix/inet.h>`).

Since musl is unchanged, upgrading it is a matter of replacing
`contrib/musl` and checking the replaced files against their originals.
The same dispatch table could serve, one day, as a Linux compatibility
layer for unmodified binaries.

## 19.3. Descriptors

The descriptor table lives in the process, in the C library (`fd.c`,
`fd.h`), as in Unix it lives in the kernel.  A descriptor points to an
open file object, which `dup` shares and which holds the status flags.
An open file is one of eight kinds:

| Kind | What it is |
|---|---|
| `OF_FILE` | a handle to the server implementing it: a file, pipe, eventfd, terminal or socket.  Reads and writes are IPC calls on it. |
| `OF_KLOG` | the kernel's message buffer, write-only, through a log handle (Section 11.17): each line a record, the daemon facility's, at `err` from standard error and `info` otherwise.  A line written in parts is kept until its end. |
| `OF_EPOLL` | an epoll instance; its handle is the instance's endpoint |
| `OF_MEMOBJ` | a `memfd_create` file: a memory object, made at the first `ftruncate` |
| `OF_PROC` | a process descriptor (`proc_fd`, `pidfd_open`): readable once the process exits |
| `OF_TIMER` | a `timerfd`: a kernel timer that counts its expirations |
| `OF_SIGNAL` | a `signalfd`: a set of signals, taken with `sigtimedwait` |

Threads may use and close descriptors at once.  A caller takes an open
file with a reference (`fd_get`) and gives it back (`of_put`), so a file
closed meanwhile goes when its last user is done.  The status flags
(`O_NONBLOCK`, `O_APPEND`) change atomically.

### 19.3.1. Reads, writes and offsets

Reads and writes (`io.c`) send `FILE_READ` and `FILE_WRITE` with the
data as bulk, up to 64 KiB per message.

Where is the file offset?  POSIX has processes share an open file
description's offset: `{ cmd1; cmd2; } > file` puts one's output after
the other's.  With the descriptor table in each process, that offset
cannot live in one of them.  So `read` and `write` ask for the open
file's own position (`IO_POSITION`), and `lseek` sets it
(`FILE_SEEK`): a file server built on libfs keeps it, per open file,
and every process holding the file shares it.  With a server that keeps
none (a pipe), there is nothing to share.

`O_NONBLOCK` passes `IO_NOWAIT`, and the server answers `EAGAIN` rather
than waiting.  `fallocate` (and `posix_fallocate`) only makes a file
longer, as `ftruncate` does: no space is set aside on the disk.  A write to a pipe or socket with no reader raises
`SIGPIPE`.

## 19.4. Paths

Path calls (`path.c`) go to the process's namespace handle, its handle
to the VFS.  Paths are made absolute against the working directory,
kept as a string here, or for the `*at` calls against the path the
directory descriptor was opened as.  They are made canonical before
they are sent, so `..` is resolved by name, not through symbolic links
(Chapter 15, Section 15.2).  `chdir` checks the directory and keeps its
path.

The namespace calls are here too: `ns_fork`, `ns_new`, `ns_dup` and
`ns_set` (Chapter 14).

## 19.5. Processes

### 19.5.1. spawn

`posix_spawn` is built on Inix's `spawn` (`spawn.c`), which reads the
program's file and builds the child's *startup block*: its arguments,
environment, descriptors 0 to 2, named handles and working directory.

- **Descriptors.**  A child gets the descriptors not marked
  close-on-exec, or those the file actions give it, as many as fit in
  its handles.  A copy of each served file's handle goes with it,
  which keeps the file open while the child has it.  A memfd's object
  is shared.  An epoll instance, a process descriptor, or an empty
  memfd stays the parent's alone.
- **The namespace.**  The child gets the parent's namespace, or
  `spawn_opts.ns`.
- **Credentials and process group.**  The child gets the parent's
  credentials, or `spawn_opts.cred` (root only), and its process group
  (`SPAWN_SETPGID` for a new one).
- **Signals.**  A child starts with every signal at its default and
  none blocked, unless `spawn_opts.sigign` and `sigmask` name some.
  `posix_spawn` passes what exec would keep: the signals we ignore,
  less `POSIX_SPAWN_SETSIGDEF`'s, and our mask or
  `POSIX_SPAWN_SETSIGMASK`'s.  The shell passes those `trap ''`
  ignores, and `nohup` `SIGHUP`.
- **Start-up.**  `lib/csu/<arch>/crt0.S` passes the startup block and
  `main` to `__libc_start` (`start.c`).  This lays out what a Linux
  process finds on its stack (argv, envp, the auxiliary vector) for
  musl's `__libc_start_main`, then sets up the descriptors and working
  directory once musl is ready.  (A dynamically linked program is
  started by the dynamic linker instead: Section 19.5.3.)
- **Waiting** goes through a handle to the child.  Children are kept
  with their handles until `waitpid` reports them (`proc.c`).
  `pidfd_open` gives a process descriptor (`OF_PROC`, with a copy of
  that handle) for a child of ours, where Linux's is for any process:
  another's is `ESRCH`, as is a child already waited for.  epoll finds
  it readable once the child has exited, and `waitid` with `P_PIDFD`
  waits for that child (not at all, if the descriptor is non-blocking:
  `EAGAIN`).  libxev (Ghostty's) watches children so.

### 19.5.2. fork, vfork and exec

`fork` is the kernel's (Section 11.5.2): a copy of the process, its
memory shared copy-on-write, its handles, so its descriptors, the
same.  musl's `fork` runs `pthread_atfork` handlers and takes its own
locks around the system call; Inix's copy of it
(`lib/libc/musl/process/fork.c`) adds libc's own state
(`lib/libc/syscall/fork.c`):

- the descriptor table's lock is held across the fork, and in the
  child, which has only the thread that forked, the open files' locks
  are free;
- the parent keeps a handle to the child, as to those `posix_spawn`
  starts, until `waitpid` reports its exit; the child lets go of its
  parent's children;
- `setpgid` and `setsid` work in the child.

- the child's epoll sets and the forking thread's `poll` get endpoints
  of their own, since a process cannot receive on another's, and the
  sets ask all their files again at the next wait.  A set is then each
  process's own, where on Linux parent and child share one instance.

`mmap` of shared anonymous memory makes a memory object, so that it
stays shared with the children forked.

`spawn` maps the program it starts (privately, read-only), rather than
reading it in: for a disk file that is a copy of the file's memory
object, and the kernel, finding so, maps the program's segments as
copies of the same object (Section 11.5.1), sharing their pages with
every process running the program.  It is the same for a script's
interpreter, and the dynamic linker, libc.so, which the linker then
follows for the program and its libraries (`mmap`, below).

`execve` is the kernel's exec (`spawn` with `SPAWN_EXEC`, Section
11.5.2), given the startup block a spawned program would get: the
descriptors not marked close-on-exec, the directory, the signals
ignored and blocked.  The program takes the process's place, pid and
all.

`vfork` is the kernel's fork with `FORK_VFORK`: the child is a process
of its own, but runs on its parent's memory while the thread that
vforked waits.  What libc keeps in that memory and a vfork child
changes as it sets itself up is kept apart (`lib/libc/syscall/vfork.c`):

- the child has a descriptor table of its own, a copy of the parent's
  that only the vforking thread sees, so the parent's other threads go
  on with theirs.  The files it opens are the child's (their handles
  are in its handle table); when it is done, the parent forgets them;
- the parent's directory and umask are put back when the child is done;
- what the child's exec maps or reads the program into is unmapped or
  freed by the parent afterwards, as the exec does not return.

What else the child changes in memory stays changed, as vfork's rule
has it.  `exit` in a vfork child is `_exit`.  Only one thread of a
process vforks at a time.

### 19.5.3. Dynamic linking

The base system's programs are static.  A program may be dynamically
linked instead: position independent, naming the dynamic linker
(`PT_INTERP`) and the libraries it needs.  As in musl, the shared C
library is the dynamic linker too: `/lib/libc.so`, which programs name
as `/lib/ld-musl-<arch>.so.1`, a link to it (`x86_64`, `aarch64`).

- **Running one.**  The kernel loads static programs alone.  So `spawn`
  and `exec` treat a program that names a dynamic linker as they treat
  a script: they run the linker with `--argv0 argv0 path args...`
  (musl's way of running it as a command), which the kernel loads like
  any position independent program, at the bottom of the mmap area.
  It maps the program and its libraries, and starts the program with
  its argv as it was.  A script's interpreter may be dynamically
  linked; a dynamic linker may not.
- **The startup block.**  The linker's entry (`lib/libc/ldso/<arch>/start.S`
  and `dlstart.c`) lays out the Linux stack musl's own entry wants, with
  the startup block in the auxiliary vector (`AT_INIX_STARTUP`).
  `__dls3`, in Inix's copy of musl's `dynlink.c`, takes it
  (`__inix_dl_startup`: namespace, descriptors, directory, signals)
  before it opens anything.  The program's `crt0` tells this start
  from the kernel's: the kernel's startup block is never NULL, where
  the linker passes 0.
- **Libraries** are found by their `DT_RUNPATH`, `LD_LIBRARY_PATH`, then
  the directories `/etc/ld-musl-<arch>.path` lists: `/lib` and
  `/local/lib`.  `dlopen`, `dlsym` and thread-local data in libraries
  work as on Linux.
- **libc has no thread-local data** (`__thread`): musl's dynamic linker
  gives itself none.  What libc keeps per thread is musl's, in its
  thread structure, or thread-specific data (`pthread_key_create`):
  the server loop's held answer (`lib/libc/inix/server.c`), and whether
  a thread is inside a cancellation point (`dispatch.c`).  The build
  fails if libc.so has any.
- **Building one.**  The SDK's clang (Chapter 9) links programs so by
  default: the ports' are, and those built on Inix with its clang
  (`-static` for a static one).  In this tree (`tools/test/files.mk`,
  for `/tests/dyntest`): compile with `-fPIC`, and link with `crt0`,
  `-pie`, `--dynamic-linker /lib/ld-musl-<arch>.so.1` and `-lc` against
  `$(O)/lib/libc.so`.

The shared libraries are libc.so and the ports': libc++ (`devel/libcxx`,
`/local/lib/libc++.so.1`), which C++ programs link.  Each process has
its own copy of each library's pages, as each has of a static
program's.

## 19.6. Threads

pthreads are musl's, on `clone` (with the TLS pointer and the
clear-and-wake word), futexes and `set_tid_address`, all as on Linux.
`<inix/thread.h>`'s `thread_create` is a detached pthread, so the C
library knows its threads: each has its own `errno`, TLS and locks.
A thread's name is the kernel's (`thread_name`): `pthread_setname_np`,
`pthread_getname_np` and `prctl`'s `PR_SET_NAME` and `PR_GET_NAME` set
and read it, where on Linux musl's use `/proc/self/task`.

Cancelling a thread blocked in a call needs care.  On Linux, musl moves
a thread interrupted at the system call instruction to its cancel path.
On Inix the thread blocks deep inside `__syscall_dispatch`, not at that
instruction.  So the cancellation handler instead looks for a thread
inside a cancellation point that the kernel has put back on a
`syscall` instruction to restart the call.  It steps that thread past
the instruction with `EINTR`, and the thread cancels itself on seeing
it (`lib/libc/musl/thread/pthread_cancel.c`).

Inix schedules every thread alike, so scheduling is what Linux gives a
user without real-time rights: `pthread_getschedparam` says
`SCHED_OTHER` at priority 0, setting `SCHED_FIFO` or `SCHED_RR` fails
with `EPERM`, and the priority ranges are Linux's, for programs that
ask before trying (PipeWire does).  With no priority-inheriting futexes
either, a `PTHREAD_PRIO_INHERIT` mutex is an ordinary one; a
`PTHREAD_PRIO_PROTECT` one is refused (`ENOTSUP`).

## 19.7. Waiting for files

`epoll` (`epoll.c`) is built on the servers' `FILE_POLL`, since only a
file's server knows whether it is ready.

1. The C library asks the server for the events that are ready now,
   and asks it to watch the file and notify the epoll instance's
   endpoint once when that changes.  The bits sent name the descriptor
   (bit `fd % 64`).
2. After a wakeup, only the files whose bits fired are asked again.  A
   notification is only a hint: a stale one costs one question.
3. Watches stay at the servers between waits, so a wait asks only the
   files that fired, changed, or (level-triggered) were reported last
   time.

A file added to a set (or changed) while another thread waits on it is
asked at once, and the waiter woken if it is ready: one thread may add
what another's wait reports, as PipeWire's and GLib's loops do.

Level-triggered, edge-triggered and one-shot all work.  `poll` and
`select` ask all their files each call, then wait, with one endpoint
per thread.  Files whose servers do not take `FILE_POLL`, such as disk
files, are always ready.

A set's members are descriptors, each with the file it was when added:
a descriptor closed leaves the set, even when its number is used again,
as on Linux.  A set is a file too, and may be polled or be in another
set (as libinput's is in a compositor's): it is readable when a member
is, and asked, it asks its members with the asker's endpoint, so that
the member that becomes ready notifies the asker itself.  Sets nest
four deep, as on Linux, and a set cannot be put in itself (`EINVAL`) or
in a set in it (`ELOOP`).

The cost of this design is a message per file per change, against
Linux's in-kernel wait queues; the benefit is that any server can make
its files pollable with three calls (Chapter 12, Section 12.9.2).

### 19.7.1. eventfd, timerfd and signalfd

An **eventfd** is the pipe server's (`PIPE_EVENTFD`), a served file
like a pipe's end: `write` adds to its counter, `read` takes it (or
one, with `EFD_SEMAPHORE`), each waiting in the server as a pipe's
would, and polling it is polling a served file.  So it is shared as
Linux's is: a forked child has the same counter, and it can be given
to a spawned program or passed over a local socket (PipeWire wakes
its clients with eventfds it passes them).  Each read and write is a
call to the server.

The other two have no server; `fdobj.c` answers for them, in the same
way: asked whether one is ready, it says, and leaves the endpoint and
bits to notify once when that changes.

- A **timerfd** is a kernel timer (Chapter 11, Section 11.7.3) whose expirations are
  counted rather than signalled (`SIGEV_COUNT`).  `read` takes the
  count (`timer_take`); polling has the kernel notify an endpoint at
  the next expiration (`timer_watch`), as does a blocking `read`, on
  the thread's endpoint.  `TFD_TIMER_ABSTIME` works;
  `TFD_TIMER_CANCEL_ON_SET` fails (`EINVAL`).
- A **signalfd** is a set of signals, which the process is to block.
  `read` takes those pending with `sigtimedwait`; polling has the
  kernel notify an endpoint when one of them is made pending
  (`sig_watch`).

Each is the process's own, where Linux's is shared: a forked child's
copy of a timerfd fails (`EINVAL`), since timers are not inherited.
Neither is passed to a spawned program or over a socket.

### 19.7.2. inotify

An **inotify** instance (`notify.c`) is a file of the C library's, as
an epoll set is: a list of watches, each a handle to a watch kept by
the file system of the file watched (`FILE_WATCH`, Chapter 15).  The
file system queues the file's events there, as records shaped as
`struct inotify_event`'s.

- `inotify_add_watch` opens the file for reading (which takes
  permission to read it), asks its server for a watch, and closes it
  again.  A file already watched in the instance (the same device and
  inode) keeps its watch descriptor; its events are changed.
- `read` takes the events from each watch in turn, without waiting,
  and fills in their watch descriptors.  With none, it waits as `poll`
  does.
- Polled, or in an epoll set, the instance asks each watch on the
  poller's behalf, as a set asks its members.  It remembers its last
  few pollers, so that a watch added while one waits is asked for it
  too.
- A watch ends with `IN_IGNORED`, from its file system (the file
  deleted, a one-shot watch's event come) or from the library
  (`inotify_rm_watch`, or the file system gone).

Only file systems built on libfs keep watches (ext2fs, msdosfs, tarfs,
devfs, procfs); on others `inotify_add_watch` fails (`EOPNOTSUPP`), and
GLib's file monitors then look every few seconds instead.  Only
changes made by requests to the file system are reported: not a device
appearing in `/dev`, or a process in `/proc`.

## 19.8. Sockets, time and memory

**Terminals.**  There is no controlling terminal in the kernel.
`TIOCSCTTY` (`login_tty`, `forkpty`'s child) gives the process a
namespace of its own, layered on its old one, with the terminal at
`/dev/tty`, as login does for a session (Chapter 14), and puts the
process's group in its foreground: programs in a terminal
multiplexer's pane find their own pane at `/dev/tty`, and a shell
there has job control.

**Devices.**  The ioctls of the device interfaces drivers serve (DRM's,
type `'d'`; dma-buf's) go to the file's server as `FILE_IOCTL`, with
the struct and the arrays it points at as bulk data, as `ioctl.c`'s
table says for each request (`<inix/ioctl.h>`; Chapter 17, Section
17.9).  Drivers take them apart with the same table (`ioc_unpack`,
`ioc_pack`).  Input devices' (evdev's, type `'E'`,
`<linux/input.h>`) go the same way, as the struct or bytes their number
says; `EVIOCGRAB` and `EVIOCREVOKE`, whose int is the argument itself,
as on Linux, are sent it so (Chapter 18, Section 18.3).

**Sockets** (`socket.c`) become `SOCK_*` requests to inet, or for
`AF_UNIX` to local, each found once in `/srv` (Chapter 16).  The
constants (`AF_*`, `SO_*`, `MSG_*`) are Linux's.

**Time.**  `clock_gettime` reads the kernel's clocks: `CLOCK_REALTIME`
with the `realtime` call, the others with `clock`.  Setting the time is
timed's: `clock_settime`, and so `settimeofday`, asks it to step the
clock, and `adjtime` (through `adjtimex`) to slew it.  `adjtimex` knows
`ADJ_OFFSET_SINGLESHOT`, `ADJ_SETOFFSET` and reading the state; there
is no frequency to discipline.

**Memory** (`mem.c`):

- anonymous mappings and memfds map directly, and a private mapping of
  a memfd is the kernel's copy on write;
- `mremap` makes a mapping shorter, in place, or a memory object's (a
  memfd's, say) longer, moving it (`MREMAP_MAYMOVE`), as Wayland's
  compositors grow a client's pool; anonymous memory is not grown
  (`ENOMEM`: malloc then copies);
- `madvise`'s `MADV_DONTNEED` (and `MADV_FREE`) frees the pages
  (`vm_discard`), which read as zeroes when next touched, as allocators
  that hand memory back (jemalloc) count on; a memfd's shared pages
  stay, and a private mapping of another file reads as zeroes after,
  where Linux would read the file again.  Other advice is ignored;
- a memfd is read and written like a file too, and grows by `ftruncate`,
  `fallocate` or writing past its end.  It never shrinks, so
  `F_SEAL_SHRINK` is always in force; `F_SEAL_GROW` and `F_SEAL_SEAL`
  hold on the open file (they do not go with the descriptor when it is
  passed on), and `F_SEAL_WRITE` is refused (`EINVAL`), since the
  kernel cannot take back a writable mapping;
- a shared mapping of a served file is first asked of its server
  (`FILE_MAP`), which may give the memory object the file is: a
  graphics driver's buffer, for one (Chapter 17, Section 17.9);
- private mappings of other files are copies of their contents, which
  they would become once written anyway, and so are shared read-only
  ones (which only miss later changes).  A disk file's server gives the
  file's contents as a memory object (`FILE_MAP_COPY`, Section 15.5.3),
  and the copy is the kernel's, copy on write, sharing every page not
  written with the others mapping the file (programs' text and
  libraries); otherwise the file is read in.  A shared, writable mapping
  of a file whose server does not answer `FILE_MAP` fails with
  `ENODEV`;
- a fixed mapping (`MAP_FIXED`) replaces what is mapped there in the
  same system call (`VM_REPLACE`), so that no other thread's `mmap`
  takes the place in between.  A kernel from before that refuses it, as
  the old one does after `sysupgrade`, until the reboot: the C library
  then unmaps first, the old way, rather than fail;
- there is no program break: `brk` says the break is at 0 and never
  moves it, so malloc maps what it needs;
- a shared, anonymous mapping is a memory object, so that it stays
  shared with children forked;
- shared futexes work across processes that map one memory object,
  since the kernel keys them by physical address there.

## 19.9. What is missing

- set-user-id programs: authd and cron do what they are for;
- passing credentials over local sockets (`SCM_CREDENTIALS`;
  `SO_PEERCRED` gives them);
- `mount(2)`, `chroot(2)` and Linux namespaces: use `vfs_mount`, and
  Inix's own namespaces (`ns_new` does more than `chroot`).
- extended attributes: no file system keeps any, and the `*xattr` calls
  fail with `EOPNOTSUPP` (as on a Linux file system without them), for
  any file, one that does not exist included.
