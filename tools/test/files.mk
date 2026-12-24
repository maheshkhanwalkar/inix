# Programs for make test (tools/test/cases), installed in /tests.
TEST_PROGS := dpytest epolltest fstest guitest inputtest kbdtest memtest musltest ptytest sectest sigtest thrtest
$(foreach p,$(TEST_PROGS),$(eval PROGS += tools/test/$(p))$(eval tools/test/$(p)_SRCS := tools/test/$(p)/$(p).c)$(eval tools/test/$(p)_DEST := tests/$(p)))
tools/test/kbdtest_LIBS := libkbd
tools/test/musltest_LIBC := musl
tools/test/guitest_LIBS := libgui libdraw
