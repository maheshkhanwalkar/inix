#
# arm64 (AArch64) build settings: machines with UEFI and ACPI, such as
# QEMU's virt, built with Clang and LLVM's tools.
#
MACHINE_ARCH := aarch64

# Kernel: no FP/SIMD registers (no state to save on kernel entry), linked
# in the top 2 GiB (the small code model reaches it with adrp: 4 GiB).
KERNEL_MD_CFLAGS := -mgeneral-regs-only -mcmodel=small -fno-pic -fno-pie \
	-fno-asynchronous-unwind-tables -fno-omit-frame-pointer -mno-outline-atomics

# Loader: position independent; llvm-objcopy cannot write an arm64 PE
# file, so the loader has its own PE header and is copied out flat.
EFIBOOT_MD_CFLAGS := -fpic -fvisibility=hidden -mgeneral-regs-only \
	-fno-asynchronous-unwind-tables -mno-outline-atomics
EFIBOOT_MD_SRCS    := start.S reloc.c exec.c
EFIBOOT_NAME       := BOOTAA64.EFI
EFIBOOT_OBJCOPY_FLAGS := -O binary

# Userland: ordinary static, non-PIE executables.
USER_MD_CFLAGS := -fno-pic -fno-pie -mno-outline-atomics

# QEMU: virt with a GICv2 (and its v2m frame for MSI), EDK2's UEFI, and
# the disk on NVMe (EDK2's virt firmware has no AHCI driver).  The host
# is not arm64, so it is emulated: slower than amd64 with KVM.
AAVMF_CODE ?= $(firstword $(wildcard /usr/share/edk2/aarch64/QEMU_EFI-silent-pflash.raw \
	/usr/share/edk2/aarch64/QEMU_EFI-pflash.raw \
	/usr/share/AAVMF/AAVMF_CODE.fd /usr/share/qemu-efi-aarch64/QEMU_EFI.fd))
AAVMF_VARS ?= $(firstword $(wildcard /usr/share/edk2/aarch64/vars-template-pflash.raw \
	/usr/share/AAVMF/AAVMF_VARS.fd))
QEMU      ?= qemu-system-aarch64
QEMU_SMP  ?= 4
QEMU_MEM  ?= 4G
QEMU_CPU  ?= -cpu max,sve=off,pauth=off
QEMU_NET  ?= -nic user,model=e1000e
# The tests also get their disk (TEST_DISK) on AHCI.
QEMU_TEST_DEVICES ?= -drive file=$(TEST_DISK),format=raw,if=none,id=disk1 \
	-device ahci,id=ahci -device ide-hd,drive=disk1,bus=ahci.0
# The disk the machine boots from: nvme, or usb (a USB stick, on an xHCI
# controller of its own).
BOOT_DISK ?= nvme
QEMU_BOOT_nvme := -device nvme,serial=inix0,drive=disk0,bootindex=0
QEMU_BOOT_usb  := -device qemu-xhci,id=bootxhci \
	-device usb-storage,bus=bootxhci.0,drive=disk0,bootindex=0
ifeq ($(origin QEMU_BOOT_$(BOOT_DISK)),undefined)
$(error BOOT_DISK must be nvme or usb)
endif
QEMU_FLAGS = -machine virt,gic-version=2 $(QEMU_CPU) -smp $(QEMU_SMP) -m $(QEMU_MEM) \
	$(QEMU_NET) -device ramfb \
	-drive if=pflash,format=raw,readonly=on,file=$(AAVMF_CODE) \
	-drive if=pflash,format=raw,file=$(O)/AAVMF_VARS.fd \
	-drive file=$(IMAGE),format=raw,if=none,id=disk0 $(QEMU_BOOT_$(BOOT_DISK)) \
	-serial stdio $(QEMU_EXTRA)

$(O)/AAVMF_VARS.fd:
	@mkdir -p $(O)
	cp $(AAVMF_VARS) $@
QEMU_DEPS := $(O)/AAVMF_VARS.fd
