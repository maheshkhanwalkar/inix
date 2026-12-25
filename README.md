# Inix

Inix is a small Unix-like operating system built on a microkernel. The
kernel handles only address spaces, threads, scheduling, interrupts and
message passing. Everything else runs as a user process: drivers, file
systems, the file name space, pipes, sockets, TCP/IP and the console.

It boots on x86-64 PCs with UEFI firmware, and on arm64 machines with
UEFI and ACPI such as QEMU's `virt`, and uses every CPU. It has:

- a shell on a framebuffer console, with line editing and job control;
- FAT and ext2/3/4 (with journal) on SATA disks;
- TCP/IP over IPv4 and IPv6;
- users, file permissions, logins and sudo;
- a POSIX C library (musl);
- per-process namespaces in the style of Plan 9.

The goals are code that is simple and well commented, and speed where it
matters most, which in a microkernel is message passing: a round trip
takes about half a microsecond.

## Quick start

You need GCC (or Clang) and GNU binutils for x86-64, Python 3, QEMU and
OVMF, and for the disk image `parted`, `dosfstools`, `mtools` and
`e2fsprogs`. On Fedora:

    dnf install gcc binutils python3 qemu-system-x86 edk2-ovmf \
        parted dosfstools mtools e2fsprogs

Then:

    make defconfig      # or: make menuconfig
    make
    make run            # boots build/disk.img in QEMU
    make test           # boots without a window and runs the tests

For arm64 (with Clang, LLVM's tools and `qemu-system-aarch64`), see
[building](share/doc/building.md#arm64).

Log in as `root` (password `root`) or `user` (password `user`), in QEMU's
window (Alt-F1 to Alt-F4 for four terminals) or on your terminal, which
is the serial line. Try `ls /bin`, `man -k file`, `ps`, `mount`,
`ls /srv`, `ping -c 3 10.0.2.2`, or `cat /data/README`.

## Documentation

The design and the code are described in `share/doc`:

| Document | What it covers |
|---|---|
| [overview](share/doc/overview.md) | **start here**: the pieces, how they talk, boot to login, where the code is |
| [building](share/doc/building.md) | building, configuring, the disk image, running, testing |
| [using](share/doc/using.md) | the system from the shell: accounts, the shell, manual pages, things to try |
| [kernel](share/doc/kernel.md) | memory, processes and threads, scheduling, handles, system calls, devices, signals |
| [ipc](share/doc/ipc.md) | message passing, badges, notifications, protocols, and writing a server |
| [userland](share/doc/userland.md) | init, the name service, how processes start, the servers and drivers, authd |
| [filesystems](share/doc/filesystems.md) | the VFS, libfs, the block cache, tarfs, msdosfs, ext2fs |
| [namespaces](share/doc/namespaces.md) | per-process namespaces and `/srv` |
| [networking](share/doc/networking.md) | TCP/IP (inet) and local sockets |
| [terminals](share/doc/terminals.md) | input, the seat, keymaps, the console, the line discipline, ptys |
| [libc](share/doc/libc.md) | musl over Inix: system calls, descriptors, spawn, threads, epoll |
| [security](share/doc/security.md) | the protection model, and its gaps |
| [porting](share/doc/porting.md) | what a new machine needs |

Every command has a manual page beside its source (`bin/ls/ls.1`),
readable with `man` on the running system. Each source file starts with
a comment saying what it does and how.

## Source tree

    sys/          the kernel (kern, vm, dev, arch/amd64, arch/arm64) and the UEFI loader (stand)
    lib/          libc (musl over Inix), libfs, libtty, libkbd, libman, libpci
    include/inix/ Inix's own interfaces: <inix/proto.h> has every protocol
    servers/      vfs, tarfs, ext2fs, msdosfs, console, seat, pipe, local,
                  pty, inet, pci, authd
    drivers/      ahci, nvme, e1000, i8042
    sbin/, bin/   commands, one directory each, with the manual page
    etc/          the root file system's configuration
    share/        the build system (mk), documentation (doc), keymaps,
                  manual pages, the data partition's contents
    contrib/      musl and compiler-rt's builtins, unchanged
    tools/        configuration, image building, the integration tests

## Limits

This is a hobby system, and it has gaps:

- **Hardware:** AHCI and NVMe disks and Intel e1000 Ethernet only (no
  virtio, no USB).  The IOMMU (VT-d, AMD-Vi) confines devices' DMA, but
  without one a driver that uses DMA can reach all of memory through
  its device.
- **Kernel:** a big kernel lock, and no preemption in the kernel.
- **Processes:** no `fork` or `exec` (`posix_spawn` makes processes),
  and no set-user-id programs (authd does what they are mostly for).
- **Networking:** no IP fragment reassembly, no TCP window scaling
  (64 KiB in flight per connection), and IPv6 without duplicate address
  detection, MLD, privacy addresses or DHCPv6.
- **The console:** its font has only Latin-1, and the shell takes every
  character to be one column wide.
- **Paths:** libc makes paths canonical before the VFS sees them, so
  `..` after a symbolic link goes back where the path came from.
- **Local sockets:** a local socket's name is not a file, and no
  descriptors or credentials pass over one.

## License

Inix is under the MIT license; see `LICENSE`.

## Third-party code

- musl (`contrib/musl`): MIT license, see `contrib/musl/COPYRIGHT`.
- compiler-rt's builtins (`contrib/compiler-rt`), for builds with LLVM's
  tools: Apache License 2.0 with LLVM Exceptions, see
  `contrib/compiler-rt/LICENSE.TXT`.
- The console font, Spleen (`sys/dev/wsfont`): BSD 2-clause license, see
  `sys/dev/wsfont/LICENSE.spleen`.
