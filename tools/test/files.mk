# Programs for make test (tools/test/cases), installed in /tests.
TEST_PROGS := epolltest fstest inputtest kbdtest memtest musltest ptytest sectest sigtest thrtest vfstest nstest domtest limtest iommutest benchtest forktest tcptest drmtest
$(foreach p,$(TEST_PROGS),$(eval PROGS += tools/test/$(p))$(eval tools/test/$(p)_SRCS := tools/test/$(p)/$(p).c)$(eval tools/test/$(p)_DEST := tests/$(p)))
tools/test/kbdtest_LIBS := libkbd
tools/test/iommutest_LIBS := libpci

# Scripts for make test, installed in /tests as they are (tools/test/NAME/NAME.sh).
TEST_SCRIPTS := shtest texttest disktest admintest
define test-script
$(DESTDIR)/tests/$(1): tools/test/$(1)/$(1).sh
	@mkdir -p $$(dir $$@)
	$(Q)cp $$< $$@ && chmod 755 $$@
endef
$(foreach s,$(TEST_SCRIPTS),$(eval $(call test-script,$(s))))

# Data for make test, made here: an ext4 file system whose journal needs
# recovery (with the host's e2fsprogs, as tools/mkimage.sh uses).
TEST_DATA := journal.img.gz
$(DESTDIR)/tests/journal.img.gz: tools/test/journal/mkjournal.sh
	@mkdir -p $(dir $@)
	$(Q)tools/test/journal/mkjournal.sh $@
