# Chapter 21. Working on Inix

## 21.1. Synopsis

This chapter is for anyone changing Inix itself: where things are, how
the code is written, how the build fits together, and how changes are
tested.

After reading this chapter, you will know:

- the layout of the source tree, and where a new component goes;
- the conventions the code follows;
- how the non-recursive build is put together, and how to add a
  program, a server or a driver to it;
- how the integration tests work, how to run some of them, and how to
  write new ones;
- how to measure performance with the benchmark;
- how commits are made.

## 21.2. The source tree

Chapter 10, Section 10.6, lists the top-level directories.  A few
rules follow from them:

- **One directory per program**, named after it, with its sources and
  its manual page: `bin/ls/ls.c` and `bin/ls/ls.1`, `servers/pipe/`,
  `drivers/nvme/`.  Each top-level directory's `files.mk` declares its
  programs.
- **Interfaces go in `include/inix`.**  A protocol's labels and message
  layouts go in `<inix/proto.h>`; structures a protocol carries in
  their own header (`<inix/wlan.h>`, `<inix/input.h>`); the client
  side's functions in `lib/libc/inix` if every program may want them,
  or in a library of their own (`lib/libpci`).
- **The kernel's interface is `sys/sys`**, seen by user code as
  `<inix/sys/...>`.  Changing a structure there changes the ABI: every
  program is rebuilt, which the build does by itself.
- **Third-party code goes in `contrib`, unchanged**, with Inix's
  changes made by replacing whole files elsewhere (as `lib/libc/musl`
  does for musl), so that upgrading is a copy.  Only code under
  permissive licences (BSD, MIT, ISC, Apache 2.0 with the LLVM
  exception) goes in the base tree.  GPL software belongs in ports.

## 21.3. Style

The code follows BSD style, with a few habits of its own:

- **Simplicity first.**  A component does one thing, and does it
  plainly.  An optimization comes with a measurement that showed it was
  needed, and a comment saying so.
- **Comments say why**, in full sentences.  Each file starts with a
  comment describing what it is, how it works and what it does not do;
  read those first when learning a part of the system.  Functions get a
  comment saying what they do when the name does not.
- **Tabs for indentation**, opening braces of functions on their own
  line, `static` for everything not exported, `-Wall -Wextra` clean
  (`CONFIG_WERROR` makes warnings errors).
- **Errors** are negative errno values throughout, in the kernel, in
  replies (`w[0]`), and in Inix's own library functions, so that they
  pass through unchanged.
- **Fixed limits** are named constants at the top of the file, with a
  comment saying why that number.
- **Documentation** goes with the change: the manual page for a
  command, this handbook for a mechanism.  Two spaces follow a full
  stop.

## 21.4. The build system

The build is non-recursive.  The top-level `Makefile` includes every
component's make fragment (`sys/conf/files.mk`,
`sys/arch/*/conf/files.*.mk`, `bin/files.mk`, `servers/files.mk`, ...)
and the rules in `share/mk`, so make sees the whole dependency graph,
runs everything in parallel, and rebuilds exactly what changed.  Every
object depends on the headers it includes (`-MMD`).

| File | What it does |
|---|---|
| `Makefile` | configuration targets, flags, the top-level goals |
| `share/mk/inix.amd64.mk`, `inix.arm64.mk` | the machine's compiler flags, loader, QEMU command line |
| `share/mk/inix.user.mk` | the C library, programs, manual pages, the initrd |
| `share/mk/inix.image.mk` | the disk image, `make run`, `make test` |
| `share/mk/inix.sdk.mk` | the SDK |
| `share/mk/inix.ports.mk` | ports built on the host, image ports |
| `tools/kconfig` | the configuration tool (Kconfig files, `.config`) |

### 21.4.1. Adding a program

A program is declared in its directory's `files.mk`:

```make
PROGS += servers/counter
servers/counter_SRCS := servers/counter/counter.c
servers/counter_DEST := sbin/counter    # default: the program's path
servers/counter_LIBS := libfs           # besides the C library
servers/counter_CFLAGS := -I...         # besides everyone's
```

An optional program is added to `PROGS-$(CONFIG_...)` instead, with
its option in the directory's `Kconfig`.  A manual page beside the
source (`servers/counter/counter.8`) is installed in
`/share/man/man8`.  Libraries are `lib/<name>`, their sources listed in
`lib/<name>/files.mk` as `<name>-y`.

### 21.4.2. Adding a server or driver

Beyond the program itself:

1. Choose a label range for its protocol in `<inix/proto.h>`, the next
   free one (Chapter 12, Section 12.8), and document each request
   there: its words, bulk data, handle, and reply.
2. Decide who starts it.  A system server or driver is started by init:
   add it to `sbin/init/init.c` in dependency order, with only the
   handles and rights it needs, and register it in `/srv`.  A server
   per mount, as ext2fs is, is started by its client.
3. Decide who may do what, by badge and by credentials, and write it in
   the file's header comment and in Chapter 20's table.
4. Watch the badges of objects clients hold (Chapter 12, Section
   12.6.1), and share tables out by `cred.charged` if users can fill
   them.
5. Write a test program for it (Section 21.5.3), and cases.

## 21.5. Testing

### 21.5.1. The integration tests

`make test` builds the image, boots it in QEMU without a window, on a
snapshot, logs in on the serial line as root, and runs
`tools/test/cases` (Chapter 2, Section 2.9).  A full run takes a few
minutes under KVM.  Run it for both machines before committing:

    host$ make test
    host$ make CONFIG=.config.arm64 O=build/arm64 test

The driver, `tools/test/run.py`, also serves what the cases need on
the host: NTP servers (one exact, two offset), the ports' distfiles by
HTTP, and a web server over HTTP and HTTPS with a test certificate
authority (`tools/test/mkcerts.sh`), which QEMU's user network shows
the machine at 10.0.2.2.  The log of a run is `build/test.log`.

### 21.5.2. The cases file

A cases file is a list of cases, each a heading and commands:

```
== pipes and redirection
$ echo hello | tr a-z A-Z
^HELLO$
$ cat /nonexistent
No such file

== the mouse (i8042), seen by a monitor of the seat [amd64] (60 s)
$ /tests/inputtest > /tmp/input &
! mouse_move 30 20
$ sleep 1; cat /tmp/input
^moved [1-9][0-9]* [1-9][0-9]*$
```

| Line | Meaning |
|---|---|
| `== name [tag ...] (N s)` | a case; optionally only for some machines (`amd64`, `arm64`) or needing a feature of the host's (`gl`: its 3D, Section 17.9), and with a longer timeout than 30 s |
| `$ command` | typed on the serial line |
| `% command` | typed on the PS/2 keyboard, through QEMU's monitor |
| `! command` | a QEMU monitor command (`mouse_move 10 5`) |
| `@ device x,y=rrggbb ...` | what a QEMU display device (its `id`) shows: those pixels, of a screendump of it (or, drawn with GL, which QEMU cannot dump, of what its VNC server shows) |
| `@ cursor WxH hx,hy x,y=rrggbb ...` | the cursor QEMU's VNC server has (the last shown): its size, hotspot and pixels (`none`: clear) |
| `@ device > FILE` | saves what the display shows, as a PPM picture, to look at by hand while writing a case |
| `~ WxH` | the size a VNC client asks the virtio GPU's display to be (a window resized) |
| anything else | a regular expression, which must match a line of the command's output |
| `# ...` | a comment |

The expected lines of a command must each match a line of its output,
in order (Python's `re.search`); lines in between are ignored.  In a
command, `<Tab>` types a Tab (for completion), `<Esc>` an Escape, and
`<Enter>` ends the line there, so that what follows is typed for the
program the line starts (`vi file<Enter>ihello<Esc>:wq`).  After the
last case the system is powered off, which must go cleanly.

To run only some cases, put them in a file of their own and pass it:

    host$ make test CASES=/tmp/mine.cases

Cases run in order, in one boot, and later ones may rely on what
earlier ones did; a file of your own must set up what its cases need.

### 21.5.3. Test programs

Mechanisms are tested by programs in `tools/test`, installed in
`/tests`, which the cases run.  Most print a line per check, `ok` or `FAIL`,
and end with `<name>: N failed`; the case expects 0:

| Program | Tests |
|---|---|
| `fstest` | works a file system hard, checking what it reads back: creating, writing, renaming, links, large and sparse files, the file data cache |
| `vfstest` | the VFS while a file system hangs: the rest of the namespace must go on |
| `nstest` | namespaces: forking, `ns_new`, made-up directories, `/srv` |
| `domtest`, `limtest` | process domains; resource limits |
| `sectest` | the security model, run as `user` (Chapter 20, Section 20.10) |
| `memtest` | memory objects and shared memory, read-only handles, memfds, `mremap`, `MADV_DONTNEED` |
| `thrtest`, `sigtest` | clone, futexes and the exit word; interrupted and restarted calls, stopping, handlers |
| `epolltest` | epoll on pipes and TCP sockets, sets in sets, members closed |
| `ptytest`, `kbdtest`, `inputtest` | pseudo-terminals; keymaps; input events |
| `musltest` | the C library at work: start-up, stdio, files, threads and TLS, signals, processes, poll, time, local sockets |
| `forktest` | `fork` (copy-on-write memory, shared files, threads, epoll), `vfork`, `exec` in place |
| `iommutest` | that the IOMMU blocks DMA a driver was not given |
| `tcptest` | TCP between two Internet servers, one in a jail over a link made bad (lost, reordered, duplicated, delayed frames) |
| `shtest`, `texttest`, `disktest`, `admintest` | shell scripts: the shell's language; the text tools; disks, partitioning and file systems; administration commands |

`tools/test/ports.cases` tests the ports in a ports image, including
building ports on Inix.

### 21.5.4. Writing a test

A new mechanism gets a test program, or a section of an existing one,
that checks what it promises, including the error cases and what
happens when a client misbehaves (dies, is interrupted, holds on).  A
new command gets cases that run it.  Add the program to `TEST_PROGS`
in `tools/test/files.mk` and a case that runs it:

```
== counters (countertest)
$ /tests/countertest
^countertest: 0 failed$
```

A bug fixed gets a test that would have caught it, where one is
practical.

### 21.5.5. The benchmark

`/tests/benchtest` measures the basic operations: system calls, IPC
round trips (empty and with bulk data), thread switches through a
futex, calls into real servers (devfs, the VFS, tarfs, pipes), page
faults, mappings, spawning, and file throughput.  It prints the time
per operation, or MB/s.  It is not one of the cases, since its numbers
are for people: run it by hand on an idle system, under KVM, before and
after a change that could affect performance.

    # /tests/benchtest

For a command, the shell's `time` builtin and the external `time`
command give real and CPU time.

## 21.6. Debugging

- **Kernel messages** go to the serial line, and `dmesg` reads them
  back.  A panic prints a backtrace and the registers, on the serial
  line and in red on the screen.
- **Servers and drivers** are processes: `printf` to the console works
  in all of them, and `ps` and `/proc/N/status` show their state.
- **gdb.**  `make run QEMU_EXTRA="-s -S"` makes QEMU wait for gdb on
  port 1234; load `build/sys/inix` for the kernel's symbols, or a
  program's from `build/user/...`.
- **Hangs.**  A process waiting on a server shows its state in
  `/proc/N/status`; a whole system hang is usually the kernel, where
  the serial line's last lines and a gdb backtrace of each CPU say where.

## 21.7. Commits

Commits are small and logical: one change each, which builds and
passes the tests on both machines.  The subject names the component and
says what changed (`libfs: a file data cache, which every write to the
disk keeps right`), and the body says why, and what was measured if it
was about speed.  Documentation and tests go in the same commit as the
change they describe.
