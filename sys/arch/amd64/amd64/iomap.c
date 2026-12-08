/*
 * I/O port permissions: the I/O permission bitmap of the TSS.
 *
 * User mode runs with IOPL 0, so an in or out instruction is allowed only
 * if its ports' bits are clear in the bitmap of the CPU's TSS.  Each CPU's
 * bitmap (struct tss) denies everything except the ports of the process
 * running on it.
 *
 * A process's ports are usually a few small ranges, so it keeps only the
 * bytes of the bitmap from the first to the last that allows something
 * ([md_iomap_lo, md_iomap_hi)), the rest being all ones.  Switching to it
 * copies those bytes into the TSS and restores the previous process's to
 * all ones; switching between processes without ports costs a comparison.
 * Every change of a process's bitmap gets a new generation number from a
 * global counter, so a CPU can tell that it already holds a bitmap even
 * across processes that come and go.
 */
#include <sys/cpu.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/machdep.h>
#include <sys/proc.h>
#include <lib/libkern/libkern.h>

static uint64_t iomap_generation;   /* under the kernel lock */

/* Make c's bitmap the one of p, if it is not already. */
void iomap_load(struct cpu *c, struct proc *p)
{
	struct arch_cpu *a = &c->arch;
	struct md_proc *m = &p->p_md;

	if (a->iomap_gen == m->md_iomap_gen)
		return;
	memset(a->tss.iomap + a->iomap_lo, 0xff, a->iomap_hi - a->iomap_lo);
	memcpy(a->tss.iomap + m->md_iomap_lo, m->md_iomap, m->md_iomap_hi - m->md_iomap_lo);
	a->iomap_lo = m->md_iomap_lo;
	a->iomap_hi = m->md_iomap_hi;
	a->iomap_gen = m->md_iomap_gen;
}

int cpu_ioport_enable(struct proc *p, uint64_t base, uint64_t count)
{
	struct md_proc *m = &p->p_md;

	if (!count || base >= IOMAP_PORTS || count > IOMAP_PORTS - base)
		return -EINVAL;
	unsigned lo = base / 8, hi = (base + count + 7) / 8;
	if (m->md_iomap) {
		lo = MIN(lo, m->md_iomap_lo);
		hi = MAX(hi, m->md_iomap_hi);
	}
	uint8_t *map = kmem_alloc(hi - lo);
	if (!map)
		return -ENOMEM;
	memset(map, 0xff, hi - lo);
	if (m->md_iomap) {
		memcpy(map + m->md_iomap_lo - lo, m->md_iomap, m->md_iomap_hi - m->md_iomap_lo);
		kmem_free(m->md_iomap, m->md_iomap_hi - m->md_iomap_lo);
	}
	for (uint64_t port = base; port < base + count; port++)
		map[port / 8 - lo] &= ~(1u << (port % 8));
	m->md_iomap = map;
	m->md_iomap_lo = lo;
	m->md_iomap_hi = hi;
	m->md_iomap_gen = ++iomap_generation;

	/* Our other threads get it at their next switch, or see iomap_fault(). */
	iomap_load(this_cpu(), p);
	return 0;
}

/*
 * A general protection fault in user mode: if it may have come from a
 * stale bitmap (the process allowed itself more ports while running on
 * another CPU too), load the current one and let the thread try again.
 */
bool iomap_fault(struct proc *p)
{
	if (this_cpu()->arch.iomap_gen == p->p_md.md_iomap_gen)
		return false;
	iomap_load(this_cpu(), p);
	return true;
}

void cpu_proc_free(struct proc *p)
{
	struct md_proc *m = &p->p_md;
	if (m->md_iomap)
		kmem_free(m->md_iomap, m->md_iomap_hi - m->md_iomap_lo);
}
