# Chapter 8. Namespaces and Jails

## 8.1. Synopsis

Every Inix process sees the files, and the system's services, through
a namespace of its own.  This chapter shows how to use namespaces to
change what a program sees, to run it in a sandbox, and, with a
process domain added, to run it in a jail with its own root, its own
network and limits on what it may use.

After reading this chapter, you will know:

- what a namespace is, and how login sessions and `sudo` use them;
- how to bind directories and make union directories;
- how to run a program that sees only some paths;
- what a jail adds to a sandbox, and how to make one with `jail`;
- how to give a jail its own network address, and limit its memory,
  processes and threads.

Before reading this chapter, you should know how to mount file
systems (Chapter 6).  Chapter 14 describes how namespaces work inside,
and Chapter 20 the security model they are part of.

## 8.2. Namespaces

A *namespace* is a mount table.  Each process has one, which its
children inherit, and a process may change its own without affecting
anyone else.  The namespace is how a process reaches everything: files
through the mounts in it, and services through `/srv`, which is a
directory in it like any other.  What a process cannot name, it cannot
reach.

There are three kinds of namespace in a running system:

- **The system's namespace**, made at boot, which init, the servers
  and `/etc/rc` use.  Only root may change it.
- **A login session's namespace**, made when you log in (or `su`).  It
  is layered on the system's: it sees everything the system's has,
  including what is mounted there later, and its own mounts are added
  on top and seen only in the session.  You may change it without
  being root.
- **Namespaces you make**, with `ns`, for a command and its children.

Commands run with `sudo` run in the system's namespace.  So:

    $ mount -b /data/src /mnt          # this session only
    $ sudo mount -b /data/src /mnt     # every session, and the servers

### 8.2.1. Bind mounts and unions

`mount -b dir path` shows `dir` again at `path`:

    $ mount -b /data/src/share/doc /mnt
    $ ls /mnt

`mount -a dir path` and `mount -p dir path` make `path` a *union* of
what it shows and `dir`: names are looked up in each directory in
turn, and listing the union lists them all, each name once.  `-a` puts
`dir` after (behind) what is there, and `-p` before it.  New files are
made in the first directory.

    $ mount -p $HOME/bin /bin          # your commands first, then the system's
    $ mount -a /data/src/tools /bin    # tools after everything else

The system itself uses a union: `/etc/rc` adds `/local/bin`, the
ports' commands, behind `/bin`.  A union holds up to 8 directories,
and `umount path` removes all of it.

### 8.2.2. A namespace of one's own

`ns command` runs a command in a new namespace layered on yours, so
that what it mounts does not affect you:

    $ ns sh
    $ mount -b /tmp/test-etc /etc      # this shell and its children only
    $ exit

### 8.2.3. Sandboxes

`ns -n path ... command` runs a command in a namespace that holds
*only* the paths given, each where it was.  A path may name a file as
well as a directory, so a sandbox can keep single services:

    $ ns -n /bin -n /tmp -n /srv/pipe sh
    $ ls /
    bin  srv  tmp
    $ ls /srv
    pipe

This shell can run the commands in `/bin`, use `/tmp` and make pipes.
It cannot reach the network (no `/srv/inet`), the disks (no
`/srv/blk`), other users' files, or anything else.  The directories
above the paths kept, `/` and `/srv` here, are made up for listing,
and are read-only.

Common paths to keep:

| Path | For |
|---|---|
| `/bin` | commands |
| `/srv/pipe` | the shell's pipelines |
| `/dev` or `/srv/console` | a terminal |
| `/srv/inet` | the network |
| `/tmp`, a project directory | somewhere to write |

> **Note:** a sandbox limits what a program can *name*.  The program
> still runs with your user id, can see and signal your other
> processes by pid, and, if you are root, is still root to the files
> it can name.  A jail adds those limits.

## 8.3. Jails

A *jail* is a sandbox with a *process domain* of its own.  A process
domain limits what the kernel's process calls reach, as a FreeBSD
jail does:

- the jail sees and signals only its own processes;
- root in the jail is root to the files it can name, but not to the
  machine: it cannot restart it, change other processes' credentials,
  register services, mount in the system's namespace, configure the
  system's network, reach disks or terminals, use `sudo`, or change
  others' passwords;
- `su` inside the jail stays inside it.

`ns -j` makes one from a sandbox, and requires `-n`, so that root in a
jail is never given all of its maker's files:

    $ ns -j -n /bin -n /srv/pipe -n /dev sh

`jail` does the same with more options:

    $ jail -n /bin -n /srv/pipe -n /dev sh

### 8.3.1. A jail with its own network

With `-i` or `-a`, `jail` also gives the jail a network of its own: a
port on the system's virtual switch, with an address of its own, and
its own copy of the network server, mounted at the jail's `/srv/inet`.
Its interface is `vn0`.

    # jail -i -n /bin -n /sbin -n /srv/pipe -n /dev sh
    # jail -a 10.0.2.50/24 -g 10.0.2.2 -d 10.0.2.3 -n /bin -n /www /bin/httpd

`-i` gets the address by DHCP; `-a` gives it, with `-g` for the
gateway and `-d` for the name server.  Root in the jail may configure
`vn0` with `ifconfig` and `route`, since nothing done there touches the
system's network.  Frames between the jail and the system, or two
jails, never leave the machine.

A port's address goes by its slot on the switch, so a jail made after
another has gone gets that address again, and DHCP gives it the same
IP address rather than a new lease.

Making ports is root's, so a jail with a network needs `sudo` (or
root); a jail without one is anyone's to make.

When the jail's command ends, its network server is stopped, but only
once its connections have sent what they were left to send, for up to
30 seconds: a program that writes its last data and exits has only
handed it to the server.

#### Testing over a bad network

`-L` makes the jail's link a bad one: frames lost, duplicated or
reordered at random, and delayed, each way, as Linux's netem does.
It is for testing how programs, and TCP itself, cope with a real
network without leaving the machine:

    # jail -a 10.0.2.60 -L loss=2%,reorder=1%,delay=50ms,seed=7 -n /bin sh

The percentages are of frames, each way; `delay` is each way too, so
the round trip is twice it.  `seed` fixes where the randomness starts,
so that a failure can be repeated.  The integration tests run TCP this
way (`/tests/tcptest`; Chapter 21).

> **Note:** a jail's port goes out through an Ethernet controller.
> The Wi-Fi interface, `wl0`, is one client with one address, and a
> jail's port cannot reach the network through it.

### 8.3.2. Limits

`-m`, `-p` and `-t` limit what all of the jail's processes may have
together, those of jails inside it included:

    $ jail -m 64m -p 20 -t 100 -n /bin -n /srv/pipe -n /dev sh

| Option | Limit |
|---|---|
| `-m mem` | memory mapped, in bytes or with `k`, `m` or `g` |
| `-p procs` | processes |
| `-t threads` | threads |

Past a limit, what asks for more fails, with `ENOMEM` or `EAGAIN`,
whoever asks, root in the jail too.  `jail`'s own process inside the
jail counts, and so does a jail's network server: allow a few MiB for
it.

### 8.3.3. What a jail does not limit

- **Files.**  libfs knows nothing of domains, so root in a jail is
  root to the files the jail can name.  Give a jail only paths whose
  contents it may change, or bind them read-only from a file system
  mounted with `-r`.
- **CPU time.**  There is no limit on a jail's CPU, other than each
  process's own `RLIMIT_CPU`.
- **Servers' tables.**  The pipe, local, inet and pty servers give each
  user a quarter of their tables.  Users in a jail are charged to the
  jail's maker, so together they share one quarter.

## 8.4. Examples

A shell for an untrusted script, with nothing but commands, pipes and
a scratch directory:

    $ mkdir /tmp/scratch
    $ jail -m 256m -p 50 -n /bin -n /srv/pipe -n /tmp/scratch \
        sh /tmp/scratch/script.sh

A build that may use the network, as the current user:

    $ ns -n /bin -n /local -n /srv/pipe -n /srv/inet -n /etc/ssl \
        -n $HOME/src sh

A service with its own address, which can reach nothing on the machine
but its own files:

    # jail -a 10.0.2.80/24 -g 10.0.2.2 -n /bin -n /www /bin/httpd
