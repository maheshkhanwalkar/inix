# Programs for make test (tools/test/cases), installed in /tests.
TEST_PROGS := epolltest notifytest fdtest fstest inputtest kbdtest memtest musltest ptytest sectest sigtest thrtest vfstest nstest domtest limtest iommutest benchtest forktest tcptest drmtest coretest evdevtest gputest alsatest
$(foreach p,$(TEST_PROGS),$(eval PROGS += tools/test/$(p))$(eval tools/test/$(p)_SRCS := tools/test/$(p)/$(p).c)$(eval tools/test/$(p)_DEST := tests/$(p)))
tools/test/kbdtest_LIBS := libkbd
tools/test/iommutest_LIBS := libpci
tools/test/alsatest_LIBS := libudev
tools/test/alsatest_CFLAGS := -Ilib/libudev

# Scripts for make test, installed in /tests as they are (tools/test/NAME/NAME.sh).
TEST_SCRIPTS := shtest texttest disktest admintest installtest
define test-script
$(DESTDIR)/tests/$(1): tools/test/$(1)/$(1).sh
	@mkdir -p $$(dir $$@)
	$(Q)cp $$< $$@ && chmod 755 $$@
endef
$(foreach s,$(TEST_SCRIPTS),$(eval $(call test-script,$(s))))

# Data for make test, made here with the host's e2fsprogs (as
# tools/mkimage.sh uses): an ext4 file system whose journal needs
# recovery, and an ext2 one with damage fsck.ext2 leaves.
TEST_DATA := journal.img.gz damaged.img.gz
$(DESTDIR)/tests/journal.img.gz: tools/test/journal/mkjournal.sh
	@mkdir -p $(dir $@)
	$(Q)tools/test/journal/mkjournal.sh $@
$(DESTDIR)/tests/damaged.img.gz: tools/test/fsck/mkdamaged.sh
	@mkdir -p $(dir $@)
	$(Q)tools/test/fsck/mkdamaged.sh $@

# Dynamic linking (dyntest): a position independent program, run by the
# dynamic linker (libc.so), with a library it needs and one it opens,
# all in /tests, and the base system's libudev (/lib/libudev.so.1).  (Built here, not as the base system's programs are,
# which are static.)
DYN_CFLAGS := $(filter-out -fno-pic -fno-pie,$(USER_CFLAGS)) -fPIC
DYN_LDFLAGS := -nostdlib -z noexecstack -z max-page-size=4096 --hash-style=both
DYN_O := $(O)/user/tools/test/dyntest
TEST_DYN := dyntest libdyntest.so libdynplug.so
$(DYN_O)/%.pic.o: tools/test/dyntest/%.c $(USER_HDRS) | $(MACHINE_LINK) $(LIBC_INC)/inix/sys $(ABI_INC)/inix/sys
	@mkdir -p $(dir $@)
	@echo "  CC      $< (PIC)"
	$(Q)$(CC) $(DYN_CFLAGS) -c $< -o $@
$(DYN_O)/lib%.so: $(DYN_O)/lib%.pic.o $(LIBC_SO) $(USER_LIBGCC)
	@echo "  LD      $@"
	$(Q)$(LD) -shared $(DYN_LDFLAGS) -soname $(notdir $@) -o $@ $< \
		-L$(O)/lib -lc $(USER_LIBGCC)
$(DYN_O)/dyntest.pic.o: DYN_CFLAGS += -Ilib/libudev
$(DYN_O)/dyntest: $(DYN_O)/dyntest.pic.o $(CRT0) $(DYN_O)/libdyntest.so $(O)/lib/libudev.so.1 \
		$(LIBC_SO) $(USER_LIBGCC)
	@echo "  LD      $@"
	$(Q)$(LD) -pie $(DYN_LDFLAGS) --dynamic-linker /lib/$(LDSO_NAME) -rpath /tests -o $@ \
		$(CRT0) $< -L$(DYN_O) -ldyntest -L$(O)/lib -l:libudev.so.1 -lc $(USER_LIBGCC)
$(DESTDIR)/tests/%: $(DYN_O)/%
	@mkdir -p $(dir $@)
	@echo "  INSTALL tests/$*"
	$(Q)$(OBJCOPY) --strip-debug $< $@
.SECONDARY: $(addprefix $(DYN_O)/,$(TEST_DYN) dyntest.pic.o libdyntest.pic.o libdynplug.pic.o)
-include $(DYN_O)/*.d
