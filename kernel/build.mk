#
# Kernel build.  Source lists use paths relative to the repository root;
# architecture code adds itself through kernel/arch/$(ARCH)/build.mk.
#
kernel-y :=
include kernel/core/build.mk
include kernel/arch/$(ARCH)/build.mk

KERNEL_OBJS := $(patsubst %,$(O)/kernel/%.o,$(kernel-y))
KERNEL_ELF  := $(O)/kernel/kernel.elf
KERNEL_LDS  := kernel/arch/$(ARCH)/kernel.lds

KERNEL_CFLAGS := $(BASE_CFLAGS) $(KERNEL_ARCH_CFLAGS) -D__KERNEL__ \
	-Ikernel/include -Ikernel/arch/$(ARCH)/include

$(O)/kernel/%.c.o: %.c $(CONFIG_H)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(KERNEL_CFLAGS) -c $< -o $@

$(O)/kernel/%.S.o: %.S $(CONFIG_H)
	@mkdir -p $(dir $@)
	@echo "  AS      $<"
	$(Q)$(CC) $(KERNEL_CFLAGS) -D__ASSEMBLY__ -c $< -o $@

$(KERNEL_ELF): $(KERNEL_OBJS) $(KERNEL_LDS)
	@echo "  LD      $@"
	$(Q)$(LD) -nostdlib -static -z max-page-size=4096 -z noexecstack \
		-T $(KERNEL_LDS) $(KERNEL_OBJS) -o $@

.PHONY: kernel
kernel: $(KERNEL_ELF)
all: $(KERNEL_ELF)
