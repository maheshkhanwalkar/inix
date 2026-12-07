# User commands, one directory (and one source file) each.
BIN_PROGS := sh cat clear date dmesg echo env false free head hexdump ls lsblk mkdir ps rm \
	rmdir sleep stat true uname uptime wc

$(foreach p,$(BIN_PROGS),$(eval PROGS += bin/$(p))$(eval bin/$(p)_SRCS := bin/$(p)/$(p).c))
