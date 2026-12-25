# init, the name service and the servers

This is a tour of the processes that make up a running system: what
each owns, who starts it, and what it is given.  File systems,
networking and terminals have documents of their own.

## init

init (`sbin/init`) is the first process.  The kernel starts it from the
initrd, with driver rights and device resources for the whole machine.
It has two threads:

- **the main thread** is the name service (`sbin/init/ns.c`, below);
- **the boot thread** (`sbin/init/init.c`) starts the system.

Servers come straight from the initrd (`sbin/init/initrd.c`), since
nothing can read files until the VFS and tarfs are up.  Each is started
with `spawn_server`, which waits until the server announces its
endpoint, or dies.  Each gets exactly the handles it needs:

| Order | Server | Handles from init | Registered as |
|---|---|---|---|
| 1 | console | `irq`, `serial`, `framebuffer` (device resources); driver rights | `console` |
| 2 | seat | | `seat` |
| 3 | i8042 | `seat` (a driver handle), `irq`, `irq12`, `data`, `command` | |
| 4 | vfs | | (the system namespace) |
| 5 | tarfs | `initrd` (the initrd's memory, read-only), mounted at `/` | |
| | | init mounts its own name service at `/srv`, and from here on gives every process the system namespace | `init` |
| 6 | devfs | mounted at `/dev` | |
| 7 | procfs | mounted at `/proc` | |
| 8 | pipe | | `pipe` |
| 9 | local | | `local` |
| 10 | pty | | `pty` |
| 11 | pci | `config`, `memory`, `io`, `msi` | |
| 12 | ahci, nvme | `pci`; driver rights | `blk/sd0`, `blk/nvme0n1p1`, `blk/boot`, ... |
| 13 | e1000 | `pci`; driver rights | `nic/en0`, ... |
| 14 | switch | | `switch`, `net/en0`, ... |
| 15 | inet | | `inet` |
| 16 | authd | | `auth` |
| 17 | timed | the right to set the clock (`SPAWN_CLOCK`) | `time` |

Servers run at priority 12 and drivers at 8; programs run at 16.
A server or driver that is configured out isn't in the initrd, and init
skips it.

After the servers, init runs `/etc/rc` with the shell and waits for it.
The default one:

1. sets the keymap;
2. mounts the boot disk's EFI system partition at `/boot` and its data
   partition at `/data`;
3. binds `/data/etc`, `/data/home`, `/data/root`, `/data/tmp` and
   `/data/var` over the read-only initrd's directories;
4. starts syslogd, the system's log, and cron, which runs jobs at
   times, in the background.

Without a data partition, `/etc` stays the initrd's: read-only, but
root can still log in.

Last, init keeps `login -t N` running on each of the console's
terminals, each in a process group of its own.  When one exits it is
started again (a failed start is retried after five seconds).

**Shutdown.**  `shutdown`, `reboot` and `poweroff` call `reboot(2)`.
libc looks up `/srv/init` and sends `INIT_REBOOT`, which takes root.
init then unmounts every file system in reverse order, so each writes
its data back and is left clean.  The unmounts are forced: open files
don't stop them.  Last, init asks the kernel to restart, halt or power
off (through ACPI).

## The name service

The name service maps names to handles: `console`, `auth`, `pipe`,
`blk/sd0p1`, `nic/en0`.  Servers register the badged handles that
clients should use; a lookup gets a copy.

- **Only root may register** a name.  Clients trust what they look up
  (the disks, the authentication server), so a user must not be able
  to put a name there first.
- **A lookup may wait** for a name that isn't registered yet
  (`ns_lookup(name, true)`).  This keeps the boot order simple, since
  a client may start before the server it needs.

**The names are files in `/srv`.**  init's name service is also a small
read-only file system, mounted at `/srv`.  `blk/sd0p1` is
`/srv/blk/sd0p1`, the parts of a name before a slash are directories,
and `ls /srv/blk` lists the disks.

**Lookups go through the caller's namespace.**  libc's `ns_lookup`,
`ns_register` and `ns_list` send `NS_*` requests to the VFS.  The VFS
resolves `/srv/<name>` in the caller's namespace and passes the request
on to whatever is mounted there, usually init.  So a namespace made
with only `/srv/pipe` can find pipes and nothing else, and a user can
mount a name server of their own at `/srv` for their own programs.
See [namespaces.md](namespaces.md).

## How processes start

Programs are started with `spawn` (`<inix/spawn.h>`), or with
`posix_spawn` on top of it; there is no `fork` or `exec`.  The parent
builds a *startup block* (`lib/libc/syscall/startup.h`), which the
kernel copies to the top of the child's stack.  The block holds:

- the arguments and environment;
- the descriptors 0-2: each a served file's handle, with its flags and
  offset;
- named handles;
- the working directory.

Every process gets the named handle **`ns`**, its namespace: its
handle to the VFS, through which it reaches files and names.
`spawn_opts.ns` gives a child another one.  Servers started with
`spawn_server` also get **`boot`**, to announce themselves on.  Drivers
get their device resources by name, as in the table above.  A program
asks for one with `startup_handle("name")`.

## The servers

| Server | Source | Owns | More |
|---|---|---|---|
| vfs | `servers/vfs` | the mount tables, one per namespace; path resolution; symbolic links | [filesystems.md](filesystems.md), [namespaces.md](namespaces.md) |
| tarfs | `servers/tarfs` | the initrd, as the read-only root | [filesystems.md](filesystems.md) |
| ext2fs | `servers/ext2fs` | ext2, ext3 and ext4, read-write | [filesystems.md](filesystems.md) |
| msdosfs | `servers/msdosfs` | FAT12, FAT16 and FAT32 | [filesystems.md](filesystems.md) |
| console | `servers/console` | the four terminals on the framebuffer, and the serial line | [terminals.md](terminals.md) |
| seat | `servers/seat` | the input devices, and which session has them | [terminals.md](terminals.md) |
| pty | `servers/pty` | pseudo-terminals | [terminals.md](terminals.md) |
| pipe | `servers/pipe` | pipes | below |
| local | `servers/local` | local sockets (`AF_UNIX`) | [networking.md](networking.md) |
| inet | `servers/inet` | TCP/IP | [networking.md](networking.md) |
| switch | `servers/switch` | a virtual Ethernet switch on each controller, for jails' networks | [networking.md](networking.md) |
| pci | `servers/pci` | the PCI configuration space | below |
| authd | `servers/authd` | `/etc/shadow`; logging in, passwords, sudo | below |
| timed | `servers/timed` | the time of day: setting it, and keeping it by NTP | below |
| syslogd | `sbin/syslogd` | the system's log | below |
| cron | `sbin/cron` | jobs at times, and users' crontabs | below |

File system servers other than tarfs aren't started by init: `mount`
starts them (`/sbin/ext2fs`, `/sbin/msdosfs`), and they exit when they
are unmounted.

### pipe

`PIPE_CREATE` returns the read end, and `PIPE_WRITER`, sent on the
read end, returns the write end.  This works around the one handle per
message limit, and only whoever holds the pipe can get its write end.
The ends are badged `2n + 2` (read) and `2n + 3` (write), with slot
n's generation in the upper half.

- **Reads** with nothing to read wait, unless no writer is left (end of
  file).
- **Writes** wait until the whole write fits.  With no reader left they
  fail with `EPIPE`.
- **`O_NONBLOCK`** fails with `EAGAIN` instead of waiting, or for a
  write of more than `PIPE_BUF` bytes, puts in what fits.
- **A caller that gave up** (interrupted by a signal, or killed) takes
  nothing and puts nothing in.

### pci

The pci server owns the configuration space (ports `0xcf8`-`0xcff`) and
hands out each PCI function to one driver (`PCI_FIND`).  A driver may
then:

- read its function's configuration;
- write the command register and the function-specific registers only;
- get device resources for its BARs (`PCI_BAR`);
- get an MSI vector bound to its endpoint (`PCI_MSI`);
- get a device resource naming the function (`PCI_DEVICE`), with which
  it gets DMA memory for it (libpci's `pci_dma_alloc`).

So a PCI driver needs nothing but a handle to pci: no device rights of
its own beyond DMA.  A function stays its driver's until released.
Drivers aren't restarted.

pci is also at `/srv/pci`, so that root can run a driver (or a test)
by hand.  Through it only root may take a function, and only one whose
DMA an IOMMU confines: any other could be made to write anywhere in
memory, which root may not do.

### Drivers

| Driver | Source | What it does |
|---|---|---|
| ahci | `drivers/ahci` | SATA disks on AHCI controllers.  Each disk and each partition (GPT, or MBR primary partitions) is a block device (libblk): a badge, registered as `blk/sd0`, `blk/sd0p1`, ..., and the boot disk as `blk/boot` too.  One request at a time, through each controller's 64 KiB DMA buffer, which the IPC copies to and from directly (with one controller).  Completion by MSI, or polled.  Only root may open a block device. |
| nvme | `drivers/nvme` | NVM Express namespaces, as `blk/nvme0n1`, `blk/nvme0n1p1`, ... (libblk, as ahci).  An admin and one I/O queue pair; one command at a time, through the controller's 64 KiB DMA buffer and a fixed list of its pages.  Completion by MSI or MSI-X (the pci server programs MSI-X's first vector), or polled. |
| e1000 | `drivers/e1000` | Intel 82574L (QEMU's `e1000e`, by MSI) and 8254x (QEMU's `e1000`, polled at each tick), registered as `nic/en0`, ... (for the switch, which registers `net/en0`).  Received frames stay in the receive ring until inet fetches them (`NET_RECV`), many per call. |
| i8042 | `drivers/i8042` | The PS/2 keyboard and mouse.  Scan codes become USB HID key codes, and the mouse's packets (with the IntelliMouse wheel) become motion and button events.  Both go to the seat, a batch per interrupt. |

### authd and users

Users are in `/etc/passwd` and groups in `/etc/group`, both readable by
anyone.  Password hashes are in `/etc/shadow`, mode 600: PBKDF2 with
HMAC-SHA256, 20000 iterations, and a random salt (`<inix/passwd.h>`;
`tools/mkpasswd.py` makes the same hashes on the build host).

**authd** (`servers/authd`) is the only process that reads
`/etc/shadow`.  Inix has no set-user-id programs, so authd does what
they are for:

- **`AUTH_BECOME`** (login, su).  Given the right password, authd
  changes the *caller's* credentials (`ipc_setcred`) and gives it a
  fresh namespace, layered on the system's.  login and su then start a
  session in it (`auth_session`): the terminal at `/dev/tty`, and
  `$HOME/tmp` over `/tmp`.  Root may leave the password out, but one that is given is
  always checked, since login runs as root.
- **`AUTH_PASSWD`** (passwd).  authd checks the old password, unless the
  caller is root, and rewrites `/etc/shadow`.  The new file is synced
  before it is renamed over the old one, so a crash leaves one or the
  other whole.
- **`AUTH_SUDO_*`** (sudo).  A rule in `/etc/sudoers` may allow only
  some commands, which a program given root's credentials couldn't be
  held to.  So authd starts the command itself, after checking the
  rules and the caller's password.  It runs the command:
  - with the target's credentials;
  - with the caller's descriptors 0-2, working directory and process
    group;
  - with a fresh environment;
  - in authd's namespace (the system's).

  It hands back the process for the caller to wait for.
  `servers/authd/sudoers.c` says which parts of the sudoers format are
  understood.

**A wrong password** bars that (caller, user) pair for a second, and the
refusal comes at the end of it.  Meanwhile authd keeps answering
everyone else, since the refusal is deferred rather than slept on.

The defaults: `root` and `user`, each with its name as its password.
`user` is in `wheel`, which `/etc/sudoers` lets run anything.
`adduser` makes more accounts.

### timed

**timed** (`servers/timed`) is the time server, at `/srv/time`.  The
kernel keeps the time of day but changes it only as timed says, and
timed alone may: init starts it with that right (`SPAWN_CLOCK`).
Everyone else asks it (`TIME_*`): the C library's `clock_settime` and
`adjtime`, and so `date`, and `ntpdate`.  Changes are the machine's
root's to ask for.  timed also keeps the clock by NTP, as a simple
client, asking the servers of `/etc/timed.conf` in turn.  An offset of
more than 128 ms is stepped, a smaller one slewed.  While a server
answers, the kernel writes the time to the hardware clock every half
hour.  The asking has threads of its own, so that a slow server keeps
no one waiting to set the clock.

### syslogd and cron

**syslogd** (`sbin/syslogd`) keeps the log.  musl's `syslog` sends each
message as a datagram to the local socket `/dev/log`, a name the local
server keeps (there is no file).  syslogd writes it to the files
`/etc/syslog.conf` names for its facility and level, in `/var/log`.

**cron** (`sbin/cron`) runs the jobs of `/etc/crontab` and of users'
crontabs in `/var/cron/tabs`.  Like authd, it does for users what a
set-user-id program would: `crontab` asks it, at `/srv/cron`
(`CRON_*`), to change a crontab, and it lets each user change their
own and the machine's root anyone's.  A job runs as its user, in the
system's namespace (as sudo's commands do), and its output goes to the
log.  /etc/rc starts syslogd and cron, after `/var` is there.
