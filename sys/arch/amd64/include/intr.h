/* amd64 interrupt vectors and controller interfaces. */
#ifndef _MACHINE_INTR_H_
#define _MACHINE_INTR_H_

#include <sys/types.h>

/*
 * Vector map:
 *     0 -  31   CPU exceptions
 *    32 -  47   legacy 8259 PIC (remapped here and masked)
 *    48 - 239   device interrupts, allocated on demand
 *   240 - 254   local timer and inter-processor interrupts
 *   255         spurious interrupt
 */
#define VEC_PIC_BASE    32
#define VEC_DEVICE_MIN  48
#define VEC_DEVICE_MAX  239
#define VEC_TIMER       240
#define VEC_IPI_RESCHED 241
#define VEC_IPI_TLB     242
#define VEC_IPI_HALT    243

struct trap_frame;
void intr_dispatch(struct trap_frame *f);
bool intr_dispatch_nolock(struct trap_frame *f);
void intr_init(void);
void intr_set_handler(int vec, void (*fn)(void *), void *arg);

/* Local APIC (lapic.c). */
extern paddr_t lapic_phys;
void lapic_init(void);              /* per CPU */
uint32_t lapic_id(void);
void lapic_eoi(void);
void lapic_send_ipi(uint32_t apic_id, uint8_t vector);
void lapic_send_init(uint32_t apic_id);
void lapic_send_startup(uint32_t apic_id, uint8_t page);
void lapic_timer_start(uint32_t ticks_per_hz);
void lapic_timer_oneshot_max(void);
uint32_t lapic_timer_current(void);

/* I/O APIC (ioapic.c). */
void ioapic_add(uint8_t id, paddr_t addr, uint32_t gsi_base);
void ioapic_add_override(uint8_t isa_irq, uint32_t gsi, uint16_t flags);
int ioapic_route_isa(int isa_irq, uint8_t vector, uint32_t dest_apic);
void ioapic_mask_isa(int isa_irq);

/* Clock calibration (clock.c). */
void clock_init(void);
void clock_init_cpu(void);

/* MADT parsing (acpi_madt.c). */
void madt_init(void);

#endif
