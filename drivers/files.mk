# Device drivers (user processes), installed in /sbin.
PROGS += drivers/ps2kbd

drivers/ps2kbd_SRCS := drivers/ps2kbd/ps2kbd.c
drivers/ps2kbd_DEST := sbin/ps2kbd
