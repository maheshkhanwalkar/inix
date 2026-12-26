#
# amd64 (x86-64) build settings.  Porting to a new machine starts with a
# copy of this file and of sys/arch/amd64.
#
MACHINE_ARCH := x86_64

# Kernel: no red zone (interrupts use the stack), no SSE (no FPU state to
# save on kernel entry), linked in the top 2 GiB (-mcmodel=kernel).
KERNEL_MD_CFLAGS := -mcmodel=kernel -mno-red-zone -mgeneral-regs-only \
	-fno-pic -fno-pie -fno-asynchronous-unwind-tables -fcf-protection=none \
	-fno-omit-frame-pointer

# Loader: position independent, called with interrupts possibly enabled.
EFIBOOT_MD_CFLAGS := -fpic -fvisibility=hidden -mno-red-zone -mgeneral-regs-only \
	-fno-asynchronous-unwind-tables -fcf-protection=none
EFIBOOT_MD_SRCS    := start.S reloc.c exec.c
EFIBOOT_NAME       := BOOTX64.EFI
EFIBOOT_OBJCOPY_FLAGS := -j .text -j .reloc -j .data -j .dynamic -j .rela \
	-j .dynsym -j .dynstr -O efi-app-x86_64 --subsystem=10

# Userland: ordinary static, non-PIE executables.
USER_MD_CFLAGS := -fno-pic -fno-pie -fcf-protection=none

# QEMU: q35 has an AHCI controller on board; OVMF provides UEFI.
OVMF_CODE ?= $(firstword $(wildcard /usr/share/edk2/ovmf/OVMF_CODE.fd \
	/usr/share/OVMF/OVMF_CODE.fd /usr/share/ovmf/OVMF.fd))
OVMF_VARS ?= $(firstword $(wildcard /usr/share/edk2/ovmf/OVMF_VARS.fd \
	/usr/share/OVMF/OVMF_VARS.fd))
QEMU      ?= qemu-system-x86_64
QEMU_SMP  ?= 4
QEMU_MEM  ?= 8G
QEMU_ACCEL ?= $(if $(wildcard /dev/kvm),-enable-kvm -cpu host,-cpu max)
# User mode networking (NAT); add e.g. hostfwd=tcp::8080-:80 to reach the guest.
QEMU_NET  ?= -nic user,model=e1000e
# The IOMMU confining devices' DMA: amd (AMD-Vi), intel (VT-d) or none.
# It must come before the devices it translates for.  (AMD's translates
# QEMU's own devices only with dma-remap=on.)
IOMMU     ?= amd
QEMU_IOMMU_amd   := -device amd-iommu,dma-remap=on
QEMU_IOMMU_intel := -device intel-iommu
QEMU_IOMMU_none  :=
ifeq ($(origin QEMU_IOMMU_$(IOMMU)),undefined)
$(error IOMMU must be amd, intel or none)
endif
# The tests get edu, QEMU's teaching device, whose DMA engine they aim
# (iommutest), and their disk (TEST_DISK) on NVMe.
QEMU_TEST_DEVICES ?= -device edu,dma_mask=0xffffffffffff \
	-drive file=$(TEST_DISK),format=raw,if=none,id=disk1 \
	-device nvme,serial=inix1,drive=disk1
# The disk the machine boots from: sata, or usb (a USB stick, on an xHCI
# controller of its own).
BOOT_DISK ?= sata
QEMU_BOOT_sata := -device ide-hd,drive=disk0,bus=ide.0,bootindex=0
QEMU_BOOT_usb  := -device qemu-xhci,id=bootxhci \
	-device usb-storage,bus=bootxhci.0,drive=disk0,bootindex=0
ifeq ($(origin QEMU_BOOT_$(BOOT_DISK)),undefined)
$(error BOOT_DISK must be sata or usb)
endif
QEMU_FLAGS = -machine q35 $(QEMU_IOMMU_$(IOMMU)) $(QEMU_ACCEL) -smp $(QEMU_SMP) \
	-m $(QEMU_MEM) $(QEMU_NET) \
	-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
	-drive if=pflash,format=raw,file=$(O)/OVMF_VARS.fd \
	-drive file=$(IMAGE),format=raw,if=none,id=disk0 $(QEMU_BOOT_$(BOOT_DISK)) \
	-serial stdio $(QEMU_EXTRA)

$(O)/OVMF_VARS.fd:
	@mkdir -p $(O)
	cp $(OVMF_VARS) $@
QEMU_DEPS := $(O)/OVMF_VARS.fd
