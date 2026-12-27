# Inix

Inix is a small Unix-like operating system built on a microkernel.  The
kernel handles only address spaces, threads, scheduling, interrupts and
message passing.  Everything else runs as a user process: drivers, file
systems, the file name space, pipes, sockets, TCP/IP and the console.

It boots on x86-64 PCs and on arm64 machines (such as QEMU's `virt`)
with UEFI firmware, in QEMU or on real hardware, and uses every CPU.
It has:

- a shell on a framebuffer console, with line editing and job control;
- FAT and ext2/3/4 (with journal) on SATA, NVMe and USB disks;
- TCP/IP over IPv4 and IPv6, on Intel Ethernet or Intel Wi-Fi (WPA2);
- users, file permissions, logins and sudo;
- a POSIX C library (musl);
- per-process namespaces in the style of Plan 9, and jails;
- DMA confined by the IOMMU (VT-d, AMD-Vi);
- ports of third-party software, and LLVM, so it can build software
  itself.

The goals are code that is simple and well commented, and speed where it
matters most, which in a microkernel is message passing: a round trip
takes about half a microsecond.

## Quick start

On Fedora, for amd64:

    dnf install gcc binutils python3 qemu-system-x86 edk2-ovmf \
        parted dosfstools mtools e2fsprogs

Then:

    make defconfig      # or: make menuconfig
    make
    make run            # boots build/disk.img in QEMU
    make test           # boots without a window and runs the tests

For arm64, other hosts, and running on real hardware, see the handbook's
[Chapter 2](share/doc/building.md) and [Chapter 3](share/doc/hardware.md).

Log in as `root` (password `root`) or `user` (password `user`), in QEMU's
window (Alt-F1 to Alt-F4 for four terminals) or on your terminal, which
is the serial line.  Try `ls /bin`, `man -k file`, `ps`, `mount`,
`ls /srv`, `ping -c 3 10.0.2.2`, or `cat /data/README`.

## Documentation

**[The Inix Handbook](share/doc/README.md)** describes building,
using and administering Inix, how it works inside, and how to change
it.  It is written for readers who know how operating systems work.
To learn the design, start with
[Chapter 10, Architecture Overview](share/doc/overview.md).

Every command has a manual page beside its source (`bin/ls/ls.1`),
readable with `man` on the running system.  Each source file starts with
a comment saying what it does and how.

## Source tree

    sys/          the kernel (kern, vm, dev, arch/amd64, arch/arm64) and the UEFI loader (stand)
    lib/          libc (musl over Inix), libfs, libblk, libtty, libkbd, libman, libpci, LibreSSL
    include/inix/ Inix's own interfaces: <inix/proto.h> has every protocol
    servers/      vfs, tarfs, ext2fs, msdosfs, devfs, procfs, console, seat, pipe,
                  local, pty, inet, switch, pci, authd, timed
    drivers/      ahci, nvme, usb, e1000, iwm, i8042
    sbin/, bin/   commands, one directory each, with the manual page
    etc/          the root file system's configuration
    share/        the build system (mk), the handbook (doc), keymaps,
                  manual pages, the data partition's contents
    contrib/      musl, compiler-rt's builtins and LibreSSL, unchanged
    ports/        the ports tree
    tools/        configuration, image building, the integration tests

## Limits

This is a hobby system, and it has gaps:

- **Hardware:** AHCI, NVMe and USB disks, Intel e1000 Ethernet, the
  Intel Wireless 3165, PS/2 and USB keyboards and mice (no virtio, no
  sound, no graphics acceleration).  Without an IOMMU, a driver that
  uses DMA can reach all of memory through its device.
- **Kernel:** a big kernel lock, no preemption in the kernel, and no
  paging: the only memory reclaimed is caches kept in discardable
  memory objects (the file systems' data cache).
- **Processes:** no real `fork` (the C library emulates fork-then-exec),
  static programs only, and no set-user-id programs (servers do what
  they are mostly for).
- **Networking:** no IP fragment reassembly, TCP with Reno's
  congestion control and no selective acknowledgements (slow on lossy
  paths), and IPv6 without duplicate address
  detection, MLD, privacy addresses or DHCPv6.  Wi-Fi at legacy rates
  (54 Mb/s) and WPA2-PSK only.
- **The console:** its font has only Latin-1, and the shell takes every
  character to be one column wide.
- **Paths:** libc makes paths canonical before the VFS sees them, so
  `..` after a symbolic link goes back where the path came from.
- **Local sockets:** a local socket's name is not a file, and no
  descriptors or credentials pass over one.

## License

Inix is under the MIT license; see `LICENSE`.

## Third-party code

See `contrib/README.md` for how each was imported.

- musl (`contrib/musl`): MIT license, see `contrib/musl/COPYRIGHT`.
- compiler-rt's builtins (`contrib/compiler-rt`), for builds with LLVM's
  tools: Apache License 2.0 with LLVM Exceptions, see
  `contrib/compiler-rt/LICENSE.TXT`.
- LibreSSL (`contrib/libressl`): OpenSSL, SSLeay and ISC licenses, see
  `contrib/libressl/COPYING`.
- The console font, Spleen (`sys/dev/wsfont`): BSD 2-clause license, see
  `sys/dev/wsfont/LICENSE.spleen`.
- The Intel Wi-Fi driver's register definitions (`drivers/iwm/iwmreg.h`)
  come from OpenBSD's iwm(4), which Intel licenses under a BSD license
  (or the GPL; Inix uses the BSD license): see the file.

Ports fetch and build software under its own licenses, some GPL; none of
it is part of the base system.
