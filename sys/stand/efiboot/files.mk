#
# UEFI bootloader.  Compiled as position independent code, linked as an ELF
# shared object and converted to a PE/COFF EFI application with objcopy
# (EFIBOOT_OBJCOPY_FLAGS: by objcopy itself, or as a flat copy of an image
# that has its own PE header).  Machine dependent parts live in
# sys/arch/$(MACHINE)/stand/efiboot.
#
EFIBOOT_MD   := sys/arch/$(MACHINE)/stand/efiboot
EFIBOOT_SRCS := sys/stand/efiboot/efiboot.c common/lib/libc/string.c \
	common/lib/libc/format.c $(addprefix $(EFIBOOT_MD)/,$(EFIBOOT_MD_SRCS))
EFIBOOT_OBJS := $(patsubst %,$(O)/stand/%.o,$(EFIBOOT_SRCS))
EFIBOOT_SO   := $(O)/stand/efiboot.so
EFIBOOT_EFI  := $(O)/stand/$(EFIBOOT_NAME)

EFIBOOT_CFLAGS := $(BASE_CFLAGS) $(EFIBOOT_MD_CFLAGS) -D_STANDALONE -Isys -Icommon

$(O)/stand/%.c.o: %.c $(CONFIG_H) | $(MACHINE_LINK)
	@mkdir -p $(dir $@)
	@echo "  CC [efiboot] $<"
	$(Q)$(CC) $(EFIBOOT_CFLAGS) -c $< -o $@

$(O)/stand/%.S.o: %.S $(CONFIG_H) | $(MACHINE_LINK)
	@mkdir -p $(dir $@)
	@echo "  AS [efiboot] $<"
	$(Q)$(CC) $(EFIBOOT_CFLAGS) -D_LOCORE -c $< -o $@

$(EFIBOOT_SO): $(EFIBOOT_OBJS) $(EFIBOOT_MD)/ld.script
	@echo "  LD      $@"
	$(Q)$(LD) -nostdlib -shared -Bsymbolic -znocombreloc --no-undefined \
		-T $(EFIBOOT_MD)/ld.script $(EFIBOOT_OBJS) -o $@

$(EFIBOOT_EFI): $(EFIBOOT_SO)
	@echo "  EFI     $@"
	$(Q)$(OBJCOPY) $(EFIBOOT_OBJCOPY_FLAGS) $< $@

all: $(EFIBOOT_EFI)
