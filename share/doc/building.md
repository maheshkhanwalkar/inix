# Chapter 2. Building and Running Inix

## 2.1. Synopsis

Inix is built on a Linux host and run in QEMU, or on a real machine
from a disk image.  This chapter covers everything up to a login
prompt in QEMU.

After reading this chapter, you will know:

- which tools the build needs, for amd64 and for arm64;
- how to configure the system, and what the options are;
- what the build produces, and how the disk image is laid out;
- how to run Inix in QEMU, and change the virtual machine;
- how to run the test suite.

Before reading this chapter, you should be comfortable with `make` and
with running QEMU from the command line.

## 2.2. What the build needs

The build host is a Linux system.  It needs:

- a C compiler and linker for the target: GCC or Clang with GNU
  binutils for amd64, or Clang with LLVM's linker and tools (lld,
  llvm-objcopy, llvm-ar) for either architecture;
- Python 3, for the configuration tool, the image tools and the tests;
- QEMU and its UEFI firmware (OVMF for amd64, EDK2 for arm64);
- for the disk image: `parted`, `dosfstools`, `mtools` and
  `e2fsprogs`.

On Fedora, for amd64:

    host$ sudo dnf install gcc binutils python3 qemu-system-x86 edk2-ovmf \
        parted dosfstools mtools e2fsprogs

and for arm64 as well:

    host$ sudo dnf install clang lld llvm qemu-system-aarch64 edk2-aarch64

Building does not need root.  The disk image is assembled without
mounting anything (`tools/mkimage.sh`).

> **Tip:** if `/dev/kvm` exists and is accessible to you, QEMU uses
> KVM for amd64 and the system runs at nearly native speed.  arm64 is
> emulated on an x86 host, and is several times slower.

## 2.3. A first build

    host$ make defconfig      # write .config with the default options
    host$ make                # the loader, kernel, userland, initrd and disk image
    host$ make run            # boot build/disk.img in QEMU

The first build takes a few minutes, most of it the C library.  Later
builds rebuild only what changed: there is one non-recursive make for
the whole tree, so make sees every dependency, headers included.

`make run` opens QEMU's window, with the framebuffer console, and
connects the serial line to your terminal.  The system comes up at a
login prompt on both.  Log in as `root` with password `root`, or as
`user` with password `user`.

## 2.4. Make targets

| Target | What it does |
|---|---|
| `make defconfig` | write `.config` with the default options |
| `make menuconfig` | change the options in a curses menu |
| `make olddefconfig` | add options new since `.config` was written, with their defaults |
| `make savedefconfig` | write `defconfig` with only the options that differ from the defaults |
| `make` | build everything, up to the disk image |
| `make run` | boot the disk image in QEMU |
| `make test` | boot without a window and run the integration tests (Section 2.9) |
| `make sdk` | the SDK for building ports on the host (Chapter 9) |
| `make dist` | a release's sets, in `build/dist`, for `sysupgrade` (Section 5.13); builds the SDK, for the sysroot |
| `make port P=category/name` | build one port's package (Chapter 9) |
| `make runner` | the image of the virtual machine the ports' builds run Inix's programs in (Chapter 9) |
| `make clean` | remove the build directory |

Two variables apply to every target.  `O=dir` puts the build in `dir`
rather than `build/`, and `CONFIG=file` reads the configuration from
`file` rather than `.config`.  Together they let several
configurations sit side by side:

    host$ make CONFIG=.config.arm64 O=build/arm64 run

`V=1` shows each command as it runs.

## 2.5. Configuration

The configuration language is a subset of Linux's Kconfig, implemented
in `tools/kconfig/kconfig.py`, with a curses front end in
`menuconfig.py`.  `make` turns `.config` into
`build/include/generated/config.h` for the C code, and the makefiles
read `.config` directly.

The options, by file:

| File | Options |
|---|---|
| `Kconfig` | the architecture (amd64 or arm64); the toolchain (GCC, Clang with GNU binutils, or Clang with LLVM's tools) and a cross prefix; optimization flags; debug information; warnings as errors |
| `sys/Kconfig` | SMP and the CPU limit (64); the clock rate (100 Hz); the time slice (5 ticks); the thread limit (4096); the main thread's stack (256 KiB); the IOMMU; init's path; kernel assertions (`DIAGNOSTIC`); the kernel log's size; the serial and framebuffer consoles |
| `sys/stand/efiboot/Kconfig` | the loader's preferred screen size (1920x1080) |
| `drivers/Kconfig` | the drivers: i8042 (PS/2), ahci (SATA), nvme, e1000, usb (xHCI, hubs, keyboards, mice, disks), iwm (Intel Wireless 3165), virtio-gpu (virtual machines' display), and whether the image carries the Wi-Fi firmware and `wpa_supplicant` |
| `servers/Kconfig` | msdosfs, ext2fs, inet, pty, pipe, local |
| `share/Kconfig` | the disk image: the sizes of the EFI system partition and the root partition, the root's file system, the ports installed in `/local`, and whether the image can build ports itself |

A server or driver that is configured out is left out of the image,
and init skips it at boot.

> **Note:** after pulling changes that add options, run `make
> olddefconfig`, which keeps your choices and gives new options their
> defaults.

### 2.5.1. Configuring for arm64

arm64 needs Clang and LLVM's tools (the `TOOLCHAIN_LLVM` choice).  Its
default configuration is `sys/arch/arm64/conf/defconfig`.  Keep it in
a file and directory of its own, beside the amd64 build:

    host$ make CONFIG=.config.arm64 O=build/arm64 defconfig \
        DEFCONFIG=sys/arch/arm64/conf/defconfig
    host$ make CONFIG=.config.arm64 O=build/arm64
    host$ make CONFIG=.config.arm64 O=build/arm64 run

The i8042 driver and the IOMMU support are amd64's, and are not
configured for arm64.

## 2.6. What gets built

| File | What it is |
|---|---|
| `build/stand/BOOTX64.EFI` | the loader, a UEFI application (`BOOTAA64.EFI` on arm64) |
| `build/sys/inix` | the kernel, an ELF executable linked at `0xffffffff80000000` |
| `build/destdir/` | the installed system: programs, libraries, manual pages, `/etc`, keymaps |
| `build/initrd.tar` | a ustar archive of the few programs in `build/destdir` that reach the root (`INITRD_PROGS` in `share/mk/inix.user.mk`) |
| `build/root/` | the root partition's contents |
| `build/disk.img` | the disk image |

Programs are static ELF executables, linked at 4 MiB
(`lib/csu/<machine>/ld.script`).  With LLVM's tools, the compiler's
support routines come from `contrib/compiler-rt`; with GCC, from
libgcc.

### 2.6.1. The disk image

The disk image has a GPT with two partitions:

1. **The EFI system partition** (FAT32, 64 MiB by default) holds the
   loader as `EFI/BOOT/BOOTX64.EFI`, the kernel as `inix/inix`, and the
   initrd as `inix/initrd.tar`.  It is mounted at `/boot`.
2. **The root partition** (ext4 by default, 256 MiB) is the root file
   system: all of `build/destdir`, a home directory for each user
   from uid 1000 up, `var`, `local` (the ports' packages), and a copy
   of the source tree in `src`.  `var/db/sysupgrade` records the
   release installed, for `sysupgrade` to upgrade from.

The initrd holds only what reaches the root: the console, the VFS,
the PCI server, the disk drivers, ext2fs and fsck.ext2, and a shell
with `mount`, `ls` and `cat` for when the root cannot be mounted.
Chapter 4 describes the layout as a user sees it.

## 2.7. Running in QEMU

On amd64, `make run` starts QEMU with:

- a q35 machine, which has an AHCI controller on board;
- OVMF as its firmware;
- 4 CPUs and 8 GiB of memory;
- an e1000e network card on QEMU's user-mode network;
- an AMD IOMMU (`IOMMU=intel` for Intel's, `IOMMU=none` for none);
- the serial line on your terminal;
- KVM, if `/dev/kvm` is there.

On arm64, it starts a `virt` machine with a GICv2 (and its v2m frame,
for MSI), EDK2's firmware, 4 CPUs and 4 GiB, the disk on NVMe (EDK2's
firmware for `virt` has no AHCI driver), the same network card, and a
`ramfb` display.

Variables change the machine:

| Variable | Default | Meaning |
|---|---|---|
| `QEMU_SMP` | 4 | the number of CPUs |
| `QEMU_MEM` | 8G (amd64), 4G (arm64) | memory |
| `QEMU_NET` | `-nic user,model=e1000e` | the network |
| `QEMU_ACCEL` | KVM if available | acceleration |
| `QEMU_EXTRA` | | anything else for QEMU's command line |
| `IOMMU` | `amd` | `amd`, `intel` or `none` (amd64) |
| `BOOT_DISK` | `sata` | `sata`, or `usb` to boot from a USB drive behind an xHCI controller (amd64) |

For example, a single CPU with 1 GiB, and port 80 of the guest
forwarded to port 8080 of the host:

    host$ make run QEMU_SMP=1 QEMU_MEM=1G \
        QEMU_NET="-nic user,model=e1000e,hostfwd=tcp::8080-:80"

### 2.7.1. QEMU's network

QEMU's user-mode network puts the machine behind a NAT.  Inix gets
10.0.2.15 by DHCP, the host is 10.0.2.2, and a name server is at
10.0.2.3.  For IPv6, QEMU's router advertises `fec0::/64`.

> **Note:** QEMU's user-mode network terminates TCP connections inside
> QEMU and opens new ones from the host.  The guest therefore never
> sees a real peer's round trips, losses or sequence numbers.  Network
> code that works in QEMU can still fail on a real network; test it on
> real hardware too.

### 2.7.2. Consoles

The login prompt appears both in QEMU's window, the framebuffer
console with four terminals (Alt-F1 to Alt-F4 switch between them),
and on your terminal, the serial line, which is also terminal 1.  To
stop the machine, run `poweroff` as root, which unmounts the file
systems cleanly, or close QEMU's window.

## 2.8. Build pitfalls

- **Compiler flags are not dependencies.**  After changing flags in
  the configuration, delete `build/user` and `build/musl/obj/lib`, or
  run `make clean`.
- **Removed programs stay installed.**  `build/destdir` and
  `build/root` (the root partition's contents) keep whatever was put
  there.  After removing a program, delete both.
- **Check make's exit status,** not its output: a missing rule shows
  up only as `*** No rule to make target`.

## 2.9. Testing

`make test` boots the image without a window and on a snapshot, so the
image is left as it was, then runs the integration tests:

    host$ make test
    ...
    68 of 68 passed, 2 skipped

The test driver, `tools/test/run.py`:

1. waits for the login prompt;
2. logs in as root on the serial line;
3. types each command of `tools/test/cases` and checks what it prints
   against regular expressions;
4. powers the system off, which must go cleanly.

It takes about ten minutes, and the console's output goes to
`build/test.log`.  `make test` adds devices for the tests: a second
small disk on the other kind of controller (NVMe on amd64, AHCI on
arm64), a USB disk behind a hub, and on amd64 QEMU's `edu` device, so
that the IOMMU test has DMA to confine.  Each IOMMU is worth a run:
`make test IOMMU=intel`, `make test IOMMU=none`.  The virtio GPU is
drawn with the host's GPU, and the 3D cases run, when the host has a
render node (`/dev/dri/renderD128`, or `QEMU_GL_RENDERNODE=...`: on a
machine with two GPUs, say which; `QEMU_GL_RENDERNODE=` for none).

For a configuration with ports in its image, `tools/test/ports.cases`
tests them, including building ports on Inix:

    host$ make test CASES=tools/test/ports.cases

Chapter 21 describes the cases file, the test programs, the benchmark,
and how to write a test.
