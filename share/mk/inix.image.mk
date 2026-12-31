#
# Bootable disk image and QEMU targets.
#
ESP_DIR  := $(O)/esp
ROOT_DIR := $(O)/root
IMAGE    := $(O)/disk.img
ESP_MIB  := $(or $(CONFIG_IMAGE_ESP_MB),64)
ROOT_MIB := $(or $(CONFIG_IMAGE_ROOT_MB),256)
# (Building ports on Inix wants room: LLVM, and the builds in /tmp.)
ifeq ($(CONFIG_IMAGE_PORTS_BUILD),y)
ROOT_MIB := $(shell [ $(ROOT_MIB) -lt 1024 ] && echo 1024 || echo $(ROOT_MIB))
endif

# The ESP (/boot) gets the loader, the kernel and the initrd (the few
# programs that reach the root: inix.user.mk).  The root partition gets
# the whole system (DESTDIR: the initrd's programs too, for upgrading
# them in place), a copy of the source tree in /src, a home for each
# user in etc/passwd but root (and nobody, whose home is /), var/log for
# syslogd, var/cron for cron, var/crash for cores (coredumpd), var/run
# for programs' sockets
# (wpa_supplicant's), and in /local the packages of CONFIG_IMAGE_PORTS.
# Everything on it is root's except the homes.  var/db/sysupgrade has
# what sysupgrade(8) wants of the release installed: its version, its
# files and its /etc, as they came.
SRC_DIRS := Kconfig Makefile bin common drivers etc include lib ports sbin servers share sys tools
INIX_VERSION := $(shell sed -n 's/^\#define INIX_VERSION "\(.*\)"/\1/p' sys/sys/version.h)
# The directories of DESTDIR that are the system's, which sysupgrade
# replaces (and etc, which it merges).
BASE_DIRS := bin lib sbin share tests

$(IMAGE): $(EFIBOOT_EFI) $(KERNEL_ELF) $(INITRD) tools/mkimage.sh $(CONFIG) \
		$(foreach p,$(IMAGE_PORTS),$(call port-stamp,$(p)))
	@echo "  IMAGE   $@"
	$(Q)rm -rf $(ESP_DIR) $(ROOT_DIR)
	$(Q)mkdir -p $(ESP_DIR)/EFI/BOOT $(ESP_DIR)/inix
	$(Q)cp $(EFIBOOT_EFI) $(ESP_DIR)/EFI/BOOT/
	$(Q)cp $(KERNEL_ELF) $(ESP_DIR)/inix/inix
	$(Q)$(if $(INITRD),cp $(INITRD) $(ESP_DIR)/inix/initrd.tar)
	$(Q)cp -a $(DESTDIR) $(ROOT_DIR)
	$(Q)mkdir -p $(ROOT_DIR)/src $(ROOT_DIR)/var/log $(ROOT_DIR)/var/cron/tabs \
		$(ROOT_DIR)/var/run $(ROOT_DIR)/var/crash
	$(Q)cp -r $(SRC_DIRS) $(ROOT_DIR)/src/
	$(Q)mkdir -p $(ROOT_DIR)/var/db/sysupgrade
	$(Q)cp -a $(DESTDIR)/etc $(ROOT_DIR)/var/db/sysupgrade/etc
	$(Q)(cd $(DESTDIR) && find $(BASE_DIRS) ! -type d | LC_ALL=C sort) \
		> $(ROOT_DIR)/var/db/sysupgrade/base.list
	$(Q)echo $(INIX_VERSION) > $(ROOT_DIR)/var/db/sysupgrade/version
	$(Q)chmod 700 $(ROOT_DIR)/root
	$(Q)chmod 1777 $(ROOT_DIR)/tmp
	$(Q)chmod 700 $(ROOT_DIR)/var/cron/tabs
	$(Q)awk -F: '$$3 > 0 && $$3 < 65534 { print $$6, $$3 ":" $$4 }' etc/passwd > $(O)/root.owners
	$(Q)while read home owner; do mkdir -p $(ROOT_DIR)$$home; done < $(O)/root.owners
ifneq ($(IMAGE_PORTS),)
	$(Q)mkdir -p $(ROOT_DIR)/local/bin
	$(Q)DESTBASE=$(abspath $(ROOT_DIR))/local $(PORT_SH) install $(IMAGE_PORTS)
endif
	$(Q)tools/mkimage.sh $@ $(ESP_MIB) $(ESP_DIR) $(ROOT_MIB) $(ROOT_DIR) $(O)/root.owners \
		$(or $(call unquote,$(CONFIG_IMAGE_ROOT_FS)),ext4)

# A second disk for the tests, on the machine's other kind of controller
# (QEMU_TEST_DEVICES): a FAT partition of its own, with a file on it,
# and room after it to install the system on (installtest).
TEST_DISK := $(O)/test-disk.img
$(TEST_DISK): tools/mkimage.sh
	@echo "  IMAGE   $@"
	$(Q)mkdir -p $(O)/test-disk
	$(Q)echo "the test disk" > $(O)/test-disk/hello.txt
	$(Q)DISK_MIB=1024 tools/mkimage.sh $@ 33 $(O)/test-disk

# And a directory of the host's, shared (QEMU's -virtfs, mount -t 9p):
# made afresh for each run, since the tests write in it.
TEST_SHARE := $(O)/test-share
QEMU_SHARE_TEST_DEVICES = -virtfs local,path=$(abspath $(TEST_SHARE)),mount_tag=share,security_model=none,id=share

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

# A sound card (HD Audio, with QEMU's output-only codec), playing into
# a file the tests read (@ audio).
TEST_WAV := $(O)/test.wav
QEMU_AUDIO_TEST_DEVICES = -audiodev wav,id=snd,path=$(abspath $(TEST_WAV)) \
	-device intel-hda,id=hda -device hda-output,audiodev=snd

QEMU_TEST_DISPLAY = $(if $(QEMU_GL_RENDERNODE),-display egl-headless$(comma)rendernode=$(QEMU_GL_RENDERNODE),-display none)
TEST_FEATURES = $(if $(QEMU_GL_RENDERNODE),gl)

# A release's sets, for sysupgrade(8): base.tgz (the system's files
# and /etc), boot.tgz (the ESP's), sysroot.tgz (devel/sysroot's
# package: the C library and headers that building on Inix uses, made
# with the SDK), VERSION, and SHA256 of the sets.  (The sysroot is
# packaged again each time: its name has the version in it, which the
# port's stamp does not follow.)
DIST_DIR := $(O)/dist
DIST_TAR := tar --owner=0 --group=0 --numeric-owner --format=pax --sort=name
DIST_SETS := base.tgz boot.tgz sysroot.tgz
.PHONY: dist
dist: $(IMAGE) $(SDK_FILES)
	$(Q)$(PORT_SH) -f package devel/sysroot
	@echo "  DIST    $(DIST_DIR)"
	$(Q)rm -rf $(DIST_DIR) && mkdir -p $(DIST_DIR)
	$(Q)(cd $(DESTDIR) && $(DIST_TAR) -cf - $(BASE_DIRS) etc) | gzip -9n > $(DIST_DIR)/base.tgz
	$(Q)(cd $(ESP_DIR) && $(DIST_TAR) -cf - EFI inix) | gzip -9n > $(DIST_DIR)/boot.tgz
	$(Q)cp $(PORTS_PKGDIR)/inix-sysroot-$(INIX_VERSION).tgz $(DIST_DIR)/sysroot.tgz
	$(Q)echo $(INIX_VERSION) > $(DIST_DIR)/VERSION
	$(Q)cd $(DIST_DIR) && for f in $(DIST_SETS); do \
		echo "SHA256 ($$f) = $$(sha256sum $$f | cut -d ' ' -f 1)"; done > SHA256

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
	$(Q)rm -rf $(TEST_SHARE) && mkdir -p $(TEST_SHARE)/dir && echo "the host's" > $(TEST_SHARE)/hello.txt
	$(Q)python3 tools/test/run.py --log $(O)/test.log --monitor $(O)/test.monitor \
		--vnc $(O)/test.vnc --wav $(TEST_WAV) --machine $(MACHINE) \
		--distfiles $(abspath $(PORTS_DISTDIR)) --tls $(abspath $(TEST_TLS)) \
		$(foreach f,$(TEST_FEATURES),--feature $(f)) \
		$(CASES) -- $(QEMU) $(QEMU_FLAGS) $(QEMU_TEST_DEVICES) $(QEMU_USB_TEST_DEVICES) \
		$(QEMU_GPU_TEST_DEVICES) $(QEMU_SHARE_TEST_DEVICES) $(QEMU_AUDIO_TEST_DEVICES) \
		$(QEMU_TEST_DISPLAY) \
		-snapshot -no-reboot
