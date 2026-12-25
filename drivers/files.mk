# Device drivers (user processes), installed in /sbin.
PROGS-$(CONFIG_DRV_I8042) += drivers/i8042
PROGS-$(CONFIG_DRV_AHCI) += drivers/ahci
PROGS-$(CONFIG_DRV_NVME) += drivers/nvme
PROGS-$(CONFIG_DRV_E1000) += drivers/e1000

drivers/i8042_SRCS := drivers/i8042/i8042.c
drivers/i8042_DEST := sbin/i8042

drivers/ahci_SRCS := drivers/ahci/ahci.c
drivers/ahci_DEST := sbin/ahci
drivers/ahci_LIBS := libpci libblk

drivers/nvme_SRCS := drivers/nvme/nvme.c
drivers/nvme_DEST := sbin/nvme
drivers/nvme_LIBS := libpci libblk

drivers/e1000_SRCS := drivers/e1000/e1000.c
drivers/e1000_DEST := sbin/e1000
drivers/e1000_LIBS := libpci
