# Terminals, input and keymaps

From a key press to a character in a shell's `read`:

```
keyboard --> i8042 --(SEAT_EVENTS)--> seat --(notification, SEAT_FETCH)--> console
                                                                             |
                     keymap (libkbd): key events -> UTF-8                    |
                     line discipline (libtty): echo, editing, ^C             v
                                                         sh: read() on its terminal
```

## Input: drivers and the seat

**Input drivers** send events to the seat (`<inix/input.h>`).  An event
is one of:

- a key or button going down or up;
- motion;
- a turn of the wheel.

An `EV_SYN` ends a group of events that belong together.  Keys are
named by where they are, not what they type: the codes are USB HID
usages, so `KEY_A` is the key that types "a" on a US keyboard and "q"
on a French one.  The only input driver is i8042, the PS/2 keyboard
and mouse.

**The seat** (`servers/seat`) passes events to the *session* whose
virtual terminal is on the screen.

- **Sessions.**  A session is a program that draws the whole screen
  while it has it.  Today that is the console, with terminals 1 to 4.
  init makes sessions (`SEAT_SESSION`, root only), each owning a range
  of terminal numbers.  A session is told when one of its terminals is
  shown (`SEAT_ACTIVE`) and when none is (`SEAT_INACTIVE`), and draws
  only in between.
- **Switching.**  Ctrl-Alt-F1 to F12 show terminal 1 to 12, whoever has
  the input: the seat takes those keys itself.  A session may ask for
  one of its terminals to be shown (`SEAT_ACTIVATE`): the console does
  for Alt-F1 to Alt-F4.
- **The seat never waits for a session.**  Events queue, the session
  gets a notification, and it fetches them (`SEAT_FETCH`).  So a stuck
  session can't hold up the drivers.
- **Modifiers stay right.**  When the screen changes hands, the keys
  held down go up for the session that had it and down for the one
  that has it now.
- **The keymap** is kept by the seat, one for every session.  Root sets
  it (`SEAT_KEYMAP`, the `keymap` command), and each session is told
  and fetches it.
- **A monitor** is a session without terminals.  It gets every event,
  whoever has the input, for testing (`/tests/inputtest`).

## Keymaps

libkbd (`<inix/kbd.h>`, `lib/libkbd`) turns key events into what a
terminal sends.

- A **keymap** gives each key up to four symbols, by level: plain,
  Shift, AltGr, Shift+AltGr.
- A symbol is a Unicode character or a **dead key**.  A dead key types
  nothing itself but changes the next character (´ then e: é), as the
  keymap's compose table says.
- A **`struct kbd`** follows one keyboard: the modifiers held, Caps
  Lock and Num Lock, a dead key pending.  `kbd_event` says what each
  key typed, and `kbd_tty` turns that into bytes: UTF-8 text, control
  characters, and the escape sequences for cursor and function keys.

Keymaps are text files (keymap(5)) in `/share/keymaps`: `us`, `uk`
and `de`.  The US keymap is also built in (`lib/libkbd/us.c`, which
`kbdtest` checks against the file), so the console has one before any
file can be read.  `keymap de` switches, and `/etc/rc` sets the keymap
at boot.

## The console

The console (`servers/console`) has four terminals on the framebuffer,
each a screen of its own, one shown at a time.  Terminal 1 is also
copied to the first serial port, and takes its input.  Without a
framebuffer it is the only terminal.

**The terminal emulator** (`servers/console/vt.c`) keeps a grid of
cells for each terminal and handles a subset of ANSI escape sequences:

- cursor movement and positioning;
- erasing the display or a line;
- SGR colours and attributes: bold, reverse, 8 and 16 colours.

It redraws only the rows that changed.  Framebuffer memory is
write-combining, so fast to write and very slow to read, and is never
read back.  Rows are rendered into RAM and copied out in one burst.
The font is Spleen 8x16, Latin-1 only, shared with the kernel's boot
console (`sys/dev/wsfont`, made from BDF by `tools/bdf2c.py`).

**Who may do what** goes by badge.

- The console's service handle is in `/srv`, for anyone to find, so
  the console answers only root on it.
- Root opens terminals with `CON_OPEN`: login does, for the user it
  then becomes.
- init and the servers write on the service handle, as terminal 1.
- A terminal's handle is a file and nothing more.
- Input comes only from the seat, so no program can type into
  another's terminal.

## The line discipline

libtty (`<inix/ldisc.h>`, `lib/libtty/ldisc.c`) is the terminal line
discipline, shared by the console and the pty server.

- **Cooked mode** (the default) edits input a line at a time:
  - echo, backspace, ^U (erase the line), ^D (end of file);
  - a read returns at most one line;
  - ^C, ^\ and ^Z send `SIGINT`, `SIGQUIT` and `SIGTSTP` to the
    foreground process group, and ^C also throws the line away.
- **Raw mode** passes bytes through.  The shell's line editor, `more`
  and `getpass` use it.
- **Only the foreground process group reads.**  Others get `SIGTTIN`,
  which stops them, and their reads wait until they are in the
  foreground.  The shell sets the foreground group to the job it waits
  for, which is what `jobs`, `fg` and `bg` work with.
- **Readers that find no input wait.**  The server defers their reply
  until input comes.
- **For epoll** a terminal is always writable, and readable when a
  read wouldn't wait.

Terminals take `FILE_IOCTL`: the window size (`IOCTL_TTY_SIZE`, and
`IOCTL_TTY_SETSIZE` on a pty's master), raw or cooked mode, and the
foreground process group.  libc builds `tcgetattr`, `tcsetattr`,
`tcsetpgrp` and `TIOCGWINSZ` on them.  `/dev/tty` is the session's
terminal: login and su mount it there in the session's namespace (see
[namespaces.md](namespaces.md)).  `getpass` still reads standard input,
so that a password may be piped in.

## Pseudo-terminals

A pty (`servers/pty`) is a terminal whose other side is a program.
Whatever the program holding the master writes is typed on the
terminal, the slave, where a shell reads it.  Whatever the shell writes
is read from the master.

- **Making one.**  Anyone may open a pty (`PTY_OPEN` gives the master;
  `PTY_SLAVE`, on the master, gives the slave).  A pty is reached only
  through its handles, so there are no names to protect.  libc's
  `openpty` wraps this.
- **The slave** has the same line discipline as the console's
  terminals.
- **Flow control.**  A slave writer waits while the master has 64 KiB
  unread, so a busy program goes at the reader's pace.
- **Hanging up.**  When the master is closed, or the process that
  opened it dies (the server watches it with `ipc_watch`), the pty
  hangs up:
  - the slave's foreground process group gets `SIGHUP`;
  - waiting reads end;
  - the slave's handles answer `EBADF` from then on.
- **End of file.**  The master reads end of file once every slave
  handle is closed.

`ptytest` drives a shell through a pty.
