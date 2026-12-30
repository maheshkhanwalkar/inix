# libseat (<libseat.h>): seatd's interface to the seat, for Wayland
# compositors, over Inix's seat.  The SDK's, as libudev is
# (lib/libudev/files.mk).
libseat_CFLAGS := -fPIC
libseat-y := lib/libseat/seat.c
