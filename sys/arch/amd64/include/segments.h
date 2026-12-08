/* Segment selectors and per-CPU descriptor tables. */
#ifndef _MACHINE_SEGMENTS_H_
#define _MACHINE_SEGMENTS_H_

/*
 * The order is dictated by syscall/sysret: user data must directly precede
 * user code, and kernel data must directly follow kernel code.
 */
#define GDT_KERNEL_CODE 0x08
#define GDT_KERNEL_DATA 0x10
#define GDT_USER_DATA   0x18
#define GDT_USER_CODE   0x20
#define GDT_TSS         0x28
#define GDT_ENTRIES     7          /* TSS descriptor takes two slots */

#ifndef _LOCORE
#include <sys/types.h>

#define IOMAP_PORTS 65536

struct tss {
	uint32_t reserved0;
	uint64_t rsp[3];          /* stack for entering ring 0..2 */
	uint64_t reserved1;
	uint64_t ist[7];          /* interrupt stack table */
	uint64_t reserved2;
	uint16_t reserved3;
	uint16_t iomap_base;
	/* I/O permission bitmap (see iomap.c); the CPU wants an all ones byte after it. */
	uint8_t iomap[IOMAP_PORTS / 8 + 1];
} __packed;

/* Interrupt stack table slots. */
#define IST_DOUBLE_FAULT 1
#define IST_NMI          2
#define IST_MACHINE_CHECK 3
#define IST_STACK_SIZE   4096

struct cpu;
void gdt_init_cpu(struct cpu *cpu);
void idt_init(void);
void idt_load(void);
#endif

#endif
