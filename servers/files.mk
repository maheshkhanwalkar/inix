# System servers, installed in /sbin.
PROGS += servers/console servers/vfs servers/tarfs

servers/console_SRCS := servers/console/console.c servers/console/vt.c \
	sys/dev/wsfont/spleen8x16.c
servers/console_DEST := sbin/console

servers/vfs_SRCS := servers/vfs/vfs.c
servers/vfs_DEST := sbin/vfs

servers/tarfs_SRCS := servers/tarfs/tarfs.c
servers/tarfs_DEST := sbin/tarfs
servers/tarfs_LIBS := libfs
