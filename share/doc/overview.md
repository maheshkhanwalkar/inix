# Chapter 10. Architecture Overview

## 10.1. Synopsis

This chapter is the map for Part III.  It shows the processes of a
running system and how they talk, follows two system calls from a
program to the disk and back, and traces the boot from the firmware
to a login prompt.  The chapters after it take one subject each, in
depth.

After reading this chapter, you will know:

- which processes make up a running system, and what each owns;
- what a `read` and an `open` cost, step by step;
- what happens at each stage of the boot;
- where each part of the system is in the source tree.

## 10.2. The shape of the system

The kernel provides five things: address spaces, threads, interrupts
delivered as messages, synchronous message passing, and handles naming
kernel objects.  Everything else is a user process.  A running system
looks like this, with arrows meaning "sends requests to":

```
 sh, ls, clang, ...     programs: POSIX, through libc
   |
   |  paths, names (/srv)                 reads and writes go straight
   v                                      to the file's own server
  vfs  ----------->  ext2fs  (/)       ---->  ahci, nvme, usb   (blk/...)
   |   ----------->  msdosfs (/boot)   ---->  ahci, nvme, usb
   |   ----------->  init's name service (/srv)
   |   ----------->  devfs (/dev), procfs (/proc)
   |
  pipe   local (AF_UNIX)   pty   inet (TCP/IP) --> switch --> e1000, iwm  (nic/...)
  console, evdev (/dev/input) <-- seat <-- i8042, usb  (keyboards, mice)
  authd (logins, sudo)   timed (the clock)   syslogd   cron   pci (for drivers)
 --------------------------------------------------------------------------
  kernel: address spaces, threads, IPC, interrupts, handles
```

- **init** is the first process.  It starts the servers and drivers
  in order, the first few from the initrd and the rest from the root, and is also the *name service*, mounted
  at `/srv`.
- **vfs** keeps the mount tables, one per namespace, and passes each
  path request to the file system that holds the path.
- **File systems** (tarfs, ext2fs, msdosfs, devfs, procfs) serve files.
  Opening one gives the program a handle to the file system itself, so
  later reads and writes do not pass through the VFS.
- **Drivers** (ahci, nvme, usb, e1000, iwm, i8042, virtio-gpu, i915) own
  devices, through the device resources init or pci gave them.  The pci server owns the
  PCI configuration space and hands each function to one driver.
- **Other servers** each own one kind of object: pipes, local sockets,
  pseudo-terminals, TCP/IP sockets, terminals, input, credentials, the
  clock.

Chapter 13 introduces each of them.

## 10.3. A read, end to end

Consider `read(fd, buf, n)` on a file in `/home`:

1. musl makes Linux's `read` system call.  On Inix this is a function
   call into the C library's dispatcher (`__syscall_dispatch`,
   `lib/libc/syscall/dispatch.c`), not a trap.
2. The C library looks `fd` up in its descriptor table, which lives in
   the process.  The open file is a handle to ext2fs whose badge names
   the file there.
3. It sends `FILE_READ` (offset, length) on that handle: one
   `ipc_call` system call.
4. If an ext2fs thread is waiting for messages, the kernel copies the
   message's registers and switches straight to that thread on the same
   CPU, without going through the scheduler.
5. ext2fs finds the open file by the badge, maps the file's blocks to
   disk blocks, and copies the data from its file data cache, or reads
   it from the disk driver first, with another IPC.  It replies with the
   data as *bulk data*, which the kernel copies once, from ext2fs's
   memory into `buf`, before switching back.
6. The C library updates the offset and returns the count.

A read from the cache costs one system call, two thread switches and
one copy, plus the file system's own work.  Under KVM a message round
trip takes about half a microsecond.  Chapter 12 describes the
mechanism, and Chapter 15 the file system's side.

## 10.4. An open, end to end

`open("/home/user/notes", O_RDONLY)` reaches the file system through the
VFS:

1. The C library makes the path absolute and canonical (no `.`, `..`
   or `//`), then sends `VFS_OPEN` with the path on its *namespace
   handle*, its handle to the VFS.
2. The VFS asks the kernel who the caller is (`ipc_cred`), finds the
   longest mount point that is a prefix of the path in the caller's
   namespace (`/`, served by ext2fs), and forwards `VFS_OPEN` there,
   with the caller's credentials and the path relative to the mount
   point (`notes`).
3. ext2fs checks the file's mode against the credentials, makes a new
   badged handle to its own endpoint for the open file, and returns it
   in the reply.  The VFS passes the reply, and the handle in it, on.
4. The C library puts the handle in a new descriptor.

If ext2fs meets a symbolic link on the path, it answers `FS_FOLLOW`
with the link's target instead; the VFS splices it into the path and
asks again, possibly another file system.

The VFS therefore sees only path operations.  Reads, writes, `stat` on
a descriptor and `close` go straight to the file's server.

## 10.5. From power-on to login

1. **The loader** (`sys/stand/efiboot`), a UEFI application, reads the
   kernel and the initrd from the EFI system partition.  It loads the
   kernel's segments, collects the memory map, the framebuffer, the
   ACPI tables and the boot partition's GUID into a `struct bootinfo`,
   builds page tables (all of RAM at `0xffff800000000000`, the kernel
   in the top 2 GiB), exits the firmware's boot services, and jumps to
   the kernel.
2. **The kernel** (`kmain`, `sys/kern/init_main.c`) sets up physical
   memory, its own page tables, the CPUs' interrupt controllers and
   timers, starts the other CPUs, turns the IOMMUs on with every
   device's DMA blocked, and starts init from the initrd with device
   resources covering the whole machine.
3. **init** (`sbin/init`) has three threads.  The main thread serves
   the name service; a third watches the servers, and starts some of
   them again if they die.  The boot thread starts the servers and drivers,
   each given exactly the handles it needs, waiting for each to
   announce itself before going on.  From the initrd: the console,
   the seat and the PS/2 driver; the VFS and tarfs (the initrd as the
   root); `/srv` and devfs; pci and the disk drivers (ahci, nvme,
   usb).  Then it checks the boot disk's root partition and mounts it
   read-only at `/`, with ext2fs, in place of the initrd.  From the
   root: procfs; pipe, local and pty; the other drivers (e1000, iwm,
   virtio-gpu or i915); then the switch, inet, authd and timed.
4. **`/etc/rc`** sets the keymap, checks the disks, makes the root
   writable and mounts the rest of `/etc/fstab`.  Then init starts
   **svcd**, which starts the daemons `/etc/svc.conf` lists (syslogd,
   cron, coredumpd and, if configured, `wpa_supplicant`) and keeps
   them running.
5. **login** runs on each of the console's terminals.  It asks authd
   to check the password; authd changes login's credentials and gives
   it a fresh namespace, and login starts the user's shell.

The root file system is the boot disk's second partition, ext4, with
the whole system on it.  The initrd, a tar archive the loader brings
along, holds only what reaches it, and a shell for when nothing can.

## 10.6. Where the code is

The tree follows the BSDs:

| Directory | What it holds |
|---|---|
| `sys/kern` | the kernel's machine-independent half: processes, threads, the scheduler, IPC, handles, signals, time, system calls |
| `sys/vm` | physical memory, address spaces, memory objects |
| `sys/dev` | the framebuffer console, ACPI, the IOMMU's common code, fonts |
| `sys/sys` | kernel headers, also installed for user code as `<inix/sys/...>` (the ABI) |
| `sys/arch/amd64`, `sys/arch/arm64` | machine-dependent code and `<machine/...>` headers |
| `sys/stand/efiboot` | the UEFI loader |
| `common` | code shared by the kernel, the loader and libc (string functions, printf) |
| `lib/libc` | musl over Inix's system interface: `syscall/` (the Linux system calls), `musl/` (replaced musl files), `inix/` (Inix's own functions) |
| `lib/libfs`, `lib/libblk` | the file system server framework and caches; the block device server framework and partition tables |
| `lib/libtty`, `lib/libkbd`, `lib/libpci`, `lib/libman` | the terminal line discipline; keymaps; PCI for drivers; manual pages |
| `lib/libcrypto`, `lib/libssl`, `lib/libtls` | LibreSSL, built from `contrib/libressl` |
| `include/inix` | Inix's own interfaces: `<inix/proto.h>` (every protocol), `<inix/server.h>`, `<inix/fs.h>`, ... |
| `servers`, `drivers` | the servers and drivers, one directory each |
| `sbin`, `bin` | commands, one directory each, with the manual page beside the source |
| `etc` | the default configuration |
| `contrib` | third-party code, unchanged: musl, compiler-rt's builtins, LibreSSL |
| `ports` | the ports tree (Chapter 9) |
| `share/mk` | the build system |
| `share/doc` | this handbook |
| `tools` | host tools: configuration, the disk image, the tests |
