/*
 * Interrupt vector management and dispatch.
 *
 * Each vector has at most one handler.  Device vectors are handed out on
 * demand; the timer and IPI vectors are fixed (see <machine/intr.h>).
 */
#include <sys/cpu.h>
#include <sys/errno.h>
#include <sys/intr.h>
#include <sys/spinlock.h>
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <machine/frame.h>
#include <machine/intr.h>
#include <machine/pmap.h>
#include <sys/machdep.h>

static struct {
	intr_fn fn;
	void *arg;
} handlers[256];
static spinlock_t intr_lock = SPINLOCK_INIT;

/*
 * The 8259 PICs are unused, but they must be remapped away from the
 * exception vectors before masking: a spurious PIC interrupt would
 * otherwise look like a CPU exception.
 */
static void pic_disable(void)
{
	outb(0x20, 0x11); outb(0xa0, 0x11);                 /* ICW1: init */
	outb(0x21, VEC_PIC_BASE); outb(0xa1, VEC_PIC_BASE + 8);  /* ICW2: base */
	outb(0x21, 0x04); outb(0xa1, 0x02);                 /* ICW3: cascade */
	outb(0x21, 0x01); outb(0xa1, 0x01);                 /* ICW4: 8086 mode */
	outb(0x21, 0xff); outb(0xa1, 0xff);                 /* mask everything */
}

/* A reschedule IPI only needs to interrupt; the trap path does the rest. */
static void resched_ipi(void *arg)
{
	this_cpu()->want_resched = true;
}

void intr_init(void)
{
	pic_disable();
	intr_set_handler(VEC_IPI_RESCHED, resched_ipi, NULL);
}

void cpu_halt_others(void)
{
	for (unsigned i = 0; i < cpu_count; i++)
		if (&cpus[i] != this_cpu() && cpus[i].online)
			lapic_send_ipi(cpus[i].arch.apic_id, VEC_IPI_HALT);
}

/* Install a handler on a fixed vector (timer, IPIs). */
void intr_set_handler(int vec, intr_fn fn, void *arg)
{
	handlers[vec].fn = fn;
	handlers[vec].arg = arg;
}

static int alloc_vector(intr_fn fn, void *arg)
{
	spin_lock(&intr_lock);
	for (int v = VEC_DEVICE_MIN; v <= VEC_DEVICE_MAX; v++) {
		if (!handlers[v].fn) {
			intr_set_handler(v, fn, arg);
			spin_unlock(&intr_lock);
			return v;
		}
	}
	spin_unlock(&intr_lock);
	return -EBUSY;
}

/* Device interrupts are all delivered to the boot CPU for now. */
static uint32_t intr_target(void)
{
	return cpus[0].arch.apic_id;
}

int intr_establish_isa(int irq, intr_fn fn, void *arg)
{
	int vec = alloc_vector(fn, arg);
	if (vec < 0)
		return vec;
	int err = ioapic_route_isa(irq, vec, intr_target());
	if (err) {
		intr_disestablish(vec);
		return err;
	}
	return vec;
}

int intr_establish_msi(intr_fn fn, void *arg, uint64_t *addr, uint32_t *data)
{
	int vec = alloc_vector(fn, arg);
	if (vec < 0)
		return vec;
	/* Fixed delivery, edge triggered, physical destination. */
	*addr = 0xfee00000ul | ((uint64_t)intr_target() << 12);
	*data = vec;
	return vec;
}

void intr_disestablish(int vec)
{
	spin_lock(&intr_lock);
	handlers[vec].fn = NULL;
	handlers[vec].arg = NULL;
	spin_unlock(&intr_lock);
}

/* (Every interrupt we route is an edge: ISA lines and MSIs.) */
bool intr_mask_level(int vec)
{
	return false;
}

void intr_unmask(int vec)
{
}

/*
 * Interrupts that must be handled without the kernel lock, because the
 * CPU holding it may be waiting for us.  Returns true if handled.
 */
bool intr_dispatch_nolock(struct trap_frame *f)
{
	if (f->vector == VEC_IPI_TLB) {
		lapic_eoi();
		pmap_tlb_poll();
		return true;
	}
	if (f->vector == VEC_IPI_HALT)
		arch_halt();
	return false;
}

/*
 * Called from trap_dispatch() for vectors >= 32.  The EOI is sent first:
 * handlers may switch threads and not return for a while, and since the
 * kernel runs with interrupts disabled there is no nesting to worry about.
 */
void intr_dispatch(struct trap_frame *f)
{
	unsigned vec = f->vector;

	if (vec == VEC_SPURIOUS)
		return;
	if (vec < VEC_DEVICE_MIN)
		return;                 /* stray PIC interrupt: no EOI */
	lapic_eoi();
	if (handlers[vec].fn)
		handlers[vec].fn(handlers[vec].arg);
}
