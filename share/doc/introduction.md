# Chapter 1. Introduction

## 1.1. Synopsis

This chapter introduces Inix: what it is, the ideas it is built on,
where those ideas come from, and what the system can and cannot do
today.

After reading this chapter, you will know:

- what a microkernel system is, and how Inix divides the work between
  its kernel and its servers;
- the three rules that run through the whole design;
- which systems Inix borrows from, and what it borrows;
- what Inix supports, and its main limitations.

## 1.2. What Inix is

Inix is a Unix-like operating system built on a microkernel.  The
kernel does only what needs the hardware's privileges:

- address spaces and the memory in them;
- threads, scheduling and the clock;
- interrupts, which it delivers to drivers as messages;
- message passing between processes;
- *handles*, a process's references to kernel objects.

Everything else runs as an ordinary user process that serves requests
sent to it as messages: device drivers, file systems, the file name
space, pipes, sockets, the console, TCP/IP, authentication and time.
Programs see none of this.  They are written against POSIX, and the C
library (musl, over a layer of Inix's own) turns their system calls
into messages to the right servers.  A shell, `vi`, `git` or `clang`
runs on Inix unchanged, or with small patches.

The kernel is about 15,000 lines of C and assembly, half of it
machine-dependent.  The whole system, servers, drivers, C library
layer and commands included, is about 100,000.

## 1.3. Design principles

Three rules run through the whole system, and most of the rest of
this handbook follows from them.

1. **Rights are handles.**  A process can do only what its handles
   let it.  A handle to a server's endpoint lets you send it messages;
   a device resource lets a driver reach some device registers; a
   handle to a process lets you wait for it.  Nothing is reachable by
   a name the kernel resolves, and a child starts with only the
   handles its parent chose to give it.
2. **Servers decide.**  The kernel checks almost nothing against a
   process's user id.  Each server asks the kernel who is calling and
   applies its own rules: the file systems check file modes, the name
   service lets only root register names, the disk drivers serve only
   root.  The policy lives with the objects it protects.
3. **The badge says who.**  Every handle carries a *badge*, a number
   set when the handle was made, which its holder cannot change and
   which the receiver of each message sees.  Servers use badges to
   tell their objects apart (an open file, a socket, a pipe end) and
   to tell kinds of clients apart (the VFS from an ordinary process).

From these follow some properties that differ from a traditional
Unix:

- There is no `fork` in the kernel.  Processes are created from a
  program image by `spawn`, with the handles, credentials and
  namespace the parent chooses.  The C library offers `fork` and
  `vfork` for the common case of a child that sets itself up and
  calls `exec` (Chapter 19).
- There are no set-user-id programs.  Running a program never raises
  privilege.  What set-user-id is mostly used for, logging in and
  `sudo`, is done by a server, authd, on the caller's behalf.
- Every process has its own *namespace*: its own mount table, through
  which it reaches files and services alike.  A sandbox is a namespace
  with less in it.

## 1.4. Lineage

Inix borrows freely, and is easier to understand if you know from
where.

| From | What Inix takes |
|---|---|
| L4 and seL4 | Synchronous, unbuffered IPC, with messages in registers and a direct switch to the receiving thread.  Badged endpoint capabilities.  Notifications as the one asynchronous mechanism. |
| Plan 9 | Per-process namespaces, the name service as a directory (`/srv`), union directories, and a session's `/dev/tty` and `/tmp` as mounts in its namespace. |
| The BSDs | The source tree's layout (`sys/kern`, `sys/vm`, `sys/arch`), the userland's style, jails, and many smaller decisions (new files take their directory's group, the kernel writes the time back to the hardware clock). |
| Linux | The system call ABI that musl speaks, signal numbers and frames, futexes, `clone`, epoll, and the configuration language (Kconfig). |
| MINIX 3 | The idea that a Unix can be built from servers, with drivers in user space. |
| OpenBSD | The Intel wireless driver, modelled on `iwm(4)`. |
| FreeBSD | VNET, the idea behind a jail's own network stack, which here is simply another copy of the network server. |

## 1.5. What Inix supports

| Area | Support |
|---|---|
| Machines | x86-64 PCs with UEFI firmware; arm64 machines with UEFI and ACPI (QEMU's `virt`); symmetric multiprocessing on both |
| Storage | SATA (AHCI), NVMe, USB mass storage; GPT and MBR partitions |
| File systems | ext2, ext3 and ext4 read-write, with the journal; FAT12, FAT16 and FAT32 with long names; a read-only root from the initrd |
| Networking | Intel e1000 and e1000e Ethernet; Intel Wireless 3165 (WPA2 with `wpa_supplicant`); IPv4 and IPv6, TCP, UDP, ICMP, DHCP and SLAAC; local sockets |
| Input and output | A framebuffer console with four terminals, the serial line, PS/2 and USB keyboards and mice, keymaps with dead keys |
| Protection | Users and groups, file permissions, `sudo`, per-process namespaces, jails with resource limits and their own network, DMA confined by the IOMMU (VT-d, AMD-Vi) |
| C library | musl 1.2.5: POSIX threads, sockets, epoll, `posix_spawn`, a `fork` and `vfork` for children that `exec` |
| Software | A ports tree with LLVM (clang, lld), git, curl, Lua, SQLite, xz and others; programs can be built on Inix itself |

## 1.6. Limitations

Inix is a hobby system, and has gaps.  The main ones:

- **Hardware.**  Few drivers: no virtio, no EHCI (USB 2 only)
  controllers, one Wi-Fi card, and no graphics acceleration.  arm64
  has run only in QEMU.
- **The kernel** has one big lock and is not preemptible.  A long
  system call, such as spawning a large program, delays other CPUs
  that want the lock.  Memory is never paged out: when it runs short,
  only the file systems' data cache is taken back.
- **Processes.**  `fork` works only for children that set themselves
  up and `exec` (or exit).  A program whose child runs on beside its
  parent must be changed to spawn it.  Programs are linked statically:
  there are no shared libraries and no `dlopen`.
- **Networking.**  TCP has no selective acknowledgements or
  timestamps, and Reno's congestion control, so it is slow on lossy
  paths.  IP fragments are dropped.  IPv6 has no duplicate address
  detection, MLD, privacy addresses or DHCPv6.  Wi-Fi uses legacy
  rates only (54 Mb/s), without WPA3-only networks or roaming.
- **Local sockets** have names that are not files, so directory
  permissions do not guard them, and no descriptors or credentials
  pass over them.
- **The console's** font has only Latin-1, and the shell takes every
  character to be one column wide.

Chapter 20 lists the gaps in the protection model.

## 1.7. Licence

Inix is under the MIT licence (`LICENSE`).  Code in the base tree is
under the MIT, BSD, ISC or Apache-2.0-with-LLVM-exceptions licences.
Third-party code in `contrib/` keeps its own licence: musl (MIT),
compiler-rt's builtins (Apache 2.0 with LLVM exceptions), LibreSSL
(ISC and BSD-style).  The console font, Spleen, is under the BSD
2-clause licence.  Ports may build software under any licence,
including the GPL; it is installed in `/local`, apart from the base
system.
