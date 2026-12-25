# Using Inix

A short guide to the system from its shell.  [building.md](building.md)
covers getting it running.

## Logging in

The system comes up at a login prompt on each of the console's four
terminals (Alt-F1 to Alt-F4 in QEMU's window) and on the serial line
(your terminal, with `make run`).  There are two accounts:

| User | Password | |
|---|---|---|
| `root` | `root` | the administrator |
| `user` | `user` | in the group `wheel`, so `sudo` lets them run anything |

- `passwd` changes a password.
- `adduser name` makes an account: the next free user id from 1000 up,
  a group of its own, `/home/name`, and a password asked for at the end.
- `su` switches user, and `sudo` runs a command as root, as
  `/etc/sudoers` allows (`man 5 sudoers`).
- `poweroff`, `reboot` and `shutdown -r|-h|-p` end the system cleanly.
  They need root.

## The shell

`sh` speaks POSIX's shell language, less aliases:

| Feature | Syntax |
|---|---|
| words and quotes | `'single'`, `"double with $VAR"` |
| parameters | `$VAR`, `${VAR:-default}`, `${f%.c}`, `$1`, `"$@"`, `$?`, `$!` |
| substitution | `$(cmd)`, `` `cmd` ``, `$((n + 1))` |
| wildcards | `*`, `?`, `[a-m]` |
| redirection | `< in`, `> out`, `>> log`, `2> err`, `2>&1`, `3>&-`, `<<EOF` |
| pipelines | `a \| b \| c` |
| sequences and conditionals | `a ; b`, `a && b`, `a \|\| b`, `! a` |
| background | `cmd &` |
| compound commands | `if`, `while`, `until`, `for`, `case`, `( )`, `{ }` |
| functions | `name() { ...; }`, with `local` and `return` |
| comments | `# ...` |

Among the builtins are `cd`, `read`, `echo`, `printf`, `test` (`[`),
`set`, `export`, `trap`, `wait`, `getopts`, `eval` and `.`; `help`
lists them and `man sh` says what each does.  `sh file` runs a script
(so does a file with a `#!` line, or with none, run by name), `sh -c
'cmds'` runs a string, and `sh -l` is a login shell, which shows
`/etc/motd` and runs `/etc/profile` and `~/.profile` first.

Inix has no `fork`, so a subshell (`( list )`, `$(cmd)`, a builtin or
loop in a pipeline or in the background) is a new `sh` started with the
variables and functions of this one.  In a script, the last command of
a pipeline runs in the shell itself: `ls | while read f; do n=$((n +
1)); done` counts into `n`.

**Editing.**  Lines are edited as in other shells: ^A, ^E, ^W, ^U, ^K,
^Y and the cursor keys.

**History.**  Up and Down go through the history, among the lines that
start with what is typed, and ^R searches it.  The history is kept in
`~/.sh_history`.

**Completion.**  Tab completes commands, `$VARIABLES`, and a command's
options and arguments from its manual page:

- `ls -<Tab>` lists the options, with what each does;
- `sudo -u <Tab>` lists the users;
- `kill <Tab>` lists the processes;
- words with no page to go on complete as file names.

**Suggestions.**  As you type, the shell suggests in grey how the line
may go on, from the history or a sole completion.  Right takes the
suggestion, and ^Right takes a word of it.

**Jobs.**  Each pipeline is a job, a process group of its own.

- ^C interrupts the job in the foreground, and ^Z stops it.
- `jobs` lists them, `fg %2` brings job 2 back, and `bg` continues the
  last one in the background.
- A background job that reads the terminal is stopped until it is
  brought to the foreground.

## Manual pages

Every command has a manual page: `man ls`, `man 5 sudoers`, and
`man -k word` to search.  A page sits beside its program's source
(`bin/ls/ls.1`).  It is plain text with a few lines that say what the
options and arguments are (`.opt -u user`, `.args command`), which
`man` shows and the shell completes from.  `man 5 man` describes the
format.

## Editing files

`vi file` edits a file on the screen.  It has the commands most used of
other vi editors: motions (`w`, `b`, `f`, `G`, `/pattern`), operators
with them (`dw`, `c$`, `y3j`, `dd`), `p`, `u` and `^R` to undo and redo,
`.` to repeat, and `:w`, `:q`, `:wq`, `:s/re/text/g`.  `man vi` lists
them all.

The usual tools work on text in pipelines and scripts: `grep`, `sed`,
`sort`, `uniq`, `cut`, `tr`, `head`, `tail`, `wc`, `tee`, `xargs`,
`diff`, `cmp`, `expr`, `seq`, `basename`, `dirname`, `realpath`,
`readlink` and `mktemp`.  For example:

    cut -d: -f1,7 /etc/passwd | sort
    grep -rl TODO /data/src | xargs grep -c TODO
    sed -i 's/old/new/g' file

## The file system

| Path | What it is |
|---|---|
| `/bin`, `/sbin` | commands, from the initrd (read-only) |
| `/share/man`, `/share/keymaps` | manual pages, keymaps |
| `/etc` | configuration: `passwd`, `group`, `shadow`, `sudoers`, `rc`, `localtime`, `motd`, `timed.conf`, `syslog.conf`, `crontab` (the data partition's, bound over the initrd's) |
| `/home`, `/root` | the data partition's |
| `/tmp` | your own: `$HOME/tmp`, bound there when you log in |
| `/var` | the data partition's: `/var/log` (the log, syslogd(8)), `/var/cron` (crontabs) |
| `/dev` | `null`, `zero`, `random`, ..., and `tty`, your terminal |
| `/proc` | the processes: `cat /proc/$$/status`, `cat /proc/$$/ns`, `echo stop > /proc/N/ctl` |
| `/data` | the data partition itself (ext4), with the system's source in `/data/src` |
| `/boot` | the EFI system partition (FAT32): the loader, the kernel, the initrd |
| `/srv` | the services: `ls /srv`, `ls /srv/blk` |
| `/mnt` | for mounting by hand |

`mount` lists what is mounted (in your namespace), `df` how full each
file system is, and `lsblk` the disks and partitions.  To mount another
partition:

    mount -t ext2fs blk/sd1p1 /mnt
    umount /mnt

Each login has a namespace of its own, so that mount is seen only in
this session.  For every session, use `sudo mount`.

**Disks.**  Each disk and partition is also a file, `/srv/blk/<name>`,
that root may read and write like any other, with `dd` for instance.
`gpt` shows and edits partition tables; `mkfs.ext2` (`-j` for ext3)
and `mkfs.fat` make file systems; `fsck.ext2` and `fsck.fat` check them
when unmounted, and repair them with `-y`:

    gpt show /srv/blk/sd1
    mkfs.ext2 -j /srv/blk/sd1p1
    fsck.ext2 /srv/blk/sd1p1

**Namespaces.**  Each process has its own view of the files.
`ns sh` starts a shell whose mounts and binds are its own, with no root
needed:

    ns sh
    mount -b /data/src /mnt       # only this shell and its children see it

Directories can also be put together, as Plan 9 does: in your session,
`mount -p $HOME/bin /bin` makes `/bin` show your commands and
then the system's (see `man mount`).

`ns -n /bin -n /tmp -n /srv/pipe sh` starts one that sees only those
paths, and so can use pipes but not the network.  See `man ns` and
[namespaces.md](namespaces.md).

## Things to try

    ls -l /bin
    id; ls -l /etc
    cat /data/README
    grep -n sched_block_to /data/src/sys/kern/kern_ipc.c
    ls /bin | grep '^c' | wc -l
    ps; lsblk; mount; uptime; free; date; dmesg
    sleep 100           # then ^C
    sleep 100 &         # then: kill $!
    ls /srv /srv/blk

The network, through QEMU's NAT (the host is 10.0.2.2):

    ifconfig; route; netstat
    ping -c 3 10.0.2.2; host example.com
    ping -c 3 fec0::2   # IPv6: QEMU's host, through the prefix its router gives
    fetch http://example.com/
    nc -l 80            # with QEMU_NET="-nic user,model=e1000e,hostfwd=tcp::8080-:80",
                        # then on the host: nc localhost 8080

The keyboard:

    keymap -l           # the keymaps there are
    keymap de           # German, with AltGr and dead keys

The time zone is `/etc/localtime`, a POSIX TZ string (`man 5
localtime`), or `$TZ`; `tzset` sets it, by a zone's name or a rule:

    tzset -l Europe     # the zones of /share/zoneinfo, with their rules
    tzset Europe/Berlin # as root; running programs follow at once
    TZ=Asia/Tokyo date  # another zone, for one command

The clock is kept by NTP (`/etc/timed.conf`):

    ntpdate             # how the clock is kept
    ntpdate -q pool.ntp.org
    date 202701010000   # as root; timed sets it, and the hardware clock

The log, and jobs at times:

    logger hello; tail /var/log/messages
    crontab -e          # then a line such as: */5 * * * * date
    tail /var/log/cron  # what the jobs did
