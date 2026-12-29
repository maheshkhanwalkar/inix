# Chapter 5. Configuration and Services

## 5.1. Synopsis

This chapter covers the everyday administration of a running system:
where configuration lives, how the system starts its services, and
how to manage users, privileges, logs, scheduled jobs, the clock,
keyboards, displays and resource limits.

After reading this chapter, you will know:

- which files in `/etc` configure what;
- what happens between the kernel starting init and the login prompt,
  and how the daemons are started and kept running (and how to add
  one of your own);
- how to add and change users and groups, and grant `sudo`;
- how the system log works, and where to find it;
- how to schedule jobs with `cron`;
- how the clock is kept, and how to set the time zone;
- how to change the keymap, the displays' modes and the backlight, and
  resource limits;
- how to get a core file of a program that crashes, for a debugger;
- how to upgrade the system to a new release in place.

Before reading this chapter, you should know how to log in and use the
shell (Chapter 4).  Most commands here need root, so run them as root
or with `sudo`.

## 5.2. Configuration files

Configuration lives in `/etc`, on the root file system.  Edit the
files with `vi`; changes survive reboots.

| File | What it configures | Manual |
|---|---|---|
| `/etc/rc` | what runs at boot, after the system servers | Section 5.3 |
| `/etc/fstab` | the file systems checked and mounted at boot | fstab(5), Section 6.6 |
| `/etc/svc.conf` | the daemons started at boot and kept running | svc.conf(5), Section 5.3.1 |
| `/boot/inix/loader.conf` | the root file system's device, if not the boot disk's second partition; the kernel to boot | loader.conf(5) |
| `/etc/passwd`, `/etc/group` | users and groups | passwd(5), group(5) |
| `/etc/shadow` | password hashes (root only, mode 600) | passwd(5) |
| `/etc/sudoers` | who may run what with `sudo` | sudoers(5) |
| `/etc/limits` | resource limits for login sessions | limits(5) |
| `/etc/syslog.conf` | where the system log goes | syslog.conf(5) |
| `/etc/crontab` | the system's scheduled jobs | crontab(5) |
| `/etc/timed.conf` | the NTP servers the clock is kept by | timed.conf(5) |
| `/etc/localtime` | the time zone | localtime(5) |
| `/etc/display.conf` | the displays' modes, if not their own (optional) | display(8), Section 5.10 |
| `/etc/motd` | the message shown at login | |
| `/etc/port.conf` | where `port sync` gets the ports tree | port(1), Section 9.7 |
| `/etc/resolv.conf`, `/etc/hosts` | name resolution (optional) | Chapter 7 |
| `/etc/wpa_supplicant.conf` | Wi-Fi networks (with the port) | Chapter 7 |

## 5.3. The boot sequence and /etc/rc

The kernel starts one process, init, from the initrd the loader
brought along: a small archive with only what is needed to reach the
root file system.  init starts the servers in a fixed order, waiting
for each to say it is ready before starting the next (Chapter 13 has
the list and the reasons for the order):

1. from the initrd: the console, the keyboard, the VFS, `/dev`, the
   PCI server and the disk drivers;
2. it checks the root file system, the boot disk's second partition
   (`fsck.ext2 -p`: Section 6.8), and mounts it read-only at `/` in
   place of the initrd.  `/boot/inix/loader.conf` may name another
   device for it, as `root=LABEL=myroot` (loader.conf(5));
3. from the root: the other servers and drivers (pipes, sockets,
   terminals, the network, the clock, ...).

Then it runs `/etc/rc` with the shell, waits for it to finish, starts
`svcd`, which starts the daemons (below), and starts `login` on each
terminal.

The default `/etc/rc`:

1. sets the keymap (`keymap us`), and the displays' modes that
   `/etc/display.conf` keeps (`display -r`), if it is there;
2. checks the file systems `/etc/fstab` lists (`fsck -p`: Section
   6.8), but the root, which init checked;
3. makes the root writable (`mount -u /`), unless errors are noted on
   it: it then stays read-only, and the console says how to repair it;
4. mounts the rest of `/etc/fstab` (`mount -a`): by default the boot
   disk's EFI system partition at `/boot`, and `/local/bin`, the ports'
   commands, behind `/bin`.  One with errors noted on it is mounted
   read-only.

`/etc/rc` runs as root, in the system's namespace, before anyone logs
in.  It is for what must be done once, before the daemons start.

### 5.3.1. Services: svcd and /etc/svc.conf

The daemons are `svcd`'s, which starts those `/etc/svc.conf` lists,
in order, and keeps them running: when one exits, it is logged and
started again (after a second, and longer if it keeps failing, up to a
minute).  By default:

    # name          options     command
    syslogd         -           /sbin/syslogd
    cron            -           /sbin/cron
    coredumpd       -           /sbin/coredumpd
    wpa_supplicant  needs=/srv/wlan/wl0:/etc/wpa_supplicant.conf:/local/bin/wpa_supplicant  wpa_supplicant -s -i wl0 -c /etc/wpa_supplicant.conf

`needs=` holds one back until those paths are there: wpa_supplicant
waits for a Wi-Fi card, its configuration and the port.  `user=` runs
one as that user instead of root.  The command is the shell's and must
stay in the foreground; what it prints goes to the system log.  To add
one, add a line and reload:

    # echo 'httpd  user=www  /local/bin/httpd -f /etc/httpd.conf' >> /etc/svc.conf
    # svc reload
    httpd: started

`svc` shows how they are, and root starts, stops and restarts them:

    $ svc
    syslogd          running   pid 35        2h
    cron             running   pid 51        5m, 1 restart; it was killed by signal 9 (Killed)
    coredumpd        running   pid 41        2h
    wpa_supplicant   waiting   for /srv/wlan/wl0, in 3s
    # svc restart cron
    cron: restarted

A service stopped with `svc stop` stays stopped until `svc start` or
the next boot.  Stopping sends its process group `SIGTERM`, and
`SIGKILL` if it is still there 10 s later; `shutdown` stops them all
that way first.  init starts svcd again if it dies (svcd(8),
svc.conf(5), svc(8)).

## 5.4. Users and groups

Users are in `/etc/passwd`, groups in `/etc/group`, and password
hashes in `/etc/shadow`.  The formats are the traditional ones.
Hashes are PBKDF2 with HMAC-SHA256, 20000 iterations and a random
salt.

| Command | What it does |
|---|---|
| `adduser [-c "full name"] name` | a new user, with the next free id from 1000, a group of their own, a home directory in `/home`, and a password asked for last |
| `usermod` | change a user: their full name (`-c`), home (`-d`, `-m` to move it), shell (`-s`), groups (`-G`, `-aG` to add), name (`-l`); lock (`-L`) or unlock (`-U`) |
| `userdel [-r] name` | remove a user, and with `-r` their home directory |
| `groupadd [-g gid] name`, `groupdel name` | add or remove a group |
| `passwd [user]` | change a password: your own, or as root anyone's |
| `groups`, `id` | the groups you are in |

For example, a new user who may use `sudo`:

    # adduser -c "Ann Smith" ann
    Password:
    Retype password:
    # usermod -aG wheel ann

A new account is locked until it has a password.

> **Note:** Inix has no set-user-id programs.  `login`, `su`,
> `passwd` and `sudo` ask a server, authd, which is the only process
> that reads `/etc/shadow`.  Chapter 13 describes how.

## 5.5. su and sudo

`su [user]` starts a shell as another user (root by default), after
asking for that user's password.  The new shell has a fresh
namespace, so nothing the previous user arranged follows it.

`sudo command` runs one command as root, or with `-u user` as another
user, after asking for your own password.  `/etc/sudoers` says who may
run what:

    # who       host=(as whom) [NOPASSWD:] commands
    root        ALL=(ALL) ALL
    %wheel      ALL=(ALL) ALL
    bob         ALL=(root) /sbin/shutdown, /sbin/mount, /sbin/umount
    backup      ALL=(root) NOPASSWD: /bin/cat /root/*

`who` is a user, `%group` or `ALL`, and the host is always `ALL`.
Commands are `ALL` or absolute paths, each with an optional pattern
for its arguments (`""` for none).  The last rule that matches counts.
Changes apply at once: authd reads the file at each `sudo`.  sudoers(5)
lists what of the usual format is understood.

A command run with `sudo` is started by authd, not by `sudo` itself,
so that a rule allowing only some commands can be enforced.  It runs
in the system's namespace, with your terminal, working directory and
process group, and a fresh environment.  This has one visible
consequence: something mounted only in your session is not seen by a
command run with `sudo`, and something mounted with `sudo mount` is
seen by everyone (Chapter 8).

A wrong password bars that user from that caller for one second, so
guessing is slow.

## 5.6. The system log

`syslogd` keeps the system log.  Programs log with syslog(3), which
sends each message as a datagram to the local socket `/dev/log`, and
syslogd writes it to the files `/etc/syslog.conf` names for its
facility and level:

    *.notice;kern.info;auth,authpriv,cron.none   /var/log/messages
    auth,authpriv.info                           /var/log/authlog
    cron.info                                    /var/log/cron
    *.err                                        /dev/console

So most messages go to `/var/log/messages`, logins and `sudo` to
`/var/log/authlog`, `cron`'s jobs to `/var/log/cron`, and errors to the
console too.  The files are readable by root only.

    $ logger "something happened"
    # tail /var/log/messages

The kernel, the system's servers and drivers, and init log to the
kernel's message buffer instead, which syslogd copies to the same
files: the kernel's lines and the drivers' as facility `kern`, the
servers' as `daemon`.  The consoles show the buffer's lines as they
come, those at level `info` or more urgent while the system starts
and stops (all but `debug`), and only errors while it runs, from when
init starts login: `dmesg -n` changes that (in `/etc/rc` too, which
init then leaves be).  `dmesg` prints the buffer, every line, as far
back as it goes.

## 5.7. Scheduled jobs: cron

`cron` runs the jobs of `/etc/crontab` and of users' crontabs, in the
format of crontab(5):

    # minute hour day month weekday  command
    */5      *    *   *     *        date >> /tmp/ticks
    0        3    *   *     0        /root/bin/backup

Users edit their own crontab with `crontab -e`, list it with `crontab
-l`, and remove it with `crontab -r`.  Root may edit anyone's with
`-u user`.  Crontabs are kept in `/var/cron/tabs`, which only cron
writes: `crontab` asks cron to change them, as it asks authd for
passwords.

A job runs as its user, in the system's namespace, and its output
goes to the log (`/var/log/cron`).

## 5.8. The clock and time zones

### 5.8.1. How the clock is kept

The kernel keeps the time of day, but changes it only when the time
server, `timed`, tells it to.  `timed` keeps the clock by NTP, asking
the servers in `/etc/timed.conf` in turn:

    server pool.ntp.org

An offset of more than 128 ms is stepped; a smaller one is slewed, the
clock running 500 ppm fast or slow until it is made up, so time never
goes backwards.  While a server answers, the kernel writes the time to
the hardware clock every half hour, as the BSDs do, so the next boot
starts close to right.

`ntpdate` shows how the clock is kept, or sets it now:

    $ ntpdate                   # the time, whether synchronized, timed's last answer
    $ ntpdate -q pool.ntp.org   # ask a server, change nothing
    # ntpdate                   # set the clock from timed.conf's servers now

`date` shows the time, and as root sets it (`date 202701011200`), in
which case timed steps the clock and the hardware clock with it.

### 5.8.2. Time zones

The clock keeps UTC.  The time zone, in `/etc/localtime`, only says
how times are shown.  `tzset` sets it, by a zone's name or a POSIX TZ
rule, and running programs follow at once:

    $ tzset -l Europe               # the zones of /share/zoneinfo, with their rules
    # tzset Europe/Berlin
    # tzset 'CET-1CEST,M3.5.0,M10.5.0/3'
    $ TZ=Asia/Tokyo date            # another zone, for one command

## 5.9. Keymaps

The keymap says what the keyboard's keys type.  It is kept by the
seat server for every terminal at once, and set with `keymap`:

    $ keymap -l          # the keymaps there are: us, uk, de
    # keymap de          # German, with AltGr and dead keys

`/etc/rc` sets the keymap at boot; change its `keymap us` line to keep
another.  Keymaps are text files in `/share/keymaps`, in the format of
keymap(5).

## 5.10. Displays

The console shows itself on each display connected to the graphics
card: the built-in panel, or else the first, in the mode it prefers,
and the others in a mode of the same size if they have one.  A
display plugged in later is shown on too.  `display` lists the
outputs, the displays on them and their modes; root chooses another:

    $ display                       # * the one shown, + preferred, u chosen
    # display -m 1280x720           # the first display's (the panel's)
    # display -m 1920x1080@60 HDMI-A-1
    # display -s -m 1280x720        # and keep it, for the next boot
    # display -s -d                 # the display's own again, and keep that

A built-in panel's smaller modes are scaled up to the whole panel
(with black bars if the shape differs).  Modes kept are in
`/etc/display.conf`, one line for each output, which `/etc/rc` chooses
at boot (`display -r`).  The panel's backlight is set with
`backlight`:

    $ backlight                     # how bright, in percent
    # backlight 40
    # backlight +10                 # or -10

## 5.11. Resource limits

Each process has POSIX resource limits, inherited by its children.
`ulimit` in the shell shows and changes them (raising a hard limit
needs root):

    $ ulimit -a
    $ ulimit -c unlimited  # core files when programs crash
    $ ulimit -c 0          # none
    $ ulimit -v 1048576    # at most 1 GiB of memory

The kernel enforces the limits on CPU time, memory (`-v`), the main
thread's stack and the number of threads per user; the C library
enforces the limit on open files.  A login session starts with the
limits `/etc/limits` gives its user or group:

    # who      limit     soft       hard
    *          core      0          unlimited
    *          nproc     1024       1024

Limits on a group of processes together, rather than on each, are a
jail's (Chapter 8).

## 5.12. Core dumps

A program that dies of a signal that dumps core (a segmentation
fault, `abort()`, ...) leaves a core file if its core limit allows
it: by default no limit is given, so ask for one in the shell first.
`coredumpd` writes it to `/var/crash`, named after the program and
its process id:

    $ ulimit -c unlimited
    $ ./prog
    Segmentation fault (core dumped)
    $ ls /var/crash
    prog.42.core

The file is an ELF core in Linux's layout, so LLDB and gdb read it
with the program it came from (`lldb ./prog -c /var/crash/prog.42.core`,
here or on another machine).  It is the program's user's, mode 0600;
a program that changed its user or group since it started gets a core
that is root's.  A core is at most the core limit long, and memory
the program never touched takes no room in it.  Each one is logged
(Section 5.6).  Old cores stay until removed.

How it works: the kernel freezes the dying process instead of ending
it and tells `coredumpd`, which reads its memory and registers, writes
the file, and then lets it die (coredumpd(8)).

## 5.13. Upgrading the system

A release of Inix is a directory of sets, which `make dist` makes on
the host (in `build/dist`): `base.tgz` (the commands, libraries,
manuals and tests, and `/etc`), `boot.tgz` (the loader, kernel and
initrd), `sysroot.tgz` (the C library and headers that compiling on
Inix uses), `VERSION` and `SHA256`.  `sysupgrade` installs one over the
running system, from a directory or an http(s) URL, and a reboot
finishes it:

    # sysupgrade -n https://example.org/inix/0.2.0     (what would change)
    # sysupgrade https://example.org/inix/0.2.0
    ===> upgrading from 0.1.0 to 0.2.0
    ===> 214 files of the system changed
    ...
    sysupgrade: /etc/motd was changed here and in the release: merge /etc/motd.new into it by hand
    ===> the system is 0.2.0: reboot to run it
    # reboot

Each changed file is renamed over the old one, so programs running
keep theirs until they exit.  `/etc` is merged against the last
release's copy of it (in `/var/db/sysupgrade`): files you have not
changed are replaced, files you changed are kept, and where the release
changed one you changed too, its version is left beside yours as
`file.new`.  The old kernel and initrd stay in `/boot/inix` as
`inix.old` and `initrd.tar.old`; if the new kernel does not boot, put
`kernel=inix.old` and `initrd=initrd.tar.old` in
`/boot/inix/loader.conf` (from another system, or the firmware's
shell) and boot the old one.  `uname -r` shows the release running.

Where the compiler is installed (Section 9.5), the sysroot in
`/local/sysroot` is replaced with the release's, so that programs
built on Inix see the new C library.  The rest of `/local`, `/src`,
the homes and `/var` are left alone.  The ports are
upgraded with `port` (Section 9.7): `port sync`, then `port upgrade`.
See sysupgrade(8).

## 5.14. Shutting down

`shutdown -p` (or `poweroff`) powers the machine off, `shutdown -r`
(or `reboot`) restarts it, and `shutdown -h` halts it.  Each asks
init, which unmounts every file system in reverse order, forcibly if
files are still open, so that each is written back and left clean.
Only root may shut the system down.

File systems commit their changes every five seconds, so a crash or a
power cut loses at most the last few seconds' changes.  ext4's journal
keeps the file system consistent across one; FAT and ext2 without a
journal are checked at the next boot (Section 6.8).
