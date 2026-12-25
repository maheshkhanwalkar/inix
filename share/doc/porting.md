# Porting to another machine

Inix runs on amd64 and arm64 (`sys/arch/arm64`: UEFI, ACPI, a GICv2,
the generic timer, PSCI), and the machine-dependent code is kept apart:

- the kernel's machine-independent half is portable C;
- so is all of the userland: the servers, drivers aside, know nothing
  of the machine.

## What a new machine needs

The machine-dependent code sits behind:

- `sys/sys/machdep.h`: what the kernel's machine-independent half
  calls;
- `sys/vm/pmap.h`: page tables;
- the `<machine/...>` headers in `sys/arch/<machine>/include`.

A port provides:

- **`sys/arch/<machine>/include/`**:
  - the trap frame and its accessors (`frame.h`);
  - CPU primitives (`cpufunc.h`);
  - page table definitions and the address space layout (`pmap.h`,
    `vmparam.h`);
  - the user system call and IPC stubs (`syscall.h`, `ipc.h`), which
    say how arguments and the message words travel in registers.
- **`sys/arch/<machine>/<machine>/`**:
  - early start-up;
  - traps and the system call entry;
  - context switching (`cpu_switchto`);
  - signal frames (`cpu_sendsig`, `cpu_sigreturn`);
  - the interrupt controllers and the timer;
  - page tables (the pmap);
  - bringing up the other CPUs.
- **`sys/arch/<machine>/stand/efiboot/`**: the loader's entry point,
  its self-relocation, and the jump into the kernel (page tables
  first).
- **`lib/csu/<machine>/`**: `crt0` and the link script for programs.
- **`lib/libc/arch/<machine>/`**: how musl's system calls reach
  `__syscall_dispatch` (`syscall_arch.h`).  The rest comes from musl's
  own `arch/<machine>`, plus any replacements in
  `lib/libc/musl/*/<machine>/`.
- **`share/mk/inix.<machine>.mk`**: compiler flags, and how to run
  QEMU.
- **A Kconfig choice** for the architecture (`Kconfig`).

## Things to watch

- **The direct map.**  The kernel reaches physical memory through a
  mapping of all of it (`HHDM_BASE`).  A machine with a smaller virtual
  address space needs another scheme.
- **The devices init hands out.**  `cpu_bootinfo()` tells init (by
  `SYS_bootinfo`) where the serial console is (a 16550 at ports, or a
  PL011 in memory) and the PCI configuration space (ports, or ECAM from
  ACPI's MCFG); the console and pci servers go by the resources init
  gives them.
- **I/O ports** are amd64's.  On a machine without them,
  `ioport_enable` and the `DEVRES_PORT` resources simply aren't used.
- **Interrupts** reach drivers as notifications: lines by the machine's
  own numbers (ISA's, or the GIC's), below `DEVRES_IRQ_MSI`, and MSI
  through `irq_bind_msi`.  The kernel's interrupt code is the part to
  rewrite.  The kernel has no interrupt acknowledgement for drivers, so
  arm64 configures device lines edge-triggered.
- **TLB shootdown.**  amd64 sends IPIs; arm64's TLB instructions reach
  every CPU themselves, so its `pmap_update` and
  `cpu_send_tlb_shootdown` do nothing.
- **The Linux ABI.**  Signals, futexes and `clone` follow Linux's
  per-machine conventions so that musl fits unchanged.  Match Linux's
  definitions for the new machine (the signal frame, `sigaction`'s
  layout) and musl's `arch/<machine>` will work as it is.
- **UEFI.**  The loader assumes UEFI firmware and its PE/COFF
  executables.  Where objcopy cannot write the machine's PE files (LLVM's,
  for arm64), the loader carries its own PE header and is copied out
  flat (`sys/arch/arm64/stand/efiboot/start.S`).
- **The toolchain.**  arm64 builds with Clang and LLVM's tools, whose
  support routines (128-bit `long double`, ...) come from
  `contrib/compiler-rt`.  Linker scripts should name every output
  section: lld places orphans differently from GNU ld.
