# libudev (<libudev.h>): Linux's device database, made up from Inix's
# device files, for the ports that ask it (libinput, Wayland
# compositors).  Not the base system's: the SDK's (share/mk/inix.sdk.mk),
# position independent, as it may be linked into a shared library.
libudev_CFLAGS := -fPIC
libudev-y := lib/libudev/udev.c
