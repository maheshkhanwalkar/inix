# Inix

Inix is a small Unix-like operating system built on a microkernel. The
kernel handles only address spaces, threads, scheduling, interrupts and
message passing. Everything else runs as a user process: drivers, file
systems, the console, the name space and pipes. It boots on x86-64 PCs
with UEFI firmware, uses every CPU, and runs a shell on a framebuffer
console. It reads and writes FAT and ext2/3/4 file systems on SATA disks,
and has users, file permissions and logins.

The goals are code that is simple and well commented, and speed where it
matters most, which in a microkernel is message passing.

## Quick start

You need GCC (or Clang) and GNU binutils for x86-64, Python 3, QEMU and
OVMF (UEFI firmware for QEMU). Building the disk image also needs
`parted`, `dosfstools`, `mtools` and `e2fsprogs`. On Fedora:

    dnf install gcc binutils python3 qemu-system-x86 edk2-ovmf \
        parted dosfstools mtools e2fsprogs

Then:

    make defconfig      # or: make menuconfig
    make
    make run            # boots build/disk.img in QEMU

`make run` boots into the display, at its login screen, on the QEMU
window; the console is on its terminals (Ctrl-Alt-F1 to F4) and on your
terminal (the serial line), and takes input from both. `gui on` in
`/etc/rc` is what boots into the display: take it out to boot to the
console. Once logged in, `term &` opens another terminal window.

`make test` boots the system without a window, logs in and runs the
commands in `tools/test/cases` (files on each file system, pipes,
signals, users, the keyboard and mouse, the display, networking),
checking what they print.
It works on a snapshot, so the disk image is left as it was.

Log in as `root` (password `root`) or `user` (password `user`), and
change the passwords with `passwd`. `adduser` makes more accounts, `su`
switches user, `sudo` runs a command as root as `/etc/sudoers` allows
(the group `wheel`, which `user` is in, may run anything), and
`poweroff`, `reboot` or `shutdown -r|-h|-p` end the session cleanly (as
root).

The shell edits lines as other shells do (^A, ^E, ^W, ^U, ^K, ^Y, the
cursor keys). Tab completes commands and `$VARIABLES`, and a command's
options and arguments from its manual page: `ls -<Tab>` lists the
options with what each does, `sudo -u <Tab>` the users, `kill <Tab>` the
processes, and words without a page are file names. Up and Down go
through the history, among the lines that start with what
is typed, and ^R searches it. As you type, the shell suggests in grey
how the line may go on, from the history or a sole completion: Right
takes it, ^Right takes a word of it. The history is kept in
`~/.sh_history`. Alt-F1 to Alt-F4 switch between four terminals.

Every command has a manual page: `man ls`, `man 5 sudoers`, and
`man -k word` to find one. A page (`bin/ls/ls.1`, next to the program)
is text with a few lines saying what the options and the operands are
(`.opt -u user`, `.args command`), which `man` shows and the shell
completes from; `man 5 man` describes the format.

Things to try at the prompt:

    ls -l /bin
    id; ls -l /etc
    cat /data/README
    grep -n sched_block_to /data/src/sys/kern/kern_ipc.c
    ls /bin | grep '^c' | wc -l
    ps; lsblk; mount; uptime; free; date
    sleep 100           # then ^C
    sleep 100 &         # then: kill $!
    ifconfig; route; netstat
    ping -c 3 10.0.2.2; host example.com
    ping -c 3 fec0::2   # IPv6: QEMU's host, through the prefix its router gives
    fetch http://example.com/
    nc -l 80            # with QEMU_NET="-nic user,model=e1000e,hostfwd=tcp::8080-:80",
                        # then on the host: nc localhost 8080

QEMU's user mode networking puts the machine behind a NAT: it gets
10.0.2.15 by DHCP, the host is 10.0.2.2 and a name server 10.0.2.3.

## Configuration

`make menuconfig` is a curses interface to the configuration (`.config`).
The configuration language is a subset of Linux's Kconfig, implemented by
`tools/kconfig/kconfig.py`. Options include:

- the kernel: SMP and the CPU limit, the clock rate, the time slice, the
  thread limit, stack sizes, the framebuffer console, assertions;
- the loader: the preferred screen resolution;
- the userland (`drivers/Kconfig`, `servers/Kconfig`): the keyboard and
  mouse, SATA and Ethernet drivers, the FAT and ext2/3/4 file systems, pipes,
  local sockets, networking, the display;
- the disk image: the sizes of the EFI system partition and of the data
  partition, and the data partition's file system (ext4 by default).

`make savedefconfig` writes the options that differ from the defaults.

## Source tree

The layout follows the BSDs:

    sys/                the kernel
      kern/             machine independent: processes, threads, the
                        scheduler, IPC, system calls, ELF loading
      vm/               physical memory, address spaces, kernel memory
      dev/              the early framebuffer console, ACPI, fonts
      sys/              kernel headers (<inix/sys/...> for user code)
      arch/amd64/       machine dependent code and <machine/...> headers
      stand/efiboot/    the UEFI bootloader
      conf/             source lists
    common/             code shared by the kernel and the loader
    lib/
      csu/              program start-up (crt0) and the user link script
      libc/             the C library: musl, over Inix's system interface
      libfs/            the file system server framework and block cache
      libpci/           PCI for drivers, through the pci server
      libman/           manual pages, for man and the shell
      libkbd/           keymaps: what keys type, and what a terminal sends
      libtty/           the terminal line discipline, for the console and ptys
      libdraw/          drawing: anti-aliased shapes, pixmaps, text
      libgui/           windows on the display, for programs
    include/inix/       Inix's own interfaces, <inix/...>
    contrib/            code from elsewhere: musl
    sbin/               init, mount, umount, ifconfig, route, ...
    bin/                commands: sh, ls, cat, cp, grep, nc, fetch, ...
    servers/            console, seat, display, vfs, tarfs, pipe, local,
                        pty, msdosfs, ext2fs, authd, inet, pci
    drivers/            i8042, ahci, e1000
    etc/                configuration files for the root file system
    share/mk/           build system fragments
    share/data/         initial contents of the data partition
    share/man/          manual pages that belong to no program
    share/keymaps/      keymaps, in /share/keymaps
    share/fonts/        fonts (DejaVu, under its own licence), in /share/fonts
    tools/              host tools: kconfig, image building, font
                        conversion, the integration tests (test/)

The build is a single non-recursive make. Every component adds a
`files.mk` fragment, so make sees the whole dependency graph.

## How it works

### The kernel

On boot the loader reads the kernel and the initrd from the EFI system
partition and maps the kernel into the top 2 GiB. It also maps all RAM
at `0xffff800000000000` and passes a `struct bootinfo` (see
`sys/sys/bootinfo.h`): the memory map, the framebuffer, the ACPI tables
and the time of day.

The kernel takes a big kernel lock on entry and is not preemptible. That
keeps every kernel path simple, and since the kernel does so little the
lock is held only briefly. Each CPU has its own run queues (by priority)
and steals work from others when it runs out. The timer, scheduling and
TLB shootdowns use the local APIC; ACPI provides the CPUs and the
interrupt routing.

User code reaches the kernel through about forty system calls
(`sys/sys/syscall.h`), each handled next to what it works on
(`sys/sys/sysproto.h` says where). Kernel objects (processes, endpoints, device
resources, memory objects) are named by handles in a per-process table. Every handle carries a *badge*, a
number its holder cannot change, which the receiver of a message sees.
New processes are created with `spawn` from an ELF image, not with
`fork`. The parent chooses the handles the child starts with and names
them; the child finds them with `startup_handle("name")`.

Drivers are user processes and reach their devices only through
*device resources* (`sys/sys/devres.h`): kernel objects for a range of
physical addresses, I/O ports or interrupt lines. Mapping device memory
(`vm_map_phys`), using I/O ports (`ioport_enable`) and binding an
interrupt (`irq_bind`, `irq_bind_msi`) each take one that covers what
is asked for. The kernel gives init resources covering everything;
init gives each driver its own part, and the PCI drivers get theirs
from the pci server. Whatever the resource, the kernel never maps RAM
(the initrd, read-only, is the one exception), so a driver cannot reach
the kernel's or another process's memory through the CPU. I/O ports go
by the I/O permission bitmap of each CPU's TSS, loaded with the running
process's ports: user code runs with IOPL 0, so it cannot turn
interrupts off either. Devices can still write anywhere in memory by
DMA, since there is no IOMMU support, so the drivers that use DMA (ahci
and e1000) are still trusted with the whole machine.

Each process has credentials, a user id, a group and up to 16
supplementary groups, which it passes on to the processes it spawns.
The kernel lets only root change them, and does not check them
otherwise: a server asks the kernel who is calling (`ipc_cred`, by the
reply token) and decides for itself.

Signals work as in Unix, without stopping and continuing: `kill` sends
one to a process or a process group, and each is ignored, caught by a
handler, or kills the process. A thread waiting in the kernel stops
with `EINTR`. The handler runs on the thread's own stack, in a frame
the kernel builds there (`sys/kern/kern_sig.c`, and `cpu_sendsig` for
each machine). The console sends `SIGINT` for ^C to the foreground
process group, which the shell sets to the job it waits for.

### Message passing

IPC is synchronous and unbuffered, in the style of L4 and seL4
(`sys/kern/kern_ipc.c`):

- A message is a label, four words in registers, optionally up to 64 KiB
  of bulk data, and optionally one handle.
- `call` sends to an endpoint and waits for the reply; a server waits in
  `recv` and answers with `reply_recv`, which replies and waits for the
  next message in one system call.
- When the receiver is waiting, the kernel switches straight to it on
  the same CPU, without going through the scheduler. Bulk data is copied
  once, from address space to address space.
- *Notifications* are bits set on an endpoint without blocking.
  Interrupts reach drivers this way, and so does the death of a process
  being watched.
- *Memory objects* (`sys/sys/memobj.h`) are for data too large to copy:
  pages that every process holding a handle may map, and see each
  other's writes in. The handle passes in a message like any other; a
  handle made read-only (by its badge, which cannot be changed) maps
  only read-only, however far it is passed on. An object may grow, never
  shrink. libc makes them descriptors (`memfd_create`, `ftruncate`,
  `mmap`), as POSIX programs expect, which a child inherits like any;
  futexes without `FUTEX_PRIVATE_FLAG` (process-shared mutexes and
  semaphores) work across the processes sharing one.

A round trip (call, reply) takes about 0.5 µs under KVM, and a null
system call about 35 ns.

### The userland

`init` is the first process and also the *name service*, which maps
names such as `vfs`, `console` or `blk/sd0p1` to handles (only root may
register them). A second thread of init starts the servers from the
initrd, runs `/etc/rc` and keeps `login` running on the console, and
`greeter` on the display if `/etc/rc` asks (`gui on`). Asked
by `shutdown` and friends, init unmounts every file system, so each is
written back and left clean, and then has the kernel restart or power
off the machine (through ACPI).

The protocols between processes are in `include/inix/proto.h`:

- **Files.** An open file is a badged handle to the server that holds it,
  and reads and writes go straight to that server. libc turns file
  descriptors into these handles, so `read(2)` is a single IPC call.
- **The VFS** (`servers/vfs`) keeps the mount table. It resolves a path
  to a file system and forwards the open, with the client's credentials
  in front of the path; the handle the file system returns goes back to
  the client. Bind mounts show a directory again elsewhere: `/etc/rc`
  shows `etc`, `home`, `root` and `tmp` from the data partition in the
  read-only initrd's root. Symbolic links are followed here too, so
  one may lead to another file system: a file system that meets a link
  on a path hands its target back to the VFS, which asks again.
- **File systems** are built on libfs, which runs the server loop, keeps
  the table of open files and checks permissions (the mode bits and the
  sticky bit, as in Unix) for all of them alike. A file system
  implements only node operations: lookup, read, readdir, write, create,
  and so on. tarfs serves the initrd as the root; msdosfs serves
  FAT12/16/32; ext2fs serves ext2, ext3 and ext4 read-write (with
  symbolic and hard links), with ext4's default features: extents,
  64-bit block numbers, checksums on all metadata. With a journal,
  each request's changes are one transaction, and a journal left by
  a crash is replayed at mount.
- **PCI** (`servers/pci`) owns the PCI configuration space. It gives
  each function to one driver, which may write only the command
  register and the function specific registers, and it makes the device
  resources for the function's registers and routes its interrupt by
  MSI.
- **Block devices** come from the `ahci` driver: one badged handle per
  disk and per partition (GPT or MBR), registered as `blk/...`. Only
  root may read or write them.
- **Users** are in `/etc/passwd`, `/etc/group` and `/etc/shadow`, with
  passwords hashed with PBKDF2-SHA256. The authentication server
  (`servers/authd`) is the only reader of `/etc/shadow`: given the right
  password it changes the caller's credentials, so `login` and `su`
  work without set-user-id programs, which Inix does not have. For
  `sudo` it starts the command itself, as `/etc/sudoers` allows, with
  the caller's descriptors and process group, and hands back the
  process to wait for: a rule may allow only some commands, which a
  caller given root's credentials could not be held to.
- **Input** goes through the seat (`servers/seat`). The `i8042` driver
  (the PS/2 keyboard and mouse) sends it events: keys by where they
  are (USB HID codes), buttons, motion and the wheel
  (`include/inix/input.h`). The seat passes them to the *session* whose
  virtual terminal is on the screen, the console's (1 to 4) or the
  display's (5): each session draws the whole screen while it has it,
  and is told when it gets it and loses it, with the keys held down
  passed on so that modifiers stay right. Ctrl-Alt-F1 to F12 switch,
  whoever has the screen. The seat never waits for a session: it
  queues the events and sends a notification, and the session fetches
  them. Only init makes drivers and sessions; a monitor session, which
  sees every event, is for testing.
- **The console** (`servers/console`) has four terminals on the
  framebuffer, each with an ANSI terminal emulator, a line discipline
  and a login of its own; Alt-F1 to Alt-F4 switch between them. The
  first is also the serial line. ^Z stops the foreground job, and the
  shell's `jobs`, `fg` and `bg` manage them; a background job that
  reads the terminal is stopped until it is brought to the foreground.
  A keymap (`libkbd`, keymap(5)) turns the keyboard's events into what
  a terminal sends, in UTF-8: US built in, others (UK, German, with
  AltGr and dead keys) chosen with `keymap` (`/etc/rc` sets it at
  boot), one keymap for the console and the display. The screen shows the
  characters of Latin-1. Its handle in the name service is root's
  alone, and input comes only from the seat, so no program can type
  into another's terminal.
- **The display** (`servers/display`, `include/inix/display.h`) puts
  windows on the screen, as the seat's terminal 5 (Ctrl-Alt-F5). A
  client draws into memory objects it shares with the display (which
  maps them read-only) and sends commands in batches, one call a frame:
  a surface (a window, or a popup such as a menu) is given a buffer and
  the part that changed, and a commit shows it all at once. Once shown, a
  buffer is the display's until it is given back, so a client draws in
  another meanwhile; a client may ask to hear when its frame was shown,
  to draw at the screen's pace (60 a second at most, and not at all
  while the console has the screen). The display composites what
  changed into a copy of the screen in memory and copies that to the
  framebuffer; it draws windows' frames itself (title bar, maximize and
  close buttons, border) unless a client draws its own, and moves,
  resizes, maximizes and raises them with the mouse (Alt-drag, Alt-Tab
  too). Popups (menus) and subsurfaces (parts of a window, committed
  with it) hang from windows, and a client may give the pointer its own
  picture or one of the display's shapes. Its events (configure, focus,
  pointer, keys with the text they typed) are read from the connection
  as from a file, so `epoll` waits for them. A client sees only its
  own windows and the input given to them; one that breaks the
  protocol, or reads too slowly, is cut off, and when one dies its
  windows go. On the clipboard, what is copied stays with the program
  that copied it, offered in MIME types, and a program that pastes
  gives the display a pipe's write end, which the owner is handed to
  write it into, so no one waits on anyone and a paste can be any size.
- **Programs with windows** use `libgui` (`include/inix/gui.h`): a
  window has handlers (draw, resized, key, pointer, close), and the
  loop calls the draw handler at the screen's pace with the part to
  draw as the clip, the rest kept from the last frame; it runs timers
  and watches the program's own descriptors too, and copies and pastes
  text without blocking (even to itself). `libdraw`
  (`include/inix/draw.h`) draws: rectangles, gradients, pixmaps, text,
  and anti-aliased paths of lines and curves, filled or stroked, by
  exact pixel coverage. Text is in TrueType fonts (DejaVu Sans and Sans
  Mono, regular and bold, in `/share/fonts`), drawn unhinted by the same
  coverage, kerned, or in the console's font at any whole size.
  `libui` (`include/inix/ui.h`) has a few widgets on them (buttons,
  text entries, menus) and the system's colors and fonts.
- **The desktop**: the display frames windows with rounded title bars
  and casts soft shadows, over a shaded background. `greeter` is the
  login screen, which init runs as `nobody` (authd makes it the user
  who signs in, and a handle from init, badged for that alone, lets it
  restart and power off); it starts the session, `panel`, a bar along the top
  (the display's panel role, like layer-shell's: maximized windows
  leave it room) with a menu of programs, the date and time, and Log
  out, which ends the session's process group. The programs are
  `term`, `files` (folders and files, with their sizes and dates; a
  file opens in `more`), `calendar` (the date and time and a month),
  `calc`, `clock`, `sketch` and `timezone` (which writes
  `/etc/localtime`). They draw
  with `libui`'s widgets: buttons, entries (selecting with Shift or the
  mouse; Ctrl-C, Ctrl-X, Ctrl-V), check boxes, lists with scrollbars
  and menus, Tab moving the keyboard among them.
- **Terminals in windows**: `term` runs a shell (or any command) on a
  pseudo-terminal of the `pty` server, which has the same line
  discipline as the console (`libtty`); it shows what is written as
  xterm does (256 colors and RGB, the other screen, scrolling regions,
  scrolling back), in DejaVu Sans Mono, and tells the shell when the
  window changes size. The mouse selects, Ctrl-Shift-C copies, and
  Ctrl-Shift-V, Shift-Insert or the middle button paste. When the window closes, or `term` dies, the pty
  hangs up (SIGHUP). A program waits for a child as for a file, with
  `proc_fd` and `epoll`.
- **Network interfaces** come from the `e1000` driver (Intel 82574L, the
  default card of QEMU's q35 machine, by MSI, and the older 8254x,
  polled), registered as `net/en0`, ... The driver leaves received
  frames in its ring until the Internet server fetches them, many at a
  time with one call.
- **The Internet server** (`servers/inet`) is TCP/IP: Ethernet, ARP,
  IPv4 and IPv6, ICMP and ICMPv6, UDP, TCP and a DHCP client, all in one
  process. IPv6 configures itself: a link-local address, then addresses,
  the default router and name servers from router advertisements
  (SLAAC, RDNSS), with neighbour discovery sharing ARP's cache. Above IP
  every address is 128 bits, IPv4 ones mapped, so TCP and UDP are the
  same code for both, and an `AF_INET6` socket takes IPv4 too unless
  `IPV6_V6ONLY` is set. TCP has round-trip timing, slow start,
  congestion avoidance, fast retransmit, Nagle, zero window probes,
  path MTU (from ICMP), and keeps segments that arrive early. A socket
  is an open file of the server, so `read`, `write` and `close` work on
  it; libc adds the BSD socket calls and a resolver (`getaddrinfo`:
  `/etc/hosts`, then DNS, A and AAAA). The commands are `ifconfig`,
  `route`, `ping`, `host`, `nc`, `fetch` (HTTP) and `netstat`, each for
  either version.
- **Local sockets** (`AF_UNIX`) are the `local` server's: streams,
  datagrams and sequenced packets, made by `socketpair` or bound to a
  name and connected to, with the peer's credentials (`SO_PEERCRED`).
  The server keeps the names itself, not in a file system: a name is
  taken while its socket is open and goes when it closes.
- **Waiting for several files** is `epoll`. Only a file's server knows
  whether it is ready, so libc asks it (`FILE_POLL`), and the server
  keeps a one-shot watch that sends a notification to the epoll
  instance's endpoint when the file becomes ready; each descriptor has
  its own bit. Watches stay armed between waits, so a wait costs IPC
  only for files that fired or were just reported. Level- and
  edge-triggered and one-shot all work. Pipes, the console and sockets
  can be watched; disk files are always ready. `poll` and `select` are
  made of it in libc.
- **The C library** is musl (`contrib/musl`, unchanged). Its system
  calls go to `lib/libc/syscall`, which does each with Inix's calls and
  servers: Linux's numbers and structures on one side, IPC on the other.
  The few files of musl's that Inix does differently (process creation,
  threads, start-up, cancellation) are replaced from `lib/libc/musl`.
  There is no `fork`: `posix_spawn` makes processes.

## Porting

Machine dependent code lives in `sys/arch/<machine>/`, behind the
interfaces in `sys/sys/machdep.h`, `sys/vm/pmap.h` and the
`<machine/...>` headers. A new machine needs:

- `sys/arch/<machine>/include/`: the trap frame and its accessors
  (`frame.h`), CPU primitives (`cpufunc.h`), page table definitions
  (`pmap.h`, `vmparam.h`), and the user system call and IPC stubs
  (`syscall.h`, `ipc.h`);
- `sys/arch/<machine>/<machine>/`: early start-up, traps and system call
  entry, context switching, interrupt controllers, the timer, page
  tables (pmap), and bringing up the other CPUs;
- `sys/arch/<machine>/stand/efiboot/`: the loader's entry point,
  relocation, and the jump into the kernel;
- `lib/csu/<machine>/`: crt0 and the link script for programs;
- `lib/libc/arch/<machine>/`: how musl's system calls reach
  `__syscall_dispatch`, and musl's own `arch/<machine>` (with the
  replacements in `lib/libc/musl/*/<machine>/`);
- `share/mk/inix.<machine>.mk`: compiler flags and how to run QEMU;
- a Kconfig choice for the new architecture.

Everything else, the kernel's machine independent half and all of the
userland, is portable C.

## Limits

This is a hobby system and it has gaps:

- no set-user-id programs (authd does what they are mostly for);
- no IP fragment reassembly, no TCP window scaling (64 KiB in flight
  per connection);
  IPv6 without duplicate address detection, multicast listener reports
  (MLD), privacy addresses or DHCPv6, and with one default router;
- no USB;
- the console's font has only Latin-1, and the shell takes every
  character to be one column wide;
- AHCI only for disks and the Intel e1000 family for Ethernet (no NVMe,
  no virtio);
- libc makes paths canonical before the VFS sees them, so `..` after a
  symbolic link to a directory goes back where the path came from, as
  in a shell, not to the target's parent;
- a local socket's name is no file: `ls` does not show it, its
  directory's permissions do not guard it, and no descriptors or
  credentials pass over one (`SCM_RIGHTS`, `SCM_CREDENTIALS`);
- no IOMMU, so a driver that uses DMA can still reach all of memory
  through its device.

The kernel is not preemptible, so a long kernel operation (such as
loading a large program) delays other CPUs waiting for the lock.
