# Building, running and testing

## What you need

- GCC (or Clang) and GNU binutils for x86-64
- Python 3, for the configuration tool and the tests
- QEMU (`qemu-system-x86_64`) and OVMF, QEMU's UEFI firmware
- for the disk image: `parted`, `dosfstools`, `mtools`, `e2fsprogs`

On Fedora:

    dnf install gcc binutils python3 qemu-system-x86 edk2-ovmf \
        parted dosfstools mtools e2fsprogs

For arm64 (below), Clang with LLVM's linker and tools, and QEMU's
aarch64 machines and firmware too:

    dnf install clang lld llvm qemu-system-aarch64 edk2-aarch64

Building as root isn't needed: the image is made without mounting
anything (`tools/mkimage.sh`).

## Make targets

| Target | What it does |
|---|---|
| `make defconfig` | write `.config` with the default options |
| `make menuconfig` | change the options in a curses menu |
| `make savedefconfig` | write `defconfig` with the options that differ from the defaults |
| `make` | build the loader, the kernel, the userland, the initrd and the disk image |
| `make run` | boot `build/disk.img` in QEMU |
| `make test` | boot without a window and run the integration tests |
| `make clean` | remove `build/` |
| `make V=1` | show the commands as they run |

Everything goes into `build/` (`O=dir` to change that).

## Configuration

The configuration language is a subset of Linux's Kconfig,
implemented in `tools/kconfig/kconfig.py`, with a curses front end in
`menuconfig.py`.  `make` turns `.config` into
`build/include/generated/config.h`, and the makefiles read `.config`
directly.  The options:

| File | Options |
|---|---|
| `Kconfig` | architecture, toolchain (GCC or Clang, a cross prefix), optimization flags, debug info, `-Werror` |
| `sys/Kconfig` | SMP and the CPU limit (64), the clock rate (100 Hz), the time slice (5 ticks), the thread limit (4096), the user stack size (256 KiB), init's path, assertions (`DIAGNOSTIC`), the kernel log size, the serial and framebuffer consoles |
| `sys/stand/efiboot/Kconfig` | the preferred screen size (1920x1080) |
| `drivers/Kconfig` | i8042 (keyboard and mouse), ahci (SATA), nvme (NVMe), e1000 (Ethernet) |
| `servers/Kconfig` | msdosfs, ext2fs, inet, pty, pipe, local |
| `share/Kconfig` | the sizes of the EFI system partition and of the data partition, and the data partition's file system (ext4) |

A server or driver that is configured out is left out of the initrd,
and init skips it.

### arm64

Inix also runs on arm64 machines with UEFI and ACPI, such as QEMU's
`virt`, built with Clang and LLVM's tools (the `TOOLCHAIN_LLVM`
choice).  Its configuration can sit beside the amd64 one, with its own
build directory:

    make CONFIG=.config.arm64 O=build/arm64 defconfig \
        DEFCONFIG=sys/arch/arm64/conf/defconfig
    make CONFIG=.config.arm64 O=build/arm64
    make CONFIG=.config.arm64 O=build/arm64 run     # or test

QEMU has no KVM for it on an x86 host, so it is emulated, and slow.
The i8042 driver and the IOMMUs are amd64's and not configured.

## The build

There is one, non-recursive make.  The top-level `Makefile` includes a
`files.mk` fragment from each component, so make sees the whole
dependency graph:

- `sys/Makefile.kern.mk`, `sys/conf/files.mk`, `sys/arch/*/conf/files.*.mk`:
  the kernel
- `sys/stand/efiboot/files.mk`: the loader
- `share/mk/inix.user.mk`: libc (`lib/libc/musl.mk`), the libraries,
  every program (`bin/files.mk`, `sbin/files.mk`, `servers/files.mk`,
  `drivers/files.mk`, `tools/test/files.mk`), the manual pages, and the
  initrd
- `share/mk/inix.image.mk`: the disk image and the QEMU targets
- `share/mk/inix.amd64.mk` (`inix.arm64.mk`): the machine's compiler
  flags and QEMU's command line

A program is declared in its directory's `files.mk`:

```make
PROGS += servers/vfs
servers/vfs_SRCS := servers/vfs/vfs.c
servers/vfs_DEST := sbin/vfs        # where it goes in the root (default: its name)
servers/vfs_LIBS := libfs           # libraries besides libc
```

Programs are static executables linked at 4 MiB (`lib/csu/<machine>/ld.script`).
With LLVM's tools, the compiler's support routines come from
`contrib/compiler-rt` (`libclang_rt.builtins.a`); with GCC, from its libgcc.

### Pitfalls

- **Compiler flags aren't dependencies.**  After changing flags, delete
  `build/user` and `build/musl/obj/lib` (or `make clean`).
- **Removed programs stay installed.**  `build/destdir` (the initrd's
  contents) and `build/data` (the data partition's) keep whatever was
  put there.  After removing a program, delete both.
- Check make's exit status rather than grepping its output for
  "error": a missing rule shows up as `*** No rule to make target`.

## What gets built

| File | What it is |
|---|---|
| `build/stand/BOOTX64.EFI` | the loader, a PE/COFF UEFI application |
| `build/sys/inix` | the kernel, an ELF executable linked at `0xffffffff80000000` |
| `build/destdir/` | the root file system: programs, manual pages, `etc`, keymaps |
| `build/initrd.tar` | a ustar archive of `build/destdir` |
| `build/data/` | the data partition's contents |
| `build/disk.img` | the disk image |

The disk image has a GPT with two partitions:

1. **The EFI system partition** (FAT32, 64 MiB): `EFI/BOOT/BOOTX64.EFI`,
   `inix/inix` (the kernel) and `inix/initrd.tar`.  It is mounted at
   `/boot`.
2. **The data partition** (ext4 by default): `share/data` (a README),
   a copy of the source in `src/`, and the directories `/etc/rc` binds
   over the read-only root: `etc` (a writable copy of the initrd's),
   `home` (one directory for each user from uid 1000 up, owned by
   them), `root` and `tmp`.  It is mounted at `/data`.

The root is the initrd itself, served read-only by tarfs: `/bin`,
`/sbin`, `/share`, and the mount points `/boot`, `/data`, `/home`,
`/mnt`, `/root`, `/srv` and `/tmp`.

## Running

`make run` starts QEMU with:

- a q35 machine, which has an AHCI controller on board;
- OVMF as its firmware;
- 4 CPUs and 8 GiB of memory;
- an e1000e network card on QEMU's user-mode network;
- an AMD IOMMU (`IOMMU=intel` for Intel's, `IOMMU=none` for none);
- the serial line on your terminal.

It uses KVM if `/dev/kvm` is there.  The variables `QEMU_SMP`,
`QEMU_MEM`, `QEMU_NET`, `QEMU_ACCEL` and `QEMU_EXTRA` change that:

    make run QEMU_SMP=1 QEMU_MEM=1G
    make run QEMU_NET="-nic user,model=e1000e,hostfwd=tcp::8080-:80"

On arm64, `make run` starts a `virt` machine with a GICv2 (and its v2m
frame, for MSI), EDK2's firmware, 4 CPUs and 4 GiB, the disk on NVMe
(EDK2's firmware for `virt` has no AHCI driver), the same network card,
and a `ramfb` display.

`make test` gives each machine a second, small disk on the other kind of
controller (NVMe on amd64, AHCI on arm64), so both disk drivers are
tried on both.

The system comes up at a login prompt both in QEMU's window (the
framebuffer console's four terminals, Alt-F1 to Alt-F4) and on your
terminal (the serial line, which is terminal 1 too).  Log in as `root`
or `user`; each one's password is its name.

QEMU's user-mode network puts the machine behind a NAT: it gets
10.0.2.15 by DHCP, the host is 10.0.2.2, and a name server is at
10.0.2.3.  For IPv6, QEMU's router advertises `fec0::/64`.

## Testing

`make test` boots the image without a window (`-display none`) and on
a snapshot (`-snapshot`), so the image is left as it was, with QEMU's
`edu` device added for iommutest to aim DMA with.  Each IOMMU is worth
a run: `make test IOMMU=intel`, `make test IOMMU=none`.
`tools/test/run.py` then:

1. waits for the login prompt;
2. logs in as root on the serial line;
3. types each command of `tools/test/cases` and checks what it prints;
4. powers the system off, which must go cleanly.

It takes about ten minutes.  The console's output goes to
`build/test.log`.

### The cases file

```
== the name of a case
== a case for some machines only [amd64]
$ command               typed on the serial line
expected                a regular expression (re.search), one per line
^exact$                 anchored, for a whole line
% command               typed on the PS/2 keyboard (through QEMU's monitor)
! command               a QEMU monitor command (mouse_move 10 5, sendkey ...)
# a comment
```

The expected lines must each match a line of the output, in order.
`<Tab>` in a command types a Tab, for testing the shell's completion.
A case fails at its first command whose output doesn't match.  Each
command has 30 seconds.  A case naming machines is skipped on the others
(arm64 has no PS/2 keyboard or mouse).

### The test programs

Most of the checking is done by C programs installed in `/tests`.
Each prints one line per check, `ok` or `FAIL`, and ends with
`name: N failed`, which the cases file looks for:

| Program | What it checks |
|---|---|
| `musltest` | the C library: start-up, stdio, files, threads and TLS, signals, processes, sockets, time |
| `sectest` | what a user other than root must not be able to do (run as `user`) |
| `fstest` | a file system worked hard: big and sparse files, deep extent trees, renames |
| `sigtest` | interrupted and restarted calls, stopping and continuing, handlers |
| `thrtest` | `clone`, futexes, the word an exiting thread clears, the exit race, watched badges |
| `epolltest` | epoll on pipes and TCP sockets |
| `memtest` | memory objects and shared memory |
| `ptytest` | pseudo-terminals and process descriptors |
| `kbdtest` | keymaps |
| `inputtest` | the seat's events, as a monitor |
| `vfstest` | the VFS while a file system hangs |
| `nstest` | namespaces, `/srv`, and becoming someone |

### The benchmark

`/tests/benchtest` is not a test case: it times the basic operations
and prints what each costs.  It covers:

- system calls;
- IPC round trips;
- calls through the servers (devfs, the VFS, pipes);
- page faults and mappings;
- spawning;
- file throughput on `/data` (ext2fs) and `/boot` (msdosfs).

Run it in `make run` on an otherwise idle system.  Try it with
`QEMU_SMP=1` too: there the cost of waking another processor drops
out.  Under KVM that cost is several microseconds, much more than on
real hardware.

### Running some of the cases

To run a few cases rather than all of them, write them to a file of
your own (it must start with a `==` line) and run:

    python3 tools/test/run.py --log /tmp/one.log mycases -- \
        qemu-system-x86_64 <the flags from share/mk/inix.amd64.mk> \
        -display none -snapshot -no-reboot

`make -n test` prints the full command line to copy.

### Writing a test

For a quick check of a command, add a case to `tools/test/cases`.  For
anything with more than a few steps, write a program in
`tools/test/<name>/<name>.c` in the style of the others: a `check(what,
ok)` function, one call per check, and a final count.  Add it to
`TEST_PROGS` in `tools/test/files.mk` and add a case that runs it:

```
== what it tests (nametest)
$ /tests/nametest
^nametest: 0 failed$
```

A test of a bug fix should fail without the fix.  Run it both ways
before committing.
