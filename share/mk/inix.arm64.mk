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

# QEMU: virt with a GICv2 (and its v2m frame for MSI), EDK2's UEFI, and an
# AHCI controller for the disk.  The host is not arm64, so it is emulated:
# slower than amd64 with KVM.  EDK2's virt firmware has no AHCI driver,
# so it boots from a copy of the EFI system partition on a virtio disk
# (read only, made by QEMU from $(ESP_DIR)); Inix has no virtio driver,
# and uses the disk on the AHCI controller, the same partition included.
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
QEMU_TEST_DEVICES ?=
QEMU_FLAGS = -machine virt,gic-version=2 $(QEMU_CPU) -smp $(QEMU_SMP) -m $(QEMU_MEM) \
	$(QEMU_NET) -device ramfb \
	-drive if=pflash,format=raw,readonly=on,file=$(AAVMF_CODE) \
	-drive if=pflash,format=raw,file=$(O)/AAVMF_VARS.fd \
	-drive file=$(IMAGE),format=raw,if=none,id=disk0 \
	-device ahci,id=ahci -device ide-hd,drive=disk0,bus=ahci.0 \
	-drive file=fat:$(ESP_DIR),format=raw,if=virtio,readonly=on \
	-serial stdio $(QEMU_EXTRA)

$(O)/AAVMF_VARS.fd:
	@mkdir -p $(O)
	cp $(AAVMF_VARS) $@
QEMU_DEPS := $(O)/AAVMF_VARS.fd
