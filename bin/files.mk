# User commands, one directory (and one source file) each.
BIN_PROGS := sh cat clear dmesg echo env free head hexdump ls mkdir ps rm \
	rmdir sleep stat uname uptime wc

$(foreach p,$(BIN_PROGS),$(eval PROGS += bin/$(p))$(eval bin/$(p)_SRCS := bin/$(p)/$(p).c))
