# Chapter 4. Using Inix

## 4.1. Synopsis

This chapter is a tour of Inix from its shell, for someone who knows
Unix.  Most of what you know carries over; the differences come from
the microkernel underneath, and are pointed out where they show.

After reading this chapter, you will know:

- how to log in, switch terminals, and end a session;
- what the shell supports, and how its subshells differ from those of
  a forking Unix;
- how to find documentation on the system;
- how to edit files and work with text;
- how the file system is laid out, and why;
- how to change your own view of the files without being root.

## 4.2. Logging in

The system comes up at a login prompt on each of the console's four
terminals and on the serial line.  Two accounts exist after
installation:

| User | Password | Notes |
|---|---|---|
| `root` | `root` | the administrator |
| `user` | `user` | in the group `wheel`, which `sudo` lets run anything |

Change both passwords before connecting a real machine to a network
(Chapter 5).

Ctrl-Alt-F1 to Ctrl-Alt-F4 switch between the terminals, as do
Alt-F1 to Alt-F4 when the console has the screen.  Each terminal has
its own login session.  `exit` (or ^D) logs out, and a new login
prompt appears.

`poweroff`, `reboot` and `shutdown -r|-h|-p` end the system cleanly:
every file system is unmounted, and so written back, first.  They
need root.

## 4.3. The shell

`sh` speaks POSIX's shell language, less aliases:

| Feature | Syntax |
|---|---|
| quoting | `'single'`, `"double with $VAR"` |
| parameters | `$VAR`, `${VAR:-default}`, `${f%.c}`, `$1`, `"$@"`, `$?`, `$!` |
| substitution | `$(cmd)`, `` `cmd` ``, `$((n + 1))` |
| wildcards | `*`, `?`, `[a-m]` |
| redirection | `< in`, `> out`, `>> log`, `2> err`, `2>&1`, `3>&-`, `<<EOF` |
| pipelines and lists | `a \| b`, `a ; b`, `a && b`, `a \|\| b`, `! a`, `cmd &` |
| compound commands | `if`, `while`, `until`, `for`, `case`, `( )`, `{ }` |
| functions | `name() { ...; }`, with `local` and `return` |

Among the builtins are `cd`, `read`, `echo`, `printf`, `test` (`[`),
`set`, `export`, `trap`, `wait`, `getopts`, `eval`, `ulimit` and `.`.
`help` lists them, and sh(1) describes each.  `sh file` runs a script,
as does a file with a `#!` line run by name; `sh -c 'cmds'` runs a
string; `sh -l` is a login shell, which shows `/etc/motd` and runs
`/etc/profile` and `~/.profile`.

### 4.3.1. Subshells without fork

The kernel has no `fork`, so the shell cannot copy itself.  A subshell
(`( list )`, `$(cmd)`, or a builtin, loop or function in a pipeline or
in the background) is a new `sh` process, started with the variables,
functions, options and traps of this one.  Scripts see no difference,
except one that POSIX allows: in a script, the last command of a
pipeline runs in the shell itself, so

    $ n=0; ls | while read f; do n=$((n + 1)); done; echo $n

prints the number of files, as in ksh and zsh rather than as in a
forking `sh`.

### 4.3.2. Editing, history and completion

Lines are edited as in other shells: ^A, ^E, ^W, ^U, ^K, ^Y and the
cursor keys.  Up and Down go through the history, among the lines that
begin with what is typed; ^R searches it.  History is kept in
`~/.sh_history`.

Tab completes commands, `$VARIABLES`, and a command's options and
arguments, taken from its manual page:

    $ ls -<Tab>          lists ls's options, each with what it does
    $ sudo -u <Tab>      lists the users
    $ kill <Tab>         lists the processes

As you type, the shell suggests in grey how the line may go on, from
the history or a sole completion.  Right accepts the suggestion, and
^Right accepts a word of it.

### 4.3.3. Jobs

Each pipeline is a job, in a process group of its own.  ^C interrupts
the job in the foreground and ^Z stops it; `jobs` lists the jobs, `fg
%2` brings job 2 back, and `bg` continues the last one in the
background.  A background job that reads from the terminal is stopped
until it is brought to the foreground.

## 4.4. Getting help

Every command has a manual page:

    $ man ls
    $ man 5 sudoers
    $ man -k file          # search the pages' one-line descriptions

A page sits beside its program's source (`bin/ls/ls.1`).  Pages are
plain text with a few directives (`.opt -u user`, `.args command`)
that `man` formats and the shell completes from; man(5) describes the
format.  Ports install their own pages in `/local/share/man`, but
`man` cannot format troff, so those are of limited use.

This handbook is in `/data/src/share/doc` on a running system, beside
the source.

## 4.5. Editing files and working with text

`vi file` edits a file on the screen.  It has the commands most used
of other vi editors: motions (`w`, `b`, `f`, `G`, `/pattern`),
operators with them (`dw`, `c$`, `y3j`, `dd`), `p`, `u` and ^R to undo
and redo, `.` to repeat, and `:w`, `:q`, `:wq`, `:s/re/text/g`.  vi(1)
lists them all.  Ports add `less` and others (Chapter 9).

The usual text tools are there: `grep`, `sed`, `awk` (from a port),
`sort`, `uniq`, `cut`, `tr`, `head`, `tail`, `wc`, `tee`, `xargs`,
`diff`, `patch`, `cmp`, `expr`, `seq`, `find`, and `tar`, `gzip` and
`gunzip` for archives:

    $ cut -d: -f1,7 /etc/passwd | sort
    $ grep -rl TODO /data/src/sys | xargs grep -c TODO
    $ sed -i 's/old/new/g' file

## 4.6. The file system layout

| Path | What it is |
|---|---|
| `/bin`, `/sbin` | commands, from the initrd (read-only); `/bin` also shows the ports' commands from `/local/bin` |
| `/share` | manual pages, keymaps, time zones |
| `/etc` | configuration (the data partition's, bound over the initrd's) |
| `/home`, `/root` | home directories (the data partition's) |
| `/tmp` | your own temporary directory: `$HOME/tmp`, bound there when you log in |
| `/var` | logs (`/var/log`), crontabs (`/var/cron`), run-time files (`/var/run`) |
| `/local` | software installed from ports (Chapter 9) |
| `/dev` | `null`, `zero`, `full`, `random`, `urandom`, and `tty`, your terminal |
| `/proc` | one directory per process: `status`, `ns`, `ctl` |
| `/srv` | the system's services, by name: `ls /srv`, `ls /srv/blk` |
| `/data` | the data partition itself, with the source tree in `/data/src` |
| `/boot` | the EFI system partition: the loader, the kernel and the initrd |
| `/mnt` | for mounting by hand |

The root is the initrd, a tar archive loaded with the kernel and
served read-only from memory.  Everything that changes lives on the
data partition, and `/etc/rc` binds its directories over the root's at
boot (Chapter 5).  So a system whose data partition is damaged still
boots, with the initrd's `/etc`, and root can still log in to repair
it.

`/srv` is worth a look.  It lists every service the system has, as
files: the disks (`/srv/blk/sd0`), the network (`/srv/inet`), the
console, the authentication server.  A program reaches a service by
looking its name up there, and a process without `/srv/inet` in its
view cannot reach the network at all.

`/proc` shows processes as files:

    $ cat /proc/$$/status       # this shell: its name, ids, memory, state
    $ cat /proc/$$/ns           # its namespace's mount table
    $ echo stop > /proc/1234/ctl

`mount` lists what is mounted, `df` how full each file system is, and
`lsblk` the disks and partitions.  Chapter 6 covers storage.

## 4.7. Your own view of the files

Each process sees the files through its own *namespace*, a mount table
it inherits from its parent and may change without affecting anyone
else.  Each login session has its own, so a mount made in one session
is seen only there, and mounting in your own namespace needs no root.

    $ ns sh                         # a shell with a namespace of its own
    $ mount -b /data/src /mnt       # only this shell and its children see it

Directories can be combined, as in Plan 9.  `mount -p dir path` puts
`dir` in front of `path`, so that a name is looked up in `dir` first:

    $ mount -p $HOME/bin /bin       # your commands first, then the system's

`ns -n` starts a command that sees only the paths you name, which
makes a cheap sandbox:

    $ ns -n /bin -n /tmp -n /srv/pipe sh

This shell can run commands and use pipes, but cannot reach the
network, the disks, or anyone's files outside `/tmp`.  Chapter 8
covers namespaces and jails, and Chapter 14 how they work.

## 4.8. Things to try

    $ ls -l /bin; ls /srv /srv/blk
    $ ps; lsblk; mount; uptime; free; date; dmesg
    $ grep -n sched_block_to /data/src/sys/kern/kern_ipc.c
    $ sleep 100 &        # then: kill $!
    $ ping -c 3 10.0.2.2; host example.com
    $ fetch https://example.com/
    $ keymap -l          # the keymaps; as root, keymap de switches
    $ TZ=Asia/Tokyo date
    $ logger hello; sudo tail /var/log/messages
