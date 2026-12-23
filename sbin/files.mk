PROGS += sbin/init
sbin/init_SRCS := sbin/init/init.c sbin/init/initrd.c sbin/init/ns.c

PROGS += sbin/mount sbin/umount
sbin/mount_SRCS := sbin/mount/mount.c
sbin/umount_SRCS := sbin/umount/umount.c

PROGS += sbin/adduser
sbin/adduser_SRCS := sbin/adduser/adduser.c

# One program under three names (the initrd has no links).
PROGS += sbin/shutdown sbin/reboot sbin/poweroff
sbin/shutdown_SRCS := sbin/shutdown/shutdown.c
sbin/reboot_SRCS := sbin/shutdown/shutdown.c
sbin/poweroff_SRCS := sbin/shutdown/shutdown.c

PROGS-$(CONFIG_SRV_INET) += sbin/ifconfig sbin/route
sbin/ifconfig_SRCS := sbin/ifconfig/ifconfig.c
sbin/route_SRCS := sbin/route/route.c

PROGS-$(CONFIG_SRV_DISPLAY) += sbin/gui sbin/greeter
sbin/gui_SRCS := sbin/gui/gui.c
sbin/greeter_SRCS := sbin/greeter/greeter.c
sbin/greeter_LIBS := libui libgui libdraw

PROGS += sbin/keymap
sbin/keymap_SRCS := sbin/keymap/keymap.c
sbin/keymap_LIBS := libkbd
