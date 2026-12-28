# Chapter 20. The Security Model

## 20.1. Synopsis

Earlier chapters describe each mechanism where it lives.  This chapter
puts them together: what stops one process from reaching another's
things, who is trusted with what, how servers defend themselves
against their clients, and where the known gaps are.

After reading this chapter, you will know:

- the four mechanisms protection rests on: handles, badges, kernel
  credentials, and process domains;
- which server makes which decision;
- why Inix has no set-user-id programs, and what replaces them;
- how namespaces and jails confine processes;
- how far drivers are trusted, with and without an IOMMU;
- how servers survive clients that misbehave;
- what is not protected.

## 20.2. The mechanisms

**Handles are the only way to reach anything.**  A process can send to
an endpoint, map a memory object, use a device or wait for a process
only through a handle in its own table.  It gets handles in one of
three ways: from its parent at spawn, in a message, or by creating the
object.  Nothing is reachable by a global name the kernel resolves;
the names in `/srv` are a server's table, reached through a handle.

**Badges cannot be forged.**  A badge is set when a handle is made and
never changes.  Only the owner of an endpoint holds an unbadged handle,
and only an unbadged handle can mint new badges.  So when a server
receives a message with badge 42, it came through a handle the server
itself made with badge 42 and gave out, or that someone it gave it to
passed on.

**Credentials are the kernel's word.**  Each process has a user id,
group and supplementary groups.  A server learns its caller's from the
kernel (`ipc_cred`), and nobody can claim to be someone else.  The
kernel itself checks credentials only to change them, to signal
processes, and to restart the machine (Chapter 11, Section 11.11).
Everything else is the servers' to decide.

**A process domain confines root.**  The credentials also say which
process domain a process is in, set by the kernel alone (Chapter 11,
Section 11.12).  A process sees and signals only its own domain's
processes and those of domains nested in it.  Only root in domain 0,
the *machine's root* (`cred_is_root`), has root's powers beyond its own
files: wherever this chapter says "only root", it means the machine's
root.

The combination is a capability system for reaching objects, with
identity-based checks, by the servers, for what may be done with them.
seL4 has the first without the second; Unix has the second without the
first.

## 20.3. Who decides what

The checks live in the one place that knows the objects:

| Server | Checks |
|---|---|
| libfs (every file system) | file modes, owners, the sticky bit, for every request, against the credentials the VFS passes |
| VFS | only root changes the system namespace's mount table; anyone may change a namespace of their own |
| name service | only root registers names |
| console | only root opens terminals or writes on the service handle; input comes only from the seat |
| seat | only init makes driver and session handles; only root sets the keymap |
| ahci, nvme, usb | only root reads or writes block devices |
| inet | only root of its own process domain reconfigures interfaces and routes (the machine's root, for the system's) |
| switch, e1000, iwm | only root makes ports, or uses the system's ports and the controllers; a jail's port is its holder's, and sends from its own address only |
| iwm (`wlan/`) | anyone may scan and ask the status; joining, keys and the rest are root's |
| timed | only root sets or slews the clock |
| cron | a user changes their own crontab; root anyone's |
| init | only root sends `INIT_REBOOT` |
| procfs | each process's files are its user's: `status` anyone's to read, `ns` the user's, `ctl` the user's to write; a write to `ctl` checks the process still has that user, in case the pid was reused |
| authd | passwords, as below; no sudo for a caller in a process domain |

**Trust between servers is a badge, too.**  A file system believes the
credentials in front of a path because the request came on
`BADGE_SERVICE`, the handle only the VFS holds.  init believes the
credentials in front of a `/srv` request only on `BADGE_MOUNT`, the
VFS's handle.

## 20.4. No set-user-id programs

Inix has no set-user-id bit.  Running a program can never raise
privilege, so a program never runs with rights its caller lacks unless
a server chose to give them.  The things set-user-id is mostly for go
through servers instead:

- **Becoming a user** (login, su).  The process asks authd, which
  checks the password and changes the *caller's* credentials
  (`ipc_setcred`, root only).  It also gives the caller a fresh
  namespace, so nothing the old owner arranged follows the new one.
- **sudo.**  A rule may allow only some commands, and a process given
  root's credentials could not be held to that.  So authd checks the
  rule and the password and starts the command itself, in its own (the
  system's) namespace, with the caller's terminal and directory.  It
  hands back only the process to wait for.
- **crontab** asks cron, which checks the caller.

authd is the only reader of `/etc/shadow`.  A wrong guess bars that
(caller, user) pair for a second.  Hashes are PBKDF2-SHA256 with 20000
iterations and a random salt.

The benefit goes beyond fewer privileged programs: the absence of
set-user-id is what makes it safe to let users rearrange their own
namespaces, as the next section explains.

## 20.5. Namespaces

A namespace (Chapter 14) is a handle, so the same rules apply.

- Changing a namespace other than the system's needs no privilege: it
  is its holder's own view.  This is safe only because no program gains
  privilege by being run.
- Becoming someone always starts a fresh namespace, and sudo's commands
  run in authd's.  So a privileged program never runs in a namespace
  that someone less privileged built.
- Each login session's `/tmp` is the user's own `$HOME/tmp`, mode 0700,
  so the usual `/tmp` races and snooping between users are gone.  The
  directory is used only if it is the user's and nobody else may write
  in it.
- Since anyone may mount a server of their own in their namespace, the
  VFS limits how much of itself such a mount can tie up: at most 8
  requests waiting on a user's mount, 8 lookups waiting for a name, and
  64 namespaces per user.

A namespace made with `ns_new` holds only the paths given, and so only
the services given, which makes a cheap sandbox.  A process can reach
only the servers it holds handles to: its namespace, and any handles it
was given at start.

## 20.6. Jails

A namespace limits what a process can name; a process domain, what it
can do to other processes, and what its root may do.  Together
(`ns -j -n ...`, or `jail`) they make a jail (Chapter 8):

- it sees and signals only its own processes;
- its root is root to the files it can name (libfs knows no domains),
  which is why `ns -j` insists on `-n`, but not to the machine: it
  cannot restart it, change a caller's credentials, register names,
  mount in the system's namespace, configure the system's network or
  keymap, reach disks or terminals' service handles, or change others'
  passwords;
- it may not use sudo, since authd starts the command in the system's
  domain and namespace;
- becoming another user (`su`) keeps its domain and namespace;
- with jail(8), it may have a network of its own (Chapter 16, Section
  16.5): its own address on the switch and its own inet, configured by
  its own root, reaching only what that address can;
- it may have limits on its memory, processes and threads (jail(8)
  `-m`, `-p`, `-t`), which hold everything in it, its root and jails
  within it too.

Login sessions also start with the resource limits `/etc/limits` gives
their user or group (limits(5)): by default no core files (until
`ulimit -c` asks for them), and 1024 threads per user.  A core file
(coredumpd(8)) is its user's, mode 0600, or root's if the process
changed its credentials since it began.

## 20.7. Drivers

- **Device registers.**  A driver reaches hardware only through device
  resources: ranges of physical memory (never RAM), I/O ports, or
  interrupt lines.  init gives each driver its own registers, and pci
  gives each PCI driver its function's BARs.  User code runs at IOPL 0
  with a per-process I/O permission bitmap, so a driver cannot touch
  other ports or turn interrupts off.
- **Driver rights** (`SPAWN_DRIVER`) add the right to DMA memory
  without an IOMMU and to the boot information, and can only be passed
  on by a process that has them.
- **DMA is confined by the IOMMU** (VT-d or AMD-Vi), where there is
  one: a device's DMA reaches only the memory its driver was given for
  it, and anything else is blocked and reported.  Devices no driver has
  are blocked altogether.  Without an IOMMU (or with `CONFIG_IOMMU=n`)
  a device can write anywhere in memory, and the DMA drivers (ahci,
  nvme, usb, e1000, iwm) are trusted with the whole machine; the kernel
  says which at boot.
- **Firmware.**  The Wi-Fi card runs Intel's firmware, loaded from the
  `net/iwm-firmware` port.  With an IOMMU, the card reaches only its
  rings and buffers whatever the firmware does.

## 20.8. Servers protect themselves

A server must not be held up, or have its objects reached, by a client
that misbehaves:

- **Stale handles.**  Badges carry a generation, so a handle to a
  closed file, pipe or socket never reaches the next one in its slot.
- **Clients that never answer.**  Servers never wait on a client: the
  seat queues events and notifies, and network drivers and the switch
  do the same for frames.
- **Clients that die** do not close their files, but the kernel closes
  their handles.  Servers count handles, not what clients say (watched
  badges): an object goes with its last handle, however it went, and no
  client can close one for the others.  State kept for a caller (a
  lock, a request put aside) is watched with `ipc_watch`.
- **Clients that take everything.**  pipe, local, inet and pty share
  their tables out: a user may have a quarter of the pipes, sockets or
  terminals (`ENFILE` past it), and only the machine's root all of
  them.  They count by `cred.charged`, which the kernel sets: the user,
  or for a process in a jail, whoever made the jail (a jail the
  machine's root made counts as itself).  So making jails, and being
  root and other users in them, gets no one a second share.
- **Interrupted calls.**  A call interrupted by a signal is never done
  twice, and a deferred request whose caller has gone takes nothing
  and puts nothing in.
- **Hung file systems.**  The VFS's thread pool means one file system
  that hangs does not stop requests to the others.

## 20.9. Known gaps

- **DMA without an IOMMU**, as above.  With one, interrupts are not
  remapped, so a device could still send an interrupt it should not.
- **Randomness.**  Without RDRAND or RNDR, `getrandom` is not fit for
  cryptography (the kernel says so once).  The password salts and TLS
  come from it.
- **Local sockets' names are not files**, so a directory's permissions
  do not guard them (Chapter 16, Section 16.6).
- **Resource limits are partial.**  A process has POSIX's rlimits (CPU
  time, memory, stack, its user's threads, descriptors), a jail its own
  limits, and a user a share of the servers' tables.  But nothing
  limits a user's memory across processes outside a jail, and the file
  systems' and the VFS's own tables (open files, namespaces aside) are
  first come, first served.  Users in a jail with its own inet share
  one quarter of its sockets between them, as they are all charged to
  the jail's maker.
- **Memory exhaustion.**  Only the file systems' data cache is taken
  back when memory runs out (the block caches and other servers' memory
  are not), and past that a page that cannot be had raises `SIGBUS` in
  whoever touched it, which may be a server.
- **The big kernel lock** means a process can slow others by making
  long system calls, such as spawning large programs over and over.
- **No trusted path.**  A program can draw a fake login prompt on its
  own terminal; nothing like Ctrl-Alt-Del reaches login alone.

## 20.10. Testing it

`/tests/sectest` runs as `user` in `make test`.  Among other things it
checks that:

- a thread cannot start at a kernel address;
- the console's and seat's service handles do nothing for a user;
- init will not halt for a user;
- a closed file or pipe is never the next one opened;
- a pipe's write end goes only to whoever holds its read end, and only
  once;
- authd keeps answering others while a wrong password waits.

`nstest` checks the namespace rules, `domtest` the process domains'
(that root in a domain sees only its own, signals nobody else, and is
refused what the machine's root may do), and `limtest` the limits.
