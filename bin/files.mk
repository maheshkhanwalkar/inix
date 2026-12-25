# User commands, one directory (and one source file) each.
BIN_PROGS := sh cat chmod chown cksum clear cp date df dmesg echo env false find free grep head \
	hexdump id kill ln login ls lsblk man mkdir more mv ns passwd ps rm rmdir sleep stat su sudo sync touch \
	true uname uptime vi wc whoami \
	basename dirname yes seq tee cmp mktemp readlink realpath tail sort uniq cut tr xargs \
	sed diff expr dd du truncate tar chgrp groups nice nohup time hostname top logger crontab patch install \
	nproc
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
bin/fetch_LIBS := libtls libssl libcrypto
bin/fetch_CFLAGS := -I$(LIBRESSL)/include

# Commands that are shell scripts (bin/NAME/NAME.sh), installed as they are.
BIN_SCRIPTS := port
define bin-script
$(DESTDIR)/bin/$(1): bin/$(1)/$(1).sh
	@mkdir -p $$(dir $$@)
	$(Q)cp $$< $$@ && chmod 755 $$@
endef
$(foreach s,$(BIN_SCRIPTS),$(eval $(call bin-script,$(s))))

# One program under several names (the initrd has no links).
PROGS += bin/gzip bin/gunzip bin/zcat bin/pgrep bin/pkill
GZIP_SRCS := bin/gzip/gzip.c bin/gzip/deflate.c bin/gzip/inflate.c
bin/gzip_SRCS := $(GZIP_SRCS)
bin/gunzip_SRCS := $(GZIP_SRCS)
bin/zcat_SRCS := $(GZIP_SRCS)
bin/pgrep_SRCS := bin/pgrep/pgrep.c
bin/pkill_SRCS := bin/pgrep/pgrep.c
