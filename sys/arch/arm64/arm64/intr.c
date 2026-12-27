/*
 * Interrupt dispatch, and the interrupts handed out to drivers: lines
 * (by their GIC id, which the firmware's tables give) and MSI.
 */
#include <sys/cpu.h>
#include <sys/errno.h>
#include <sys/intr.h>
#include <sys/machdep.h>
#include <sys/spinlock.h>
#include <sys/systm.h>
#include <machine/frame.h>
#include <machine/intr.h>

static struct {
	intr_fn fn;
	void *arg;
} handlers[GIC_MAX_IRQS];
static bool level[GIC_MAX_IRQS];        /* a device's line, not an MSI */
static spinlock_t intr_lock = SPINLOCK_INIT;

static void resched_ipi(void *arg)
{
	this_cpu()->want_resched = true;
}

static void halt_ipi(void *arg)
{
	arch_halt();
}

void intr_set_handler(int irq, intr_fn fn, void *arg)
{
	handlers[irq].fn = fn;
	handlers[irq].arg = arg;
}

void intr_init(void)
{
	intr_set_handler(IPI_RESCHED, resched_ipi, NULL);
	intr_set_handler(IPI_HALT, halt_ipi, NULL);
}

/*
 * A device's line: its GIC id (32 and up).  The board's devices (the
 * PL011 on QEMU's virt) raise a level while they want attention, which
 * as an edge could be missed for good: a level that stayed raised from
 * before the driver's last look until after it never makes a new edge.
 */
int intr_establish_isa(int irq, intr_fn fn, void *arg)
{
	if (irq < 32 || irq >= GIC_MAX_IRQS)
		return -EINVAL;
	spin_lock(&intr_lock);
	if (handlers[irq].fn) {
		spin_unlock(&intr_lock);
		return -EBUSY;
	}
	intr_set_handler(irq, fn, arg);
	level[irq] = true;
	spin_unlock(&intr_lock);
	gic_enable(irq, false);
	return irq;
}

int intr_establish_msi(intr_fn fn, void *arg, uint64_t *addr, uint32_t *data)
{
	int first, count;
	uint64_t doorbell;

	if (!gic_msi(&first, &count, &doorbell))
		return -ENODEV;
	spin_lock(&intr_lock);
	for (int irq = first; irq < first + count && irq < GIC_MAX_IRQS; irq++) {
		if (!handlers[irq].fn) {
			intr_set_handler(irq, fn, arg);
			spin_unlock(&intr_lock);
			gic_enable(irq, true);
			*addr = doorbell;
			*data = irq;
			return irq;
		}
	}
	spin_unlock(&intr_lock);
	return -EBUSY;
}

void intr_disestablish(int irq)
{
	gic_disable(irq);
	spin_lock(&intr_lock);
	handlers[irq].fn = NULL;
	handlers[irq].arg = NULL;
	level[irq] = false;
	spin_unlock(&intr_lock);
}

bool intr_mask_level(int irq)
{
	if (!level[irq])
		return false;
	gic_disable(irq);
	return true;
}

void intr_unmask(int irq)
{
	gic_enable(irq, false);
}

/*
 * The interrupt is acknowledged first: handlers may switch threads and
 * not return for a while, and since the kernel runs with interrupts
 * masked there is no nesting to worry about.
 */
void intr_dispatch(struct trap_frame *f)
{
	int iar = gic_ack(), irq = iar & 0x3ff;

	if (irq >= GIC_MAX_IRQS)
		return;                 /* spurious */
	gic_eoi(iar);
	if (handlers[irq].fn)
		handlers[irq].fn(handlers[irq].arg);
}
