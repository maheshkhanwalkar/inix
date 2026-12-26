# The Inix Handbook

Inix is a small Unix-like operating system built on a microkernel.  It
runs on x86-64 PCs and on arm64 machines with UEFI firmware, both in
QEMU and on real hardware.  This handbook describes how to build it,
how to use and administer it, how it works inside, and how to change
it.

## Preface

### Who this handbook is for

The handbook is written for readers who already know how operating
systems work: students who have taken, or are taking, a course on
operating systems, and people who write kernels, drivers or system
software.  It assumes you know what a page table, a context switch, a
system call and a file descriptor are, and that you have used a Unix
shell.  It does not assume you know Inix, or microkernels in
particular: where Inix follows another system (L4 and seL4 for message
passing, Plan 9 for namespaces, the BSDs for the source tree and the
userland), the handbook says so and explains what was kept and what
was changed.

Parts I and II can be read by anyone who wants to run the system.
Parts III and IV assume you will read the source alongside them: they
name the files and functions where each mechanism lives, so that you
can check what the text says against the code.

### How this handbook is organized

**Part I, Getting Started**, covers what Inix is and how to get it
running.

- [Chapter 1, Introduction](introduction.md): the design, its lineage,
  and what Inix does and does not do.
- [Chapter 2, Building and Running Inix](building.md): toolchains,
  configuration, the build, running in QEMU on both architectures, and
  the test suite.
- [Chapter 3, Running Inix on Real Hardware](hardware.md): supported
  hardware, booting from a USB drive, and Wi-Fi firmware.
- [Chapter 4, Using Inix](using.md): logging in, the shell, manual
  pages, editing files, and the layout of the file system.

**Part II, System Administration**, covers configuring and
maintaining a running system.

- [Chapter 5, Configuration and Services](admin.md): `/etc`, the boot
  sequence, users and groups, `sudo`, the system log, `cron`, time and
  time zones, keymaps, and resource limits.
- [Chapter 6, Storage](storage.md): disks, partitions, file systems,
  mounting, checking, and USB drives.
- [Chapter 7, Network Configuration](network.md): Ethernet, IPv4 and
  IPv6, name resolution, Wi-Fi, and diagnosing problems.
- [Chapter 8, Namespaces and Jails](jails.md): private views of the
  file system, sandboxes, jails with their own network, and limits.
- [Chapter 9, Installing Software: Ports](ports.md): the ports tree,
  packages, building ports on the host and on Inix itself.

**Part III, Architecture**, describes how the system works inside.

- [Chapter 10, Architecture Overview](overview.md): the processes,
  how they talk, and what happens from power-on to a login prompt.
- [Chapter 11, The Kernel](kernel.md): memory, processes, threads,
  scheduling, time, handles, devices, the IOMMU, signals and limits.
- [Chapter 12, Message Passing](ipc.md): endpoints, badges,
  notifications, protocols, and how servers are written.
- [Chapter 13, init and the System Servers](userland.md): the boot
  sequence in user space, the name service, process creation, and the
  servers one by one.
- [Chapter 14, Namespaces](namespaces.md): per-process mount tables,
  `/srv`, unions, and the design behind them.
- [Chapter 15, File Systems](filesystems.md): the VFS, libfs, the
  caches, and tarfs, msdosfs and ext2fs.
- [Chapter 16, Networking Internals](networking.md): the inet server,
  TCP, the switch, and local sockets.
- [Chapter 17, Device Drivers](drivers.md): the driver model, PCI,
  disks, USB, network controllers, Wi-Fi and input.
- [Chapter 18, Terminals and Input](terminals.md): the seat, keymaps,
  the console, the line discipline, and pseudo-terminals.
- [Chapter 19, The C Library](libc.md): musl over Inix, descriptors,
  process creation, `fork`, threads, epoll and sockets.
- [Chapter 20, The Security Model](security.md): the protection model as a
  whole, and its known gaps.

**Part IV, Development**, is for people changing Inix.

- [Chapter 21, Working on Inix](development.md): the source tree, the
  coding style, the build system, testing, debugging, and adding
  programs, servers and drivers.
- [Chapter 22, Porting Inix to Another Machine](porting.md): what is
  machine-dependent, and what a new port must provide.

**Appendices**

- [Appendix A, Glossary](glossary.md): the terms this handbook uses.
- [The ports tree's reference](../../ports/README.md): recipes,
  `port.sh` targets, and the package format, for people writing ports.

### Conventions used in this handbook

Commands and their output are shown in fixed-width type.  A command
run as root is shown after a `#` prompt, and one run as an ordinary
user after `$`:

    # mount -t ext2fs blk/sd1p1 /mnt
    $ ls /srv

Commands run on the build host, rather than on Inix, are shown after
`host$`:

    host$ make run

File names, function names and system calls are also in fixed-width
type: `sys/kern/kern_ipc.c`, `ipc_call`, `spawn`.  A manual page is
named as `mount(8)`, with its section; on Inix, `man 8 mount` shows
it.  Paths in the source tree are relative to its top directory.

Notes, tips and warnings are set apart:

> **Note:** something to bear in mind.

> **Tip:** a shortcut or a better way to do something.

> **Warning:** something that can lose data or leave the system
> unusable.

### Where the rest of the documentation is

Every command has a manual page beside its source (`bin/ls/ls.1`),
installed on the system and read with `man`.  Every source file starts
with a comment saying what it does and how.  `include/inix/proto.h`
describes every protocol the servers speak, and is worth reading
whole.  The handbook ties these together; for the details of one
command or one protocol message, the manual page or the header is the
authority.
