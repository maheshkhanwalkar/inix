#
# UEFI bootloader.  Compiled as position independent code, linked as an ELF
# shared object and converted to a PE/COFF EFI application with objcopy.
#
LOADER_SRCS := boot/uefi/main.c lib/string.c lib/format.c \
	$(addprefix boot/uefi/$(ARCH)/,$(LOADER_ARCH_SRCS))
LOADER_OBJS := $(patsubst %,$(O)/boot/%.o,$(LOADER_SRCS))
LOADER_SO   := $(O)/boot/loader.so
LOADER_EFI  := $(O)/boot/$(LOADER_EFI_NAME)

LOADER_CFLAGS := $(BASE_CFLAGS) $(LOADER_ARCH_CFLAGS)

$(O)/boot/%.c.o: %.c $(CONFIG_H)
	@mkdir -p $(dir $@)
	@echo "  CC [boot] $<"
	$(Q)$(CC) $(LOADER_CFLAGS) -c $< -o $@

$(O)/boot/%.S.o: %.S $(CONFIG_H)
	@mkdir -p $(dir $@)
	@echo "  AS [boot] $<"
	$(Q)$(CC) $(LOADER_CFLAGS) -c $< -o $@

$(LOADER_SO): $(LOADER_OBJS) boot/uefi/$(ARCH)/loader.lds
	@echo "  LD      $@"
	$(Q)$(LD) -nostdlib -shared -Bsymbolic -znocombreloc --no-undefined \
		-T boot/uefi/$(ARCH)/loader.lds $(LOADER_OBJS) -o $@

$(LOADER_EFI): $(LOADER_SO)
	@echo "  EFI     $@"
	$(Q)$(OBJCOPY) -j .text -j .reloc -j .data -j .dynamic -j .rela \
		-j .dynsym -j .dynstr -O $(LOADER_EFI_TARGET) --subsystem=10 $< $@

all: $(LOADER_EFI)
