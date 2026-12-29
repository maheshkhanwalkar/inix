# Chapter 13. init and the System Servers

## 13.1. Synopsis

This chapter tours the processes that make up a running system: what
each owns, who starts it, and with what handles.  File systems,
networking, drivers and terminals have chapters of their own; this one
covers init, the name service, how processes start, and the servers
that fit nowhere else: pipes, authentication, time, the log and cron.

After reading this chapter, you will know:

- what init does, in what order it starts the system, and why;
- how the name service works, and why its names are files;
- what a new process is given at start, and how;
- how the pipe server, authd, timed, syslogd and cron work;
- what happens when a server dies, and which are started again;
- how the system shuts down.

## 13.2. init

init (`sbin/init`) is the first process.  The kernel starts it from the
initrd, with driver rights and device resources covering the whole
machine.  It has three threads:

- **the main thread** is the name service (`sbin/init/ns.c`,
  Section 13.3);
- **the boot thread** (`sbin/init/init.c`) starts the system;
- **the supervisor** watches the servers and drivers, and starts some
  of them again when they die (Section 13.6).

The first servers come straight from the initrd (`sbin/init/initrd.c`),
since nothing can read files until the VFS is running and a disk is
found; the initrd holds only those, and the tools for a shell if the
root cannot be mounted.  Once the root file system is the disk's,
init starts the rest from it, and starts any server again from it, so
that a program upgraded on the disk is what runs.  Each is started
with `spawn_server`, which waits until the server announces its
endpoint, or dies, and says so on the console every ten seconds while
it waits.  Each gets exactly the handles it needs:

| Order | Server | Handles from init | Registered as |
|---|---|---|---|
| 1 | console | `irq`, `serial`, `framebuffer` (device resources); driver rights | `console` |
| 2 | seat | | `seat` |
| 3 | i8042 | `seat` (a driver handle), `irq`, `irq12`, `data`, `command` | |
| 4 | vfs | | (the system namespace) |
| 5 | tarfs | `initrd` (the initrd's memory, read-only), mounted at `/` | |
| | | init mounts its name service at `/srv`, and from here on gives every process the system namespace | `init` |
| 6 | devfs | mounted at `/dev` | |
| 7 | pci | `config`, `memory`, `io`, `msi`, `devices` | |
| 8 | ahci, nvme | `pci`; driver rights | `blk/sd0`, `blk/nvme0n1p1`, `blk/boot`, ... |
| 9 | usb | `pci`, `seat`; driver rights | `blk/usb0`, ... |
| 10 | fsck.ext2 `-p`, then ext2fs `-r` | `blk/bootp2`, mounted at `/` in place of tarfs, which exits | |
| | | from here on, programs come from the root | |
| 11 | procfs | mounted at `/proc` | |
| 12 | pipe, local, pty | | `pipe`, `local`, `pty` |
| 13 | e1000, iwm | `pci`; driver rights | `nic/en0`, `nic/wl0`, `wlan/wl0` |
| | virtio-gpu | `pci`; driver rights; mounted at `/dev/dri` | |
| | i915 | `pci`; driver rights; mounted at `/dev/dri` (if virtio-gpu found no card) | |
| | evdev | `seat` (a monitor session); mounted at `/dev/input` | |
| 14 | switch | | `switch`, `net/en0`, ... |
| 15 | inet | | `inet` |
| 16 | authd | | `auth` |
| 17 | timed | the right to set the clock (`SPAWN_CLOCK`) | `time` |

Servers run at priority 12 and drivers at 8; programs run at 16.  A
server or driver that is configured out is not in the image, and init
skips it.

The order follows the dependencies.  The console comes first so that
everything after can print; the VFS before anything that reads a
file; the disk drivers announce only once their disks are registered,
so that the root's is there to check and mount; everything after the
root comes from it; the switch after the network drivers, whose
controllers it attaches to; inet after the switch.

The root is the boot disk's second partition (`blk/bootp2`; the
loader says which disk it came from), or the device `root=` names in
`\inix\loader.conf` on the EFI system partition (`LABEL=...` too),
which the loader passes on.  init checks it as `fsck -p`
would, and mounts it read-only; `/etc/rc` makes it writable.  If
there is no such partition, or it cannot be mounted, init stays on
the initrd and keeps a root shell running on the console, with
`mount`, `fsck.ext2`, `ls` and `cat`, to look into why.

After the servers, init runs `/etc/rc` with the shell and waits for it
(Chapter 5), then starts svcd, which starts the daemons
`/etc/svc.conf` lists and keeps them running (Section 5.3), and which
init starts again if it dies.  Last, it keeps `login -t N` running on each of the
console's terminals, each in a process group of its own, starting it
again when it exits (after five seconds, if it failed to start).

## 13.3. The name service

The name service maps names to handles: `console`, `auth`, `pipe`,
`blk/sd0p1`, `nic/en0`.  Servers register the badged handles that
clients should use, and a lookup gets a copy.

- **Only root registers names.**  Clients trust what they look up,
  the disks, the authentication server, so a user must not be able to
  register a name first.
- **A lookup may wait** for a name not registered yet
  (`ns_lookup(name, true)`).  This keeps the boot order simple: a
  client may start before the server it needs.
- **A name whose server has died goes** when it is next looked up or
  listed.  The name service asks with `ipc_notify(handle, 0)`, which
  fails with `EPIPE` for a dead endpoint.  So a lookup never gets a
  dead handle: it waits for, or fails without, the server started in
  its place.

**The names are files in `/srv`.**  init's name service is also a
small read-only file system, mounted at `/srv`.  `blk/sd0p1` is
`/srv/blk/sd0p1`, the parts of a name before a slash are directories,
and `ls /srv/blk` lists the disks.

**Lookups go through the caller's namespace.**  The C library's
`ns_lookup`, `ns_register` and `ns_list` send `NS_*` requests to the
VFS, which resolves `/srv/<name>` in the caller's namespace and passes
the request to whatever is mounted there, usually init.  So a namespace
holding only `/srv/pipe` can find pipes and nothing else, and a user
can mount a name server of their own at `/srv` for their own programs.
Chapter 14 describes the design.

## 13.4. How processes start

Programs are started with `spawn` (`<inix/spawn.h>`), or with
`posix_spawn` on top of it (`fork` copies a process; Chapter 11).  The
parent builds a *startup block* (`lib/libc/syscall/startup.h`), which
the kernel copies to the top of the child's stack.  It holds:

- the arguments and environment;
- descriptors 0 to 2, each a served file's handle, with its flags and
  offset;
- named handles;
- the working directory;
- the signals to ignore and the signal mask.

Every process gets the named handle **`ns`**, its namespace: its
handle to the VFS, through which it reaches files and names.
`spawn_opts.ns` gives a child another one.  Servers started with
`spawn_server` also get **`boot`**, to announce themselves on, and
drivers get their device resources by name, as in the table above.  A
program asks for one with `startup_handle("name")`.

## 13.5. The servers

| Server | Source | Owns | Chapter |
|---|---|---|---|
| vfs | `servers/vfs` | the mount tables, one per namespace; path resolution; symbolic links | 14, 15 |
| tarfs | `servers/tarfs` | the initrd, as the read-only root until the disk's | 15 |
| ext2fs | `servers/ext2fs` | ext2, ext3 and ext4 | 15 |
| msdosfs | `servers/msdosfs` | FAT12, FAT16 and FAT32 | 15 |
| devfs, procfs | `servers/devfs`, `servers/procfs` | `/dev` and `/proc` | 15 |
| console | `servers/console` | the terminals on the framebuffer and the serial line | 18 |
| seat | `servers/seat` | the input devices, and which session has them | 18 |
| evdev | `servers/evdev` | the input devices as Linux has them (`/dev/input`) | 18 |
| pty | `servers/pty` | pseudo-terminals | 18 |
| pipe | `servers/pipe` | pipes | this chapter |
| local | `servers/local` | local sockets (`AF_UNIX`) | 16 |
| inet | `servers/inet` | TCP/IP | 16 |
| switch | `servers/switch` | a virtual Ethernet switch on each controller | 16 |
| pci | `servers/pci` | the PCI configuration space | 17 |
| authd | `servers/authd` | `/etc/shadow`: logging in, passwords, sudo | this chapter |
| timed | `servers/timed` | the time of day, and NTP | this chapter |
| syslogd | `sbin/syslogd` | the system log | this chapter |
| cron | `sbin/cron` | scheduled jobs, and users' crontabs | this chapter |

Disk file system servers are not started by init: `mount` starts them
(`/sbin/ext2fs`, `/sbin/msdosfs`), and they exit when unmounted.

### 13.5.1. pipe

`PIPE_CREATE` returns the read end, and `PIPE_WRITER`, sent on the read
end, returns the write end.  This works around the limit of one handle
per message, and ensures only whoever holds the pipe can get its write
end.  The ends are badged `2n + 2` (read) and `2n + 3` (write), with
slot n's generation in the upper half.

- **Reads** with nothing to read wait, unless no writer is left (end of
  file).
- **Writes** wait until the whole write fits.  With no reader left they
  fail with `EPIPE`.
- **`O_NONBLOCK`** fails with `EAGAIN` instead of waiting, or for a
  write of more than `PIPE_BUF` bytes, puts in what fits.
- **A caller that gave up** (interrupted by a signal, or killed) takes
  nothing and puts nothing in.

### 13.5.2. authd

Inix has no set-user-id programs, so the one process allowed to read
`/etc/shadow`, authd (`servers/authd`), does on its clients' behalf
what set-user-id programs are for:

- **`AUTH_BECOME`** (login, su).  Given the right password, authd
  changes the *caller's* credentials (`ipc_setcred`) and gives it a
  fresh namespace, layered on the system's.  login and su then set up a
  session in it (`auth_session`): the terminal at `/dev/tty`, and
  `$HOME/tmp` over `/tmp`.  Root may omit the password, but one that
  is given is always checked, since login runs as root.
- **`AUTH_PASSWD`** (passwd).  authd checks the old password, unless
  the caller is root, and rewrites `/etc/shadow`.  The new file is
  synced before it is renamed over the old one, so a crash leaves one
  or the other whole.
- **`AUTH_SUDO_*`** (sudo).  A rule in `/etc/sudoers` may allow only
  some commands, which a program given root's credentials could not be
  held to.  So authd starts the command itself, after checking the
  rules and the caller's password, with the target's credentials, the
  caller's descriptors 0 to 2, working directory and process group, a
  fresh environment, and authd's own namespace (the system's).  It
  hands back the process for the caller to wait for.

A wrong password bars that (caller, user) pair for a second, and the
refusal comes at the end of it.  Meanwhile authd keeps answering
everyone else, since the refusal is deferred rather than slept on.

Password hashes are PBKDF2 with HMAC-SHA256, 20000 iterations and a
random salt (`<inix/passwd.h>`); `tools/mkpasswd.py` makes the same
hashes on the build host.

### 13.5.3. timed

timed (`servers/timed`) is the time server, at `/srv/time`.  The kernel
keeps the time of day but changes it only as timed says, and only
timed may say: init starts it with that right (`SPAWN_CLOCK`).
Everyone else asks timed (`TIME_*`): the C library's `clock_settime`
and `adjtime`, and so `date` and `ntpdate`.  Changes are the machine's
root's to ask for.

timed also keeps the clock by NTP, as a simple client, asking the
servers of `/etc/timed.conf` in turn.  An offset of more than 128 ms is
stepped, a smaller one slewed.  While a server answers, the kernel
writes the time to the hardware clock every half hour.  The asking has
threads of its own, so that a slow NTP server keeps no one waiting to
set the clock.

### 13.5.4. syslogd and cron

**syslogd** (`sbin/syslogd`) keeps the log.  Messages come to it two
ways, and it writes both to the files `/etc/syslog.conf` names for
their facility and level:

- **Programs** log with syslog(3), which sends each message as a
  datagram to the local socket `/dev/log`, a name the local server
  keeps (there is no file).
- **The system's servers and drivers**, and init, cannot: the socket
  needs the VFS, the local server and syslogd, which start later or
  may be the ones logging, and a datagram that cannot be sent is lost.
  They have a log handle from init, and syslog(3) writes to the
  kernel's message buffer instead (Section 11.17), which never waits
  and needs no server.  Their standard output and error go there too,
  a line a record.  Drivers log as the facility `kern`, authd as
  `auth` and the other servers and init as `daemon`.  (File systems
  that mount(8) starts, ext2fs and msdosfs, have no log handle: they
  report on the standard error mount gave them.)  A thread of
  syslogd's reads the buffer, from boot on, as the kernel tells it
  there are new records, and writes each with the time it was written
  and the process id the kernel saw:

        Dec 27 09:14:02 inix nvme[9]: nvme0n1: QEMU NVMe Ctrl, 1024 MiB
        Dec 27 09:14:05 inix kernel: iommu: devices' DMA is confined

  The consoles have shown these already, by level, so syslogd does not
  write them to `/dev/console` again.  It keeps how far it read in
  `/var/run/syslogd.klog`, so started again it goes on from there; if
  the buffer filled before it read, it logs how many lines were lost.

**cron** (`sbin/cron`) runs the jobs of `/etc/crontab` and of users'
crontabs in `/var/cron/tabs`.  Like authd, it does for users what a
set-user-id program would elsewhere: `crontab` asks it, at `/srv/cron`
(`CRON_*`), to change a crontab, and cron lets each user change their
own and the machine's root anyone's.  A job runs as its user, in the
system's namespace, and its output goes to the log.

## 13.6. When a server dies

A server's death costs its clients what it held: every call to it, and
to the objects it served, fails with `EPIPE` (Chapter 12).  In a
microkernel the rest of the system goes on, and the server can be
started again.  init watches every server and driver it starts
(`proc_watch`), logs it when one dies, and starts again those that
clients find by name:

| Server | Registered as | Also |
|---|---|---|
| pipe, local, pty | `pipe`, `local`, `pty` | |
| switch | `switch`, `net/...` | inet is started again after it: its interfaces were the old switch's ports |
| inet | `inet` | its interfaces are configured by DHCP again |
| authd, timed | `auth`, `time` | |

The new server starts empty.  What the old one held is gone: open
pipes, sockets and terminals fail with `EPIPE`, local socket names are
unbound, and addresses set with `ifconfig` are lost.  Jails' networks
are lost with the switch.

**Clients find the new server themselves.**  The C library keeps a
handle to each service it calls again and again (pipe, local, inet,
pty, auth, time).  When a call fails with `EPIPE`, `ns_service_lost`
(`<inix/server.h>`) forgets the handle, waits up to five seconds for
the name to come back, and the call is made again, once, where that
is safe: making a pipe, a socket or a pseudo-terminal, asking inet or
timed, checking a password.  `sudo` is begun again only if the first of
its requests failed: after that, the command may have run.  Programs
that keep a server's object, not just its name, must make it again:
syslogd makes its socket again if the local server dies, and timed
ignores `SIGPIPE`, so that a query cut short by inet's death only
fails.

**A server that keeps dying is left dead:** one that dies more than
five times in a minute, or cannot be started, is not started again.

**What happens goes to the system log**, with facility `daemon`: a
death, and the restart, as a warning, and a server left dead, or one
that is not restarted, as an error, which the console shows too.
init logs to the kernel's message buffer (Section 13.5.4), so nothing
is lost while syslogd is not there: it starts later, from svcd,
and is away for a moment when the local server dies, the very death to
log.

The others are only reported.  The VFS and the file systems are
mounted, not looked up: every namespace would need the new server in
place of the old.  The console, the seat and the drivers hold hardware
and hand out handles that other servers keep.  These need more than a
name to be found again.

## 13.7. Shutdown

`shutdown`, `reboot` and `poweroff` call reboot(2).  The C library
looks up `/srv/init` and sends `INIT_REBOOT`, which needs the machine's
root.  init then unmounts every file system in reverse order, so that
each writes its data back and is left clean.  The unmounts are forced:
open files do not stop them.  Last, init asks the kernel to restart,
halt or power off (through ACPI on amd64, PSCI on arm64).
