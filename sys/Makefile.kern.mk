#
# Kernel build.  Machine independent sources are listed in
# sys/conf/files.mk, machine dependent ones in
# sys/arch/$(MACHINE)/conf/files.$(MACHINE).mk.
#
kern-y :=
include sys/conf/files.mk
include sys/arch/$(MACHINE)/conf/files.$(MACHINE).mk

KERNEL_OBJS := $(patsubst %,$(O)/sys/%.o,$(kern-y))
KERNEL_ELF  := $(O)/sys/inix
KERNEL_LDS  := sys/arch/$(MACHINE)/conf/ld.script

KERNEL_CFLAGS := $(BASE_CFLAGS) $(KERNEL_MD_CFLAGS) -D_KERNEL -Isys -Icommon

$(O)/sys/%.c.o: %.c $(CONFIG_H) | $(MACHINE_LINK)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(KERNEL_CFLAGS) -c $< -o $@

$(O)/sys/%.S.o: %.S $(CONFIG_H) | $(MACHINE_LINK)
	@mkdir -p $(dir $@)
	@echo "  AS      $<"
	$(Q)$(CC) $(KERNEL_CFLAGS) -D_LOCORE -c $< -o $@

$(KERNEL_ELF): $(KERNEL_OBJS) $(KERNEL_LDS)
	@echo "  LD      $@"
	$(Q)$(LD) -nostdlib -static -z max-page-size=4096 -z noexecstack \
		-T $(KERNEL_LDS) $(KERNEL_OBJS) -o $@

.PHONY: kernel
kernel: $(KERNEL_ELF)
all: $(KERNEL_ELF)
