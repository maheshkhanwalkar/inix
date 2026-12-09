# Sources of the C library (built into $(O)/lib/libc.a).
libc-y := \
	common/lib/libc/format.c \
	common/lib/libc/string.c \
	lib/libc/gen/dirent.c \
	lib/libc/gen/err.c \
	lib/libc/gen/errno.c \
	lib/libc/gen/exit.c \
	lib/libc/gen/getpass.c \
	lib/libc/gen/pwd.c \
	lib/libc/gen/sha256.c \
	lib/libc/gen/spawn.c \
	lib/libc/gen/start.c \
	lib/libc/gen/time.c \
	lib/libc/inix/auth.c \
	lib/libc/inix/ns.c \
	lib/libc/inix/password.c \
	lib/libc/inix/reboot.c \
	lib/libc/inix/server.c \
	lib/libc/inix/thread.c \
	lib/libc/net/inet.c \
	lib/libc/net/resolv.c \
	lib/libc/net/socket.c \
	lib/libc/stdio/printf.c \
	lib/libc/stdio/scanf.c \
	lib/libc/stdio/stdio.c \
	lib/libc/stdlib/getopt.c \
	lib/libc/stdlib/malloc.c \
	lib/libc/stdlib/misc.c \
	lib/libc/stdlib/strtol.c \
	lib/libc/string/string.c \
	lib/libc/sys/cred.c \
	lib/libc/sys/file.c \
	lib/libc/sys/io.c \
	lib/libc/sys/random.c \
	lib/libc/sys/signal.c \
	lib/libc/arch/$(MACHINE)/sigreturn.S
