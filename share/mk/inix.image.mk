#
# Bootable disk image and QEMU targets.
#
ESP_DIR  := $(O)/esp
DATA_DIR := $(O)/data
IMAGE    := $(O)/disk.img
ESP_MIB  := $(or $(CONFIG_IMAGE_ESP_MB),64)
DATA_MIB := $(or $(CONFIG_IMAGE_DATA_MB),0)
# (Building ports on Inix wants room: LLVM, and the builds in /tmp.)
ifeq ($(CONFIG_IMAGE_PORTS_BUILD),y)
DATA_MIB := $(shell [ $(DATA_MIB) -lt 1024 ] && echo 1024 || echo $(DATA_MIB))
endif

# The data partition gets share/data, a copy of the source tree and the
# directories /etc/rc shows in the root: etc (the initrd's, but writable),
# home (one directory for each user in etc/passwd from uid 1000 up, nobody
# aside), root, tmp and var (var/log for syslogd, var/cron for cron,
# var/run for programs' sockets: wpa_supplicant's),
# and local, with the packages of CONFIG_IMAGE_PORTS installed in it.
# Everything on it is root's except the homes.
SRC_DIRS := Kconfig Makefile bin common drivers etc include lib ports sbin servers share sys tools

$(IMAGE): $(EFIBOOT_EFI) $(KERNEL_ELF) $(INITRD) tools/mkimage.sh $(CONFIG) \
		$(foreach p,$(IMAGE_PORTS),$(call port-stamp,$(p)))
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
	$(Q)mkdir -p $(DATA_DIR)/home $(DATA_DIR)/root $(DATA_DIR)/tmp $(DATA_DIR)/var/log \
		$(DATA_DIR)/var/cron/tabs $(DATA_DIR)/var/run
	$(Q)cp -r $(DESTDIR)/etc $(DATA_DIR)/etc
	$(Q)chmod 600 $(DATA_DIR)/etc/shadow
	$(Q)chmod 440 $(DATA_DIR)/etc/sudoers
	$(Q)chmod 700 $(DATA_DIR)/root
	$(Q)chmod 1777 $(DATA_DIR)/tmp
	$(Q)chmod 700 $(DATA_DIR)/var/cron/tabs
	$(Q)awk -F: '$$3 >= 1000 && $$3 < 65534 { print $$6, $$3 ":" $$4 }' etc/passwd > $(O)/data.owners
	$(Q)while read home owner; do mkdir -p $(DATA_DIR)$$home; done < $(O)/data.owners
ifneq ($(IMAGE_PORTS),)
	$(Q)mkdir -p $(DATA_DIR)/local/bin
	$(Q)DESTBASE=$(abspath $(DATA_DIR))/local $(PORT_SH) install $(IMAGE_PORTS)
endif
endif
	$(Q)tools/mkimage.sh $@ $(ESP_MIB) $(ESP_DIR) $(DATA_MIB) $(DATA_DIR) $(O)/data.owners \
		$(or $(call unquote,$(CONFIG_IMAGE_DATA_FS)),ext4)

# A second disk for the tests, on the machine's other kind of controller
# (QEMU_TEST_DEVICES): a FAT partition of its own, with a file on it.
TEST_DISK := $(O)/test-disk.img
$(TEST_DISK): tools/mkimage.sh
	@echo "  IMAGE   $@"
	$(Q)mkdir -p $(O)/test-disk
	$(Q)echo "the test disk" > $(O)/test-disk/hello.txt
	$(Q)tools/mkimage.sh $@ 33 $(O)/test-disk

# And a third, on USB behind a hub (the tests plug a keyboard and a
# mouse in as well, from QEMU's monitor).
USB_TEST_DISK := $(O)/usb-disk.img
$(USB_TEST_DISK): tools/mkimage.sh
	@echo "  IMAGE   $@"
	$(Q)mkdir -p $(O)/usb-disk
	$(Q)echo "the USB disk" > $(O)/usb-disk/hello.txt
	$(Q)tools/mkimage.sh $@ 33 $(O)/usb-disk
QEMU_USB_TEST_DEVICES := -device qemu-xhci,id=xhci -device usb-hub,bus=xhci.0,port=1 \
	-drive file=$(USB_TEST_DISK),format=raw,if=none,id=usbdisk \
	-device usb-storage,bus=xhci.0,port=1.1,drive=usbdisk

# A virtio GPU, beside the firmware's display, for drmtest and the
# console: its window the size the test expects, and a VNC server
# showing it, whose client resizes it.  With the host's 3D (a render
# node, QEMU_GL_RENDERNODE; empty: none), it is virtio-gpu-gl, its 3D
# drawn by the host's GPU (egl-headless), and the cases that need it
# (tagged gl) run.
QEMU_GL_RENDERNODE ?= $(firstword $(wildcard /dev/dri/renderD128))
QEMU_GPU_TEST_DEVICES = -device virtio-gpu$(if $(QEMU_GL_RENDERNODE),-gl)-pci,id=gpu,xres=1024,yres=768 \
	-vnc unix:$(O)/test.vnc,display=gpu
comma := ,
QEMU_TEST_DISPLAY = $(if $(QEMU_GL_RENDERNODE),-display egl-headless$(comma)rendernode=$(QEMU_GL_RENDERNODE),-display none)
TEST_FEATURES = $(if $(QEMU_GL_RENDERNODE),gl)

.PHONY: image run test
image: $(IMAGE)
all: $(IMAGE)

run: $(IMAGE) $(QEMU_DEPS)
	$(QEMU) $(QEMU_FLAGS)

# Boot without a display and run tools/test/cases on the console; the
# disk image is left as it was (-snapshot).  The console output is in
# $(O)/test.log.  A restart (a crash, say) ends QEMU, as powering off does.
# CASES chooses another file of cases.
# The tests' TLS certificates (fetch's HTTPS), made with the host's
# openssl once for every configuration, as the distfiles are kept: runs
# side by side serve the same port.  Their keys stay out of the tree.
TEST_TLS ?= build/test-tls
$(TEST_TLS)/server.pem: tools/test/mkcerts.sh
	@echo "  GEN     $(TEST_TLS)"
	$(Q)mkdir -p $(dir $(TEST_TLS)) && sh tools/test/mkcerts.sh $(TEST_TLS)

CASES ?= tools/test/cases
test: $(IMAGE) $(TEST_DISK) $(USB_TEST_DISK) $(QEMU_DEPS) $(TEST_TLS)/server.pem
	$(Q)python3 tools/test/run.py --log $(O)/test.log --monitor $(O)/test.monitor \
		--vnc $(O)/test.vnc --machine $(MACHINE) \
		--distfiles $(abspath $(PORTS_DISTDIR)) --tls $(abspath $(TEST_TLS)) \
		$(foreach f,$(TEST_FEATURES),--feature $(f)) \
		$(CASES) -- $(QEMU) $(QEMU_FLAGS) $(QEMU_TEST_DEVICES) $(QEMU_USB_TEST_DEVICES) \
		$(QEMU_GPU_TEST_DEVICES) $(QEMU_TEST_DISPLAY) \
		-snapshot -no-reboot
