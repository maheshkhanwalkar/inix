# Chapter 22. Porting Inix to Another Machine

## 22.1. Synopsis

Inix runs on amd64 and on arm64 (`sys/arch/arm64`: UEFI, ACPI, a
GICv2 with a v2m frame for MSI, the generic timer, PSCI), and its
machine-dependent code is kept apart.  The kernel's machine-independent
half is portable C, and so is the whole userland: no server, drivers
aside, knows what machine it runs on.  This chapter describes what a
port to a new machine provides, and the pitfalls the arm64 port met.

After reading this chapter, you will know:

- the interfaces the machine-dependent code sits behind;
- the files a port provides, kernel and userland;
- the assumptions that are hardest to carry to a new machine.

The arm64 port, about 2,800 lines, is the model to follow: it was
written against the same interfaces, after amd64.

## 22.2. The interfaces

The machine-dependent code sits behind three interfaces:

- **`sys/sys/machdep.h`**: what the kernel's machine-independent half
  calls (start-up, the CPU's devices, context switching, signal
  frames, the hardware clock, restarting);
- **`sys/vm/pmap.h`**: page tables;
- **the `<machine/...>` headers** in `sys/arch/<machine>/include`.

## 22.3. What a port provides

**`sys/arch/<machine>/include/`**:

- the trap frame and its accessors (`frame.h`);
- CPU primitives (`cpufunc.h`);
- page table definitions and the address space layout (`pmap.h`,
  `vmparam.h`);
- the user system call and IPC stubs (`syscall.h`, `ipc.h`), which say
  how arguments and the message words travel in registers.

**`sys/arch/<machine>/<machine>/`**:

- early start-up;
- traps and the system call entry;
- context switching (`cpu_switchto`);
- signal frames (`cpu_sendsig`, `cpu_sigreturn`);
- the interrupt controllers and the timer;
- page tables (the pmap), and ASIDs or PCIDs if the machine has them;
- bringing up the other CPUs;
- the IOMMU, if the machine has one the kernel should drive.

**`sys/arch/<machine>/stand/efiboot/`**: the loader's entry point, its
self-relocation, and the jump into the kernel, page tables first.

**Userland:**

- `lib/csu/<machine>/`: `crt0` and the link script for programs;
- `lib/libc/arch/<machine>/`: how musl's system calls reach
  `__syscall_dispatch` (`syscall_arch.h`).  The rest comes from musl's
  own `arch/<arch>`, plus any replacements in
  `lib/libc/musl/*/<arch>/` (`process/<arch>/vfork.S`, for one), where
  `<arch>` is musl's name for the machine (`x86_64`, `aarch64`);
- `share/mk/inix.<machine>.mk`: compiler flags, and how to run QEMU;
- a Kconfig choice for the architecture (`Kconfig`), and a
  `sys/arch/<machine>/conf/defconfig`;
- `ports/Mk/port.sh` and `share/mk/inix.sdk.mk`: the machine's name
  and target triple, for ports and the SDK.

## 22.4. Things to watch

- **The direct map.**  The kernel reaches physical memory through a
  mapping of all of it (`HHDM_BASE`).  A machine with a smaller virtual
  address space needs another scheme, and much of `sys/vm` would
  change.
- **The devices init hands out.**  `cpu_bootinfo()` tells init (by
  `SYS_bootinfo`) where the serial console is (a 16550 at ports, or a
  PL011 in memory) and the PCI configuration space (ports, or ECAM from
  ACPI's MCFG).  The console and pci servers go by the resources init
  gives them, so a new kind of serial port needs a few lines in the
  console, and nothing else.
- **I/O ports** are amd64's.  On a machine without them,
  `ioport_enable` and the `DEVRES_PORT` resources are simply not used.
- **Interrupts** reach drivers as notifications: lines by the machine's
  own numbers (ISA's, or the GIC's), below `DEVRES_IRQ_MSI`, and MSI
  through `irq_bind_msi`.  The kernel's interrupt code is the part to
  rewrite.  The kernel has no interrupt acknowledgement for drivers, so
  arm64 configures device lines edge-triggered; a level-triggered line
  would need the kernel to mask it until the driver says it is done.
- **TLB shootdown.**  amd64 sends IPIs; arm64's broadcast TLB
  instructions reach every CPU themselves, so its `pmap_update` and
  `cpu_send_tlb_shootdown` do nothing.
- **The Linux ABI.**  Signals, futexes and `clone` follow Linux's
  per-machine conventions so that musl fits unchanged.  Match Linux's
  definitions for the new machine (the signal frame, `sigaction`'s
  layout) and musl's `arch/<machine>` will work as it is.
- **UEFI.**  The loader assumes UEFI firmware and its PE/COFF
  executables.  Where objcopy cannot write the machine's PE files
  (LLVM's, for arm64), the loader carries its own PE header and is
  copied out flat (`sys/arch/arm64/stand/efiboot/start.S`).  A machine
  without UEFI (a Raspberry Pi's own firmware, say) needs a loader of
  its own and a device tree instead of ACPI.
- **The toolchain.**  arm64 builds with Clang and LLVM's tools, whose
  support routines (128-bit `long double`, ...) come from
  `contrib/compiler-rt`.  Linker scripts should name every output
  section: lld places orphans differently from GNU ld.
- **Drivers.**  Drivers that use only libpci and DMA memory are
  portable; the arm64 port runs the same NVMe, e1000 and xHCI drivers
  as amd64.  The PS/2 driver and the IOMMU drivers are amd64's.

## 22.5. Testing a port

Bring the port up in QEMU first, with the serial console, and use the
integration tests as the measure of done: `make test` for the new
machine should pass every case not marked for another machine.  Cases
that cannot apply (the PS/2 keyboard) are marked with the machines they
are for (Chapter 21, Section 21.5.2).
