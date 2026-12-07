# Device drivers (user processes), installed in /sbin.
PROGS += drivers/ps2kbd drivers/ahci

drivers/ps2kbd_SRCS := drivers/ps2kbd/ps2kbd.c
drivers/ps2kbd_DEST := sbin/ps2kbd

drivers/ahci_SRCS := drivers/ahci/ahci.c drivers/ahci/part.c
drivers/ahci_DEST := sbin/ahci
drivers/ahci_LIBS := libpci
