# Programs for make test (tools/test/cases), installed in /tests.
TEST_PROGS := epolltest fstest inputtest kbdtest memtest musltest ptytest sectest sigtest thrtest vfstest nstest domtest limtest iommutest benchtest
$(foreach p,$(TEST_PROGS),$(eval PROGS += tools/test/$(p))$(eval tools/test/$(p)_SRCS := tools/test/$(p)/$(p).c)$(eval tools/test/$(p)_DEST := tests/$(p)))
tools/test/kbdtest_LIBS := libkbd
tools/test/iommutest_LIBS := libpci
