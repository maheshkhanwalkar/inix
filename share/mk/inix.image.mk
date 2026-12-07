#
# Bootable disk image and QEMU targets.
#
ESP_DIR := $(O)/esp
IMAGE   := $(O)/disk.img
ESP_MIB := 64

$(IMAGE): $(EFIBOOT_EFI) $(KERNEL_ELF) $(INITRD) tools/mkimage.sh
	@echo "  IMAGE   $@"
	$(Q)rm -rf $(ESP_DIR)
	$(Q)mkdir -p $(ESP_DIR)/EFI/BOOT $(ESP_DIR)/inix
	$(Q)cp $(EFIBOOT_EFI) $(ESP_DIR)/EFI/BOOT/
	$(Q)cp $(KERNEL_ELF) $(ESP_DIR)/inix/inix
	$(Q)$(if $(INITRD),cp $(INITRD) $(ESP_DIR)/inix/initrd.tar)
	$(Q)tools/mkimage.sh $@ $(ESP_MIB) $(ESP_DIR) $(IMAGE_DATA_ARGS)

.PHONY: image run
image: $(IMAGE)
all: $(IMAGE)

run: $(IMAGE) $(QEMU_DEPS)
	$(QEMU) $(QEMU_FLAGS)
