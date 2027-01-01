# System servers, installed in /sbin.
PROGS += servers/console servers/seat servers/evdev servers/vfs servers/tarfs servers/devfs servers/procfs servers/pci
PROGS-$(CONFIG_SRV_PIPE) += servers/pipe
PROGS-$(CONFIG_SRV_LOCAL) += servers/local
PROGS-$(CONFIG_SRV_PTY) += servers/pty
PROGS-$(CONFIG_FS_MSDOSFS) += servers/msdosfs
PROGS-$(CONFIG_FS_EXT2FS) += servers/ext2fs

servers/console_SRCS := servers/console/console.c servers/console/vt.c \
	sys/dev/wsfont/spleen8x16.c
servers/console_DEST := sbin/console
servers/console_LIBS := libkbd libtty

servers/seat_SRCS := servers/seat/seat.c
servers/seat_DEST := sbin/seat
servers/seat_LIBS := libkbd

servers/evdev_SRCS := servers/evdev/evdev.c servers/evdev/seat.c
servers/evdev_DEST := sbin/evdev
servers/evdev_LIBS := libfs

servers/pty_SRCS := servers/pty/pty.c
servers/pty_DEST := sbin/pty
servers/pty_LIBS := libtty

servers/pci_SRCS := servers/pci/pci.c
servers/pci_DEST := sbin/pci

servers/vfs_SRCS := servers/vfs/vfs.c
servers/vfs_DEST := sbin/vfs

servers/tarfs_SRCS := servers/tarfs/tarfs.c
servers/tarfs_DEST := sbin/tarfs
servers/tarfs_LIBS := libfs

servers/devfs_SRCS := servers/devfs/devfs.c
servers/devfs_DEST := sbin/devfs
servers/devfs_LIBS := libfs

servers/procfs_SRCS := servers/procfs/procfs.c
servers/procfs_DEST := sbin/procfs
servers/procfs_LIBS := libfs

servers/pipe_SRCS := servers/pipe/pipe.c
servers/pipe_DEST := sbin/pipe

servers/local_SRCS := servers/local/local.c
servers/local_DEST := sbin/local

servers/msdosfs_SRCS := servers/msdosfs/msdosfs.c
servers/msdosfs_DEST := sbin/msdosfs
servers/msdosfs_LIBS := libfs

servers/ext2fs_SRCS := servers/ext2fs/ext2fs.c servers/ext2fs/csum.c servers/ext2fs/group.c \
	servers/ext2fs/inode.c servers/ext2fs/extent.c servers/ext2fs/dir.c servers/ext2fs/journal.c \
	servers/ext2fs/dcache.c
servers/ext2fs_DEST := sbin/ext2fs
servers/ext2fs_LIBS := libfs

PROGS += servers/authd
servers/authd_SRCS := servers/authd/authd.c servers/authd/sudo.c servers/authd/sudoers.c
servers/authd_DEST := sbin/authd

PROGS += servers/timed
servers/timed_SRCS := servers/timed/timed.c servers/timed/sntp.c
servers/timed_DEST := sbin/timed

PROGS-$(CONFIG_SRV_INET) += servers/inet
servers/inet_SRCS := servers/inet/main.c servers/inet/if.c servers/inet/ip.c servers/inet/ip6.c \
	servers/inet/socket.c servers/inet/tcp.c servers/inet/dhcp.c
servers/inet_DEST := sbin/inet

PROGS-$(CONFIG_SRV_INET) += servers/switch
servers/switch_SRCS := servers/switch/switch.c
servers/switch_DEST := sbin/switch
