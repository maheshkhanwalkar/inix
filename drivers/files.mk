# Device drivers (user processes), installed in /sbin.
PROGS-$(CONFIG_DRV_PS2KBD) += drivers/ps2kbd
PROGS-$(CONFIG_DRV_AHCI) += drivers/ahci
PROGS-$(CONFIG_DRV_E1000) += drivers/e1000

drivers/ps2kbd_SRCS := drivers/ps2kbd/ps2kbd.c
drivers/ps2kbd_DEST := sbin/ps2kbd

drivers/ahci_SRCS := drivers/ahci/ahci.c drivers/ahci/part.c
drivers/ahci_DEST := sbin/ahci
drivers/ahci_LIBS := libpci

drivers/e1000_SRCS := drivers/e1000/e1000.c
drivers/e1000_DEST := sbin/e1000
drivers/e1000_LIBS := libpci
