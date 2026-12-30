# Chapter 18. Terminals and Input

## 18.1. Synopsis

A key press passes through four processes before a shell reads a
character: the input driver, the seat, the console, and the shell
itself.  This chapter follows it, and describes the parts on the way:
the seat, keymaps, the console's terminal emulator, the line
discipline, and pseudo-terminals.

After reading this chapter, you will know:

- how input events reach the program on the screen, and why no program
  can type into another's terminal;
- how a graphical session (a Wayland compositor) shares the screen and
  the input with the console;
- how keymaps turn keys into characters;
- how the console draws, and who may use it;
- how the line discipline implements cooked mode, job control and
  signals;
- how pseudo-terminals work.

## 18.2. From a key to a character

```
keyboard --> i8042 or usb --(SEAT_EVENTS)--> seat --(notification, SEAT_FETCH)--> console
                                                                                     |
                         keymap (libkbd): key events -> UTF-8                        |
                         line discipline (libtty): echo, editing, ^C                 v
                                                             sh: read() on its terminal
```

Unix kernels do all of this inside the kernel, with the console driver,
the keyboard driver and the tty layer calling one another.  Here each
step is a process, and each boundary a message.

## 18.3. Input events and the seat

**Input drivers** (Chapter 17) send events to the seat
(`<inix/input.h>`).  An event is a key or button going down or up,
motion, or a turn of the wheel; an `EV_SYN` ends a group of events
that belong together (a mouse's packet, a USB keyboard's report), and
follows a key on its own too.  Keys are named by where they are, not by what
they type: the codes are USB HID usages, so `KEY_A` is the key that
types "a" on a US keyboard and "q" on a French one.

**The seat** (`servers/seat`) passes events to the *session* whose
virtual terminal is on the screen.

- **Sessions.**  A session is a program that draws the whole screen
  while it has it: the console, with terminals 1 to 4, and graphical
  sessions, each with a terminal of its own.  Root makes sessions
  (`SEAT_SESSION`), each owning a range of terminal numbers: init the
  console's, and a compositor its own (libseat, below).  A session is
  told when one of its terminals is shown (`SEAT_ACTIVE`) and when none
  is (`SEAT_INACTIVE`), and draws only in between.  A *quiet* session
  hears only that, not the input, which its program reads from evdev.
  A session ends when the last handle to it goes (its program exiting,
  say); if it had the screen, the terminal shown before it is shown
  again.
- **Switching.**  Ctrl-Alt-F1 to F12 show terminal 1 to 12, whoever has
  the input: the seat takes those keys itself, so a session that hangs
  cannot keep the screen.  A session may ask for one of its terminals
  to be shown (`SEAT_ACTIVATE`), as the console does for Alt-F1 to
  Alt-F4.
- **The seat never waits for a session.**  Events queue, the session
  gets a notification, and it fetches them (`SEAT_FETCH`).  So a stuck
  session cannot hold up the drivers.
- **Modifiers stay right.**  When the screen changes hands, the keys
  held down go up for the session that had it and down for the one
  that has it now.
- **The keymap** is kept by the seat, one for every session.  Root sets
  it (`SEAT_KEYMAP`, the `keymap` command), and each session is told
  and fetches it.
- **A monitor** is a session without terminals.  It gets every event,
  whoever has the input: evdev's (below), and for testing
  (`/tests/inputtest`).  If its queue fills, the newest events are lost,
  and what it fetches next begins with `SEAT_DROPPED`.

**evdev** (`servers/evdev`, evdev(4)) gives Linux's programs the input
devices as Linux has them, so that libinput, and the Wayland
compositors on it, work unchanged: `/dev/input/event0`, the keyboards,
and `event1`, the mice (the seat does not say which device an event is
from, so there is one of each kind).  Each reads Linux's
`struct input_event`, with Linux's codes (`KEY_A` is 30, `BTN_LEFT`
0x110), and answers Linux's requests (`EVIOC*`, `<linux/input.h>`):
what the device is and has, which keys are down, the events' clock,
grabbing it, revoking a file.  It is a monitor of the seat, so its
files see every event, whichever terminal is shown, as on Linux; a
graphical session's are revoked when its terminal leaves the screen
(libseat, below), as Linux's logind does.  The C library carries the
requests to it as the graphics drivers' (Chapter 17, Section 17.9).

**Graphical sessions.**  Wayland compositors are written against two
libraries of Linux's, which Inix has its own of, in the base system
(and in the SDK, for ports):

- **libseat** (`lib/libseat`, the seatd library's interface) makes the
  compositor a quiet session of the seat, on `XDG_VTNR`'s terminal or
  the first free one from 5 to 12, and shows it.  It opens the
  compositor's devices for it, making it the graphics card's master
  (the console then leaves the screen to it, Section 18.5).  When its
  terminal leaves the screen, libseat gives up the master, so that the
  console draws, and revokes the input files; when it comes back,
  libseat takes the master again and the compositor opens its input
  anew.  A thread turns the seat's notifications into an eventfd's, the
  descriptor compositors poll.  It is root's, as the seat's sessions
  are.
- **libudev** (`lib/libudev`, systemd's library's interface) says which
  devices there are, as libinput and compositors look for them: the
  input devices in `/dev/input`, with the properties libinput reads
  (`ID_INPUT_KEYBOARD`, `ID_INPUT_MOUSE`, ...), from what each device
  has; and the graphics cards in `/dev/dri`.  They have the tags
  udev's rules for seats give them (`seat`, and `master-of-seat` for
  the cards), which Muffin looks for.  Devices do not come and go yet,
  so its monitor never says anything.
- **logind** (`sysutils/logind`, a port of Inix's own) is systemd's
  logind for the desktops written against it (Muffin, Cinnamon): over
  D-Bus, it makes sessions of the seat through libseat, opens their
  devices for their compositors, and takes them away while another
  terminal is shown, as Linux's does.

## 18.4. Keymaps

libkbd (`<inix/kbd.h>`, `lib/libkbd`) turns key events into what a
terminal sends.

- A **keymap** gives each key up to four symbols, by level: plain,
  Shift, AltGr, and Shift with AltGr.
- A symbol is a Unicode character or a **dead key**.  A dead key types
  nothing itself but changes the next character (´ then e gives é), as
  the keymap's compose table says.
- A **`struct kbd`** follows one keyboard: the modifiers held, Caps
  Lock and Num Lock, a dead key pending.  `kbd_event` says what each
  key typed, and `kbd_tty` turns that into bytes: UTF-8 text, control
  characters, and the escape sequences for cursor and function keys.

Keymaps are text files (keymap(5)) in `/share/keymaps`: `us`, `uk` and
`de`.  The US keymap is also built in (`lib/libkbd/us.c`, which
`kbdtest` checks against the file), so the console has one before any
file can be read.  `keymap de` switches, and `/etc/rc` sets the keymap
at boot (Chapter 5).

## 18.5. The console

The console (`servers/console`) has four terminals on the screen, each
a screen of its own, one shown at a time.  Terminal 1 is also copied to
the serial port (a 16550 on a PC, a PL011 on arm64), and takes its
input.  Without a screen, the serial line is the only terminal.

The screen is the firmware's framebuffer from boot, until there is a
graphics card: init gives the console an open `/dev/dri/card0`
(`CON_DISPLAY`) once its driver is up, and the terminals move to a
buffer of the card's, keeping what fits of them (Section 17.9).  The
console is then the card's console client, as Linux's is: it draws
while no program is the card's master, and leaves the screen to one
that is, drawing everything again when it goes.  When the display
changes size (a virtual machine's window, resized) the console takes
the new size, and the terminals' programs are told (`SIGWINCH`).  On a
machine whose only display is the card (QEMU with `-vga none` and a
virtio GPU), the console has the serial line alone until the driver is
up, and its four terminals then; so init makes its session of the seat
after the drivers.

### 18.5.1. The terminal emulator

The emulator (`servers/console/vt.c`) keeps a grid of cells for each
terminal and handles a small subset of ANSI escape sequences (its
`TERM` is `inix`; the `devel/ncurses` port has its terminfo entry):

- cursor movement and positioning (`CUU`, `CUD`, `CUF`, `CUB`, `CHA`,
  `CUP`);
- erasing the display or a line (`ED`, `EL`);
- SGR colours and attributes: bold, reverse, 8 and 16 colours.

There are no scrolling regions and no insertion or deletion of lines,
so full-screen programs redraw more than they would on an xterm.

It redraws only the rows that changed.  Framebuffer memory is mapped
write-combining, which is fast to write and very slow to read, so it is
never read back: rows are rendered into RAM and copied out in one
burst.  On a card's buffer, the console then says which rows it drew
(`DIRTYFB`): the host shows only what it is told of.  The font is Spleen 8x16, Latin-1 only, shared with the kernel's
boot console (`sys/dev/wsfont`, made from BDF by `tools/bdf2c.py`).

### 18.5.2. Who may do what

The console decides by badge:

- Its service handle is in `/srv`, for anyone to find, so on it the
  console answers only root.
- Root opens terminals with `CON_OPEN`: login does, for the user it
  then becomes.
- init and the servers write on the service handle, as terminal 1.
- A terminal's handle is a file and nothing more.
- Input comes only from the seat, so no program can type into
  another's terminal; there is no `TIOCSTI`.

## 18.6. The line discipline

libtty (`<inix/ldisc.h>`, `lib/libtty/ldisc.c`) is the terminal line
discipline, a library shared by the console and the pty server rather
than a layer of its own.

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
  for, which is what `jobs`, `fg` and `bg` work with.  This is among
  the groups of the terminal's session: that of whoever set the
  foreground group.  A process of another session reads when it likes,
  as on Unix one whose controlling terminal this is not: a terminal
  multiplexer's server, reading the terminal its client handed it.
- **Readers that find no input wait**: the server defers their reply
  until input comes.
- **For epoll** a terminal is always writable, and readable when a read
  would not wait.

Terminals take `FILE_IOCTL`: the window size (`IOCTL_TTY_SIZE`, and
`IOCTL_TTY_SETSIZE` on a pty's master), raw or cooked mode, and the
foreground process group.  The C library builds `tcgetattr`,
`tcsetattr`, `tcsetpgrp` and `TIOCGWINSZ` on them.

`/dev/tty` is the session's terminal: login and su mount it there in
the session's namespace (Chapter 14, Section 14.6.1), and so does
`TIOCSCTTY` (forkpty's child), in a namespace of the caller's own.  `getpass` still
reads standard input, so that a password may be piped in.

## 18.7. Pseudo-terminals

A pty (`servers/pty`) is a terminal whose other side is a program.
Whatever the program holding the master writes is typed on the
terminal, the slave, where a shell reads it.  Whatever the shell writes
is read from the master.

- **Making one.**  Anyone may open a pty: `PTY_OPEN` gives the master,
  and `PTY_SLAVE`, on the master, gives the slave.  A pty is reached
  only through its handles, so there are no names in `/dev/pts` to
  protect.  The C library's `openpty` wraps this.
- **The slave** has the same line discipline as the console's
  terminals.
- **Flow control.**  A slave writer waits while the master has 64 KiB
  unread, so a busy program goes at the reader's pace.
- **Hanging up.**  When the master's last handle goes, closed or with
  its holder killed (the server watches its badge), the pty hangs up:
  the slave's foreground process group gets `SIGHUP`, waiting reads
  end, and the slave's handles answer `EBADF` from then on.
- **End of file.**  The master reads end of file once every slave
  handle is closed.

`ptytest` drives a shell through a pty.
