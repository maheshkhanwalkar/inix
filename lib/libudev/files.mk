# libudev (<libudev.h>): Linux's device database, made up from Inix's
# device files, for the ports that ask it (libinput, Wayland
# compositors): /lib/libudev.so.1, which the SDK's -ludev links
# (share/mk/inix.user.mk, share/mk/inix.sdk.mk).  Position independent,
# for that.
libudev_CFLAGS := -fPIC
libudev-y := lib/libudev/udev.c
