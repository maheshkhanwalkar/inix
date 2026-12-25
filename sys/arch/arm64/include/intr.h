/* arm64 interrupts: the GIC (v2, with the v2m frame for MSI). */
#ifndef _MACHINE_INTR_H_
#define _MACHINE_INTR_H_

#include <sys/types.h>

/*
 * Interrupt ids (the GIC's):
 *     0 -   15   software generated (IPIs between CPUs)
 *    16 -   31   private to each CPU (the timer)
 *    32 - 1019   shared: devices' lines, and MSI through the v2m frame
 */
#define IPI_RESCHED     0
#define IPI_HALT        1
#define GIC_MAX_IRQS    1020

struct trap_frame;
void intr_dispatch(struct trap_frame *f);
void intr_init(void);
void intr_set_handler(int irq, void (*fn)(void *), void *arg);

/* The GIC (gic.c). */
void gic_init(void);                    /* the distributor, once */
void gic_init_cpu(void);                /* this CPU's interface */
int gic_ack(void);                      /* the interrupt to handle; >= 1020: none */
void gic_eoi(int iar);
void gic_enable(int irq, bool edge);
void gic_disable(int irq);
void gic_send_sgi(uint32_t target_mask, int sgi);
bool gic_msi(int *first, int *count, uint64_t *doorbell);

/* From ACPI's MADT (acpi_madt.c). */
extern paddr_t gicd_phys, gicc_phys, gicv2m_phys;
void madt_init(void);

/* The generic timer (clock.c). */
void clock_init(void);
void clock_init_cpu(void);

#endif
