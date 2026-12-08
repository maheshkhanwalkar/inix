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
EFIBOOT_TARGET     := efi-app-x86_64

# Userland: ordinary static, non-PIE executables.
USER_MD_CFLAGS := -fno-pic -fno-pie -fcf-protection=none

# QEMU: q35 has an AHCI controller on board; OVMF provides UEFI.
OVMF_CODE ?= $(firstword $(wildcard /usr/share/edk2/ovmf/OVMF_CODE.fd \
	/usr/share/OVMF/OVMF_CODE.fd /usr/share/ovmf/OVMF.fd))
OVMF_VARS ?= $(firstword $(wildcard /usr/share/edk2/ovmf/OVMF_VARS.fd \
	/usr/share/OVMF/OVMF_VARS.fd))
QEMU      ?= qemu-system-x86_64
QEMU_SMP  ?= 4
QEMU_MEM  ?= 512M
QEMU_ACCEL ?= $(if $(wildcard /dev/kvm),-enable-kvm -cpu host,-cpu max)
# User mode networking (NAT); add e.g. hostfwd=tcp::8080-:80 to reach the guest.
QEMU_NET  ?= -nic user,model=e1000e
QEMU_FLAGS = -machine q35 $(QEMU_ACCEL) -smp $(QEMU_SMP) -m $(QEMU_MEM) $(QEMU_NET) \
	-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
	-drive if=pflash,format=raw,file=$(O)/OVMF_VARS.fd \
	-drive file=$(IMAGE),format=raw,if=none,id=disk0 \
	-device ide-hd,drive=disk0,bus=ide.0 \
	-serial stdio -no-reboot $(QEMU_EXTRA)

$(O)/OVMF_VARS.fd:
	@mkdir -p $(O)
	cp $(OVMF_VARS) $@
QEMU_DEPS := $(O)/OVMF_VARS.fd
