# User commands, one directory (and one source file) each.
BIN_PROGS := sh cat chmod chown cksum clear cp date dmesg echo env false free grep head hexdump ls lsblk mkdir mv ps rm \
	rmdir sleep stat sync touch true uname uptime wc

$(foreach p,$(BIN_PROGS),$(eval PROGS += bin/$(p))$(eval bin/$(p)_SRCS := bin/$(p)/$(p).c))
