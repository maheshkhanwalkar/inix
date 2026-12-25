# How Inix fits together

This is the map: what the pieces are, how they talk, and what happens
from power-on to a shell prompt.  The other documents in this directory
take one subject each, in more depth.

## The idea

Inix is a microkernel system with a Unix face.  The kernel does only
what needs the hardware's privileges:

- address spaces and the memory in them;
- threads, scheduling and the clock;
- interrupts, delivered as messages;
- message passing between processes;
- handles: a process's references to kernel objects.

Everything else is an ordinary process that serves requests sent as
messages: the drivers, the file systems, the file name space, pipes,
sockets, the console, TCP/IP, authentication.  Programs see none of
this: they are written against POSIX, and the C library (musl, over a
layer of Inix's own) turns their system calls into messages to the
right servers.

Three rules run through the whole system:

1. **Rights are handles.**  A process can do only what its handles let
   it.  A handle to a server's endpoint lets you send it messages; a
   device resource lets a driver reach some device registers; nothing
   is reachable by name alone.  A child starts with the handles its
   parent chose to give it.
2. **Servers decide.**  The kernel checks almost nothing against a
   process's user id.  Each server asks the kernel who is calling and
   applies its own rules: the file systems check file modes, the name
   service lets only root register names, and so on.
3. **The badge says who.**  Every handle carries a badge, a number set
   when it was made, which its holder cannot change and the receiver
   of each message sees.  Servers use badges to tell their objects (an
   open file, a socket, a pipe end) and their kinds of client apart.

## The processes

After boot, a running system looks like this.  Arrows are "sends
requests to"; everything below the kernel line runs in user mode.

```
 sh, ls, login, ...   (programs: POSIX, through libc)
   |
   |  path requests, name lookups           reads and writes go straight
   v                                        to the file's own server
  vfs  ------------->  tarfs  (/, the initrd)
   |   ------------->  ext2fs (/data)  -----> ahci, nvme  (disks: blk/...)
   |   ------------->  msdosfs (/boot) -----> ahci, nvme
   |   ------------->  init's name service (/srv)
   |
  pipe   local (AF_UNIX)   pty   inet (TCP/IP) --> switch --> e1000 (nic/...)
  console <-- seat <-- i8042 (keyboard, mouse)
  authd (passwords, sudo)                   pci (for the drivers)
 ------------------------------------------------------------------
  kernel: address spaces, threads, IPC, interrupts, handles
```

- **init** is the first process.  It starts the servers from the
  initrd, in order, and is also the *name service*, mounted at `/srv`.
  The disk file systems are started by `mount` (from `/etc/rc`).
- **vfs** keeps the mount tables (one per namespace) and passes each
  path request to the file system that holds the path.
- **File systems** (tarfs, ext2fs, msdosfs) serve files.  Opening one
  gives you a handle to the file system itself, so later reads and
  writes skip the VFS.
- **Drivers** (ahci, nvme, e1000, i8042) own devices, through the device
  resources init or pci gave them.
- **Other servers** each own one kind of object: pipes, local
  sockets, pseudo-terminals, TCP/IP sockets, terminals, input.

See [userland.md](userland.md) for each of them.

## A read, end to end

`read(fd, buf, n)` in a program:

1. musl makes Linux's `read` system call, which on Inix is a function
   call into `lib/libc/syscall` (`__syscall_dispatch`).
2. libc looks up `fd` in its descriptor table: the open file is a
   handle to, say, ext2fs, with a badge that names the file there, and
   the file offset, kept in the process.
3. libc sends `FILE_READ` (offset, length) on that handle: one
   `ipc_call` system call.
4. The kernel copies nothing yet.  If an ext2fs thread is waiting for
   messages, the kernel switches straight to it on the same CPU.
5. ext2fs looks up the open file by the badge, reads the blocks, and
   answers with the data as *bulk* data.  The kernel copies it once,
   from ext2fs's memory into `buf`, and switches back.
6. libc moves the offset on and returns the count.

So a read costs one system call and two thread switches, plus whatever
the file system has to do.  [ipc.md](ipc.md) has the details.

## An open, end to end

`open("/data/notes", O_RDONLY)`:

1. libc makes the path absolute and canonical (no `.`, `..` or `//`),
   then sends `VFS_OPEN` with the path on its *namespace handle*, its
   handle to the VFS.
2. The VFS asks the kernel who the caller is (`ipc_cred`), finds the
   longest mount point that matches in the caller's namespace (`/data`,
   ext2fs), and forwards `VFS_OPEN` there with the caller's
   credentials and the path relative to that mount point (`notes`).
3. ext2fs checks the file's mode against the credentials, makes a new
   badged handle to its own endpoint for the open file, and sends it
   back in the reply.  The VFS passes it on.
4. libc puts the handle in a new descriptor.

If ext2fs meets a symbolic link on the path, it answers `FS_FOLLOW`
with the link's target; the VFS rewrites the path and asks again,
possibly another file system.  See [filesystems.md](filesystems.md).

## From power-on to login

1. **The loader** (`sys/stand/efiboot`), a UEFI application, reads the
   kernel and the initrd from the EFI system partition.  It loads the
   kernel's segments, collects the memory map, the framebuffer and the
   ACPI tables into a `struct bootinfo`, builds page tables (all RAM
   at `0xffff800000000000`, the kernel in the top 2 GiB), leaves the
   firmware's boot services, and jumps.
2. **The kernel** (`kmain`, `sys/kern/init_main.c`) sets up physical
   memory, the CPUs and their local APIC timers, reads the interrupt
   routing from ACPI, starts the other CPUs, and starts init from the
   initrd.  init gets device resources that cover all of the machine.
3. **init** (`sbin/init`) has two threads.  The main thread serves the
   name service.  The boot thread starts the servers, each from the
   initrd, and waits for each to announce itself before going on:
   console, seat, i8042, vfs and tarfs (the root), then `/srv`, devfs
   (`/dev`) and procfs (`/proc`), then pipe, local, pty, pci, ahci, nvme,
   e1000, inet and authd.  From the VFS
   on, every process gets the system namespace.
4. **/etc/rc** sets the keymap and mounts the boot disk's partitions:
   the EFI system partition at `/boot`, the data partition at `/data`.
   It then binds the data partition's `etc`, `home`, `root` and `tmp`
   over the read-only initrd's.
5. **login** runs on each of the console's four terminals.  It asks
   authd to check the password; authd changes login's credentials and
   gives it a fresh namespace, and login starts the user's shell.

The root file system is the initrd: a tar archive of every program,
manual page and configuration file, served read-only by tarfs.  The
data partition holds everything writable, and a copy of the source.

## Where the code is

The tree follows the BSDs:

| Directory | What is in it |
|---|---|
| `sys/kern` | the kernel's machine-independent half: processes, threads, scheduler, IPC, signals, system calls |
| `sys/vm` | physical memory, address spaces, memory objects, kernel memory |
| `sys/dev` | the early framebuffer console, ACPI, fonts |
| `sys/sys` | kernel headers, also `<inix/sys/...>` for user code (the ABI) |
| `sys/arch/amd64`, `sys/arch/arm64` | machine-dependent code and `<machine/...>` headers |
| `sys/stand/efiboot` | the UEFI loader |
| `common` | code shared by the kernel, the loader and libc (string functions, printf) |
| `lib/libc` | musl over Inix's system interface (`syscall/`, `musl/`, `inix/`) |
| `lib/libfs` | the file system server framework and the block cache |
| `lib/libtty`, `lib/libkbd` | the terminal line discipline; keymaps |
| `lib/libman`, `lib/libpci` | manual pages; PCI for drivers |
| `include/inix` | Inix's own interfaces: `<inix/proto.h>` (every protocol), `<inix/server.h>`, ... |
| `contrib/musl` | musl, unchanged |
| `sbin`, `bin` | system and user commands, one directory each, with the manual page beside the source |
| `servers`, `drivers` | the servers and drivers |
| `etc` | the configuration files of the root |
| `share/mk` | the build system |
| `share/doc` | these documents |
| `tools` | host tools: configuration, the disk image, the integration tests |

## Reading on

- [building.md](building.md): building, configuring, running, testing
- [using.md](using.md): the system from the shell
- [kernel.md](kernel.md): the kernel
- [ipc.md](ipc.md): message passing, handles and badges, and writing a server
- [userland.md](userland.md): init, the name service and the servers
- [filesystems.md](filesystems.md): the VFS, libfs and the file systems
- [namespaces.md](namespaces.md): per-process namespaces and `/srv`
- [networking.md](networking.md): TCP/IP and local sockets
- [terminals.md](terminals.md): the console, input, keymaps, ptys
- [libc.md](libc.md): the C library
- [security.md](security.md): who may do what, and why
- [porting.md](porting.md): moving to another machine
