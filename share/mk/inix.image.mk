#
# Bootable disk image and QEMU targets.
#
ESP_DIR  := $(O)/esp
DATA_DIR := $(O)/data
IMAGE    := $(O)/disk.img
ESP_MIB  := $(or $(CONFIG_IMAGE_ESP_MB),64)
DATA_MIB := $(or $(CONFIG_IMAGE_DATA_MB),0)

# The data partition gets share/data and a copy of the source tree.
SRC_DIRS := Kconfig Makefile bin common drivers etc include lib sbin servers share sys tools

$(IMAGE): $(EFIBOOT_EFI) $(KERNEL_ELF) $(INITRD) tools/mkimage.sh $(CONFIG)
	@echo "  IMAGE   $@"
	$(Q)rm -rf $(ESP_DIR) $(DATA_DIR)
	$(Q)mkdir -p $(ESP_DIR)/EFI/BOOT $(ESP_DIR)/inix
	$(Q)cp $(EFIBOOT_EFI) $(ESP_DIR)/EFI/BOOT/
	$(Q)cp $(KERNEL_ELF) $(ESP_DIR)/inix/inix
	$(Q)$(if $(INITRD),cp $(INITRD) $(ESP_DIR)/inix/initrd.tar)
ifneq ($(DATA_MIB),0)
	$(Q)mkdir -p $(DATA_DIR)/src
	$(Q)cp -r share/data/. $(DATA_DIR)/
	$(Q)cp -r $(SRC_DIRS) $(DATA_DIR)/src/
endif
	$(Q)tools/mkimage.sh $@ $(ESP_MIB) $(ESP_DIR) $(DATA_MIB) $(DATA_DIR)

.PHONY: image run
image: $(IMAGE)
all: $(IMAGE)

run: $(IMAGE) $(QEMU_DEPS)
	$(QEMU) $(QEMU_FLAGS)
