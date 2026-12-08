PROGS += sbin/init
sbin/init_SRCS := sbin/init/init.c sbin/init/initrd.c sbin/init/ns.c

PROGS += sbin/mount sbin/umount
sbin/mount_SRCS := sbin/mount/mount.c
sbin/umount_SRCS := sbin/umount/umount.c

PROGS += sbin/adduser
sbin/adduser_SRCS := sbin/adduser/adduser.c
