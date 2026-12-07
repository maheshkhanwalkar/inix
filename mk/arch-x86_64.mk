#
# x86_64 specific build settings.  Porting to a new architecture starts
# with a copy of this file.
#

# Kernel: no red zone (interrupts use the stack), no SSE (no FPU state to
# save on kernel entry), linked in the top 2 GiB (-mcmodel=kernel).
KERNEL_ARCH_CFLAGS := -mcmodel=kernel -mno-red-zone -mgeneral-regs-only \
	-fno-pic -fno-pie -fno-asynchronous-unwind-tables -fcf-protection=none \
	-fno-omit-frame-pointer

# Loader: position independent, called with interrupts possibly enabled.
LOADER_ARCH_CFLAGS := -fpic -fvisibility=hidden -mno-red-zone -mgeneral-regs-only \
	-fno-asynchronous-unwind-tables -fcf-protection=none
LOADER_ARCH_SRCS   := start.S reloc.c paging.c
LOADER_EFI_NAME    := BOOTX64.EFI
LOADER_EFI_TARGET  := efi-app-x86_64

# Userland: ordinary static, non-PIE executables.
USER_ARCH_CFLAGS := -fno-pic -fno-pie -fcf-protection=none

# QEMU: q35 has an AHCI controller on board; OVMF provides UEFI.
OVMF_CODE ?= $(firstword $(wildcard /usr/share/edk2/ovmf/OVMF_CODE.fd \
	/usr/share/OVMF/OVMF_CODE.fd /usr/share/ovmf/OVMF.fd))
OVMF_VARS ?= $(firstword $(wildcard /usr/share/edk2/ovmf/OVMF_VARS.fd \
	/usr/share/OVMF/OVMF_VARS.fd))
QEMU      ?= qemu-system-x86_64
QEMU_SMP  ?= 4
QEMU_MEM  ?= 512M
QEMU_ACCEL ?= $(if $(wildcard /dev/kvm),-enable-kvm -cpu host,-cpu max)
QEMU_FLAGS = -machine q35 $(QEMU_ACCEL) -smp $(QEMU_SMP) -m $(QEMU_MEM) \
	-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
	-drive if=pflash,format=raw,file=$(O)/OVMF_VARS.fd \
	-drive file=$(IMAGE),format=raw,if=none,id=disk0 \
	-device ide-hd,drive=disk0,bus=ide.0 \
	-serial stdio -no-reboot $(QEMU_EXTRA)

$(O)/OVMF_VARS.fd:
	@mkdir -p $(O)
	cp $(OVMF_VARS) $@
QEMU_DEPS := $(O)/OVMF_VARS.fd
