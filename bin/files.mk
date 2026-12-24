# User commands, one directory (and one source file) each.
BIN_PROGS := sh cat chmod chown cksum clear cp date df dmesg echo env false find free grep head \
	hexdump id kill ln login ls lsblk man mkdir more mv passwd ps rm rmdir sleep stat su sudo sync touch \
	true uname uptime wc whoami
BIN_PROGS-$(CONFIG_SRV_INET) := fetch host nc netstat ping
BIN_PROGS-$(CONFIG_SRV_DISPLAY) += calc calendar clock files panel sketch timezone
BIN_PROGS-$(CONFIG_SRV_DISPLAY)$(CONFIG_SRV_PTY) += term
BIN_PROGS += $(BIN_PROGS-y) $(BIN_PROGS-yy)

$(foreach p,$(BIN_PROGS),$(eval PROGS += bin/$(p))$(eval bin/$(p)_SRCS := bin/$(p)/$(p).c))
bin/sh_SRCS += bin/sh/edit.c
bin/sh_LIBS := libman
bin/man_LIBS := libman
bin/calc_LIBS := libui libgui libdraw
bin/calendar_LIBS := libui libgui libdraw
bin/timezone_LIBS := libui libgui libdraw
bin/files_LIBS := libui libgui libdraw
bin/clock_LIBS := libgui libdraw
bin/panel_LIBS := libui libgui libdraw
bin/sketch_LIBS := libgui libdraw
bin/term_SRCS += bin/term/screen.c
bin/term_LIBS := libgui libdraw libkbd
