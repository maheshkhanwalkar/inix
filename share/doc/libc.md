# The C library

Inix's C library is musl 1.2.5 (`contrib/musl`, unchanged), over a
layer of Inix's own that does what Linux's kernel would.  Programs are
ordinary POSIX C, built with musl's headers, and never see the
difference unless they want to.

## How it's put together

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
  `lib/libc/arch/amd64/syscall_arch.h` makes each one a function call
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
  `lib/libc/musl.mk` lists them):
  - process creation (`posix_spawn`; no `vfork`);
  - thread cancellation;
  - `__set_thread_area`;
  - `reboot`, `getpass`, `openpty`;
  - `if_nametoindex`;
  - the resolver's fallback name servers;
  - `__tz.c`, so `/etc/localtime` may be a POSIX TZ string, and a
    changed zone file is read again (looked at each half second), so
    that programs that run on follow a new time zone.
- **Inix's own functions** are in `lib/libc/inix` and declared in
  `<inix/...>`:
  - the name service and the server loop (`<inix/server.h>`);
  - spawn (`<inix/spawn.h>`);
  - authentication (`<inix/auth.h>`);
  - password hashing and SHA-256;
  - the network server's own calls (`<inix/inet.h>`).

The same dispatch table is meant to serve, one day, as a Linux
compatibility layer for unmodified binaries.

## Descriptors

The descriptor table lives in the process, in libc (`fd.c`, `fd.h`),
as in Unix it lives in the kernel.  A descriptor points to an open file
object, which `dup` shares and which holds the offset and the status
flags.  An open file is one of five kinds:

| Kind | What it is |
|---|---|
| `OF_FILE` | a handle to the server implementing it: a file, pipe, terminal or socket.  Reads and writes are IPC calls on it. |
| `OF_KLOG` | the kernel log, write-only, so init can print before any server runs |
| `OF_EPOLL` | an epoll instance; its handle is the instance's endpoint |
| `OF_MEMOBJ` | a `memfd_create` file: a memory object, made at the first `ftruncate` |
| `OF_PROC` | a process descriptor (`proc_fd`): readable once the process exits |

Threads may use and close descriptors at once.  A caller takes an open
file with a reference (`fd_get`) and gives it back (`of_put`), so a file
closed meanwhile goes when its last user is done.  The status flags
(`O_NONBLOCK`, `O_APPEND`) change atomically.

Reads and writes (`io.c`) send `FILE_READ` and `FILE_WRITE` with the
data as bulk, up to 64 KiB per message.  `read` and `write` ask for the
open file's own position (`IO_POSITION`), and `lseek` sets it
(`FILE_SEEK`): a file server built on libfs keeps it, per open file, so
that a child given the descriptor shares it with us, as POSIX has
processes share an open file description's offset (`{ cmd1; cmd2; } >
file` puts one's output after the other's).  With a server that keeps
none, the offset is ours alone.  `O_NONBLOCK` passes
`IO_NOWAIT`, and the server answers `EAGAIN` rather than waiting.  A
write to a pipe or socket with no reader raises `SIGPIPE`.

## Paths

Path calls (`path.c`) go to the process's namespace handle, its handle
to the VFS.  Paths are made absolute against the working directory,
kept as a string here, or for the `*at` calls against the path the
directory descriptor was opened as.  They are made canonical before
they are sent, so `..` is resolved by name, not through symbolic links.
`chdir` checks the directory and keeps its path.

The namespace calls are here too (`<inix/server.h>`): `ns_fork`,
`ns_new`, `ns_dup` and `ns_set`.

## Processes

There is no `fork` and no `exec`.  `posix_spawn` is built on Inix's
`spawn` (`spawn.c`), which builds the child's *startup block*: its
arguments, environment, descriptors 0-2, named handles and working
directory.

- **Descriptors.**  A child gets the descriptors not marked
  close-on-exec, or those the file actions give it, as many as fit in
  its handles.  A copy of each served file's handle goes with it,
  which keeps the file open while the child has it.  A memfd's object
  is shared.  An epoll
  instance, a process descriptor, or an empty memfd stays the parent's
  alone.
- **The namespace.**  The child gets the parent's namespace, or
  `spawn_opts.ns`.
- **Credentials and process group.**  The child gets the parent's
  credentials, or `spawn_opts.cred` (root only), and its process group
  (`SPAWN_SETPGID` for a new one).
- **Signals.**  A child starts with every signal at its default and
  none blocked, unless `spawn_opts.sigign` and `sigmask` name some
  (the startup block carries them).  `posix_spawn` passes what exec
  would keep: the signals we ignore, less `POSIX_SPAWN_SETSIGDEF`'s,
  and our mask or `POSIX_SPAWN_SETSIGMASK`'s.  The shell passes those
  `trap ''` ignores, and `nohup` SIGHUP.
- **Start-up.**  `lib/csu/amd64/crt0.S` passes the startup block to
  `__libc_start` (`start.c`).  This lays out what a Linux process finds
  on its stack (argv, envp, the auxiliary vector) for musl's
  `__libc_start_main`, then sets up the descriptors and working
  directory once musl is ready.
- **Waiting** goes through a handle to the child.  Children are kept
  with their handles until `waitpid` reports them (`proc.c`).

## Threads

pthreads are musl's, on `clone` (with the TLS pointer and the
clear-and-wake word), futexes and `set_tid_address`, all as on Linux.
`<inix/thread.h>`'s `thread_create` is a detached pthread, so the C
library knows its threads: each has its own `errno`, TLS and locks.

Cancelling a thread blocked in a call needs care.  On Linux, musl moves
a thread interrupted at the system call instruction to its cancel path.
On Inix the thread blocks deep inside `__syscall_dispatch`, not at that
instruction.  So the cancellation handler instead looks for a thread
inside a cancellation point that the kernel has put back on a
`syscall` instruction to restart the call.  It steps that thread past
the instruction with `EINTR`, and the thread cancels itself on seeing
it (`lib/libc/musl/thread/pthread_cancel.c`).

## Waiting for files

`epoll` (`epoll.c`) is built on the servers' `FILE_POLL`, since only a
file's server knows whether it is ready.

1. libc asks the server for the events that are ready now, and asks it
   to watch the file and notify the epoll instance's endpoint once when
   that changes.  The bits sent name the descriptor (bit `fd % 64`).
2. After a wakeup, only the files whose bits fired are asked again.  A
   notification is only a hint: a stale one costs one question.
3. Watches stay at the servers between waits, so a wait asks only the
   files that fired, changed, or (level-triggered) were reported last
   time.

Level- and edge-triggered and one-shot all work.  `poll` and `select`
ask all their files each call, then wait, with one endpoint per thread.
Files whose servers don't take `FILE_POLL`, such as disk files, are
always ready.

## Sockets

`socket.c` turns the BSD socket calls into `SOCK_*` requests to inet,
or for `AF_UNIX` to local, each found once in `/srv`.  A socket is an
`OF_FILE` like any, so `read`, `write` and `close` work.  The constants
(`AF_*`, `SO_*`, `MSG_*`) are Linux's.  See
[networking.md](networking.md).

## Time

`clock_gettime` reads the kernel's clocks: `CLOCK_REALTIME` with the
`realtime` call, the others with `clock`.  Setting the time is the time
server's (timed): `clock_settime`, and so `settimeofday`, asks it to
step the clock, and `adjtime` (through `adjtimex`) to slew it; timed
asks who is calling.  `adjtimex` knows `ADJ_OFFSET_SINGLESHOT`,
`ADJ_SETOFFSET` and reading the state; there is no frequency to
discipline.

## Memory

- **Anonymous mappings and memfds** map directly (`mem.c`).
- **Private mappings of other files** are copies of their contents,
  which they would become once written anyway.
- **There is no program break:** `brk` says the break is at 0 and
  never moves it, so malloc maps what it needs.
- **Shared futexes** work across processes that map one memory object,
  since the kernel keys them by physical address.

## What is missing

- `fork`, `vfork`, the `exec` family: use `posix_spawn` or `spawn`;
- set-user-id programs (authd does what they're for);
- passing descriptors or credentials over local sockets (`SCM_RIGHTS`,
  `SCM_CREDENTIALS`);
- `mount(2)`, `chroot(2)` and Linux namespaces: use `vfs_mount`, and
  Inix's own namespaces (`ns_new` does more than `chroot`).
