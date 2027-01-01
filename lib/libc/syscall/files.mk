# Inix's system interface under musl (see dispatch.c), and Inix's own
# functions (lib/libc/inix), for $(O)/lib/libc.a.
libc-syscall-y := \
	lib/libc/syscall/dispatch.c \
	lib/libc/syscall/ioctl.c \
	lib/libc/syscall/epoll.c \
	lib/libc/syscall/fdobj.c \
	lib/libc/syscall/notify.c \
	lib/libc/syscall/fd.c \
	lib/libc/syscall/fork.c \
	lib/libc/syscall/io.c \
	lib/libc/syscall/mem.c \
	lib/libc/syscall/path.c \
	lib/libc/syscall/proc.c \
	lib/libc/syscall/signal.c \
	lib/libc/syscall/socket.c \
	lib/libc/syscall/spawn.c \
	lib/libc/syscall/start.c \
	lib/libc/syscall/vfork.c \
	lib/libc/inix/auth.c \
	lib/libc/inix/blk.c \
	lib/libc/inix/fstab.c \
	lib/libc/inix/inet.c \
	lib/libc/inix/ns.c \
	lib/libc/inix/objs.c \
	lib/libc/inix/password.c \
	lib/libc/inix/server.c \
	lib/libc/inix/sha256.c \
	lib/libc/inix/signame.c \
	lib/libc/inix/thread.c \
	lib/libc/inix/watch.c
