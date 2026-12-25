# User commands, one directory (and one source file) each.
BIN_PROGS := sh cat chmod chown cksum clear cp date df dmesg echo env false find free grep head \
	hexdump id kill ln login ls lsblk man mkdir more mv ns passwd ps rm rmdir sleep stat su sudo sync touch \
	true uname uptime vi wc whoami \
	basename dirname yes seq tee cmp mktemp readlink realpath tail sort uniq cut tr xargs \
	sed diff expr dd du truncate
BIN_PROGS-$(CONFIG_SRV_INET) := fetch host nc netstat ping
BIN_PROGS += $(BIN_PROGS-y)

$(foreach p,$(BIN_PROGS),$(eval PROGS += bin/$(p))$(eval bin/$(p)_SRCS := bin/$(p)/$(p).c))
bin/sh_SRCS += bin/sh/parse.c bin/sh/expand.c bin/sh/arith.c bin/sh/vars.c bin/sh/exec.c \
	bin/sh/jobs.c bin/sh/builtins.c bin/sh/edit.c bin/test/test.c bin/printf/printf.c

# Programs of two files: the shell's builtins share the rest.
PROGS += bin/test bin/printf
bin/test_SRCS := bin/test/main.c bin/test/test.c
bin/printf_SRCS := bin/printf/main.c bin/printf/printf.c
bin/sh_LIBS := libman
bin/man_LIBS := libman
