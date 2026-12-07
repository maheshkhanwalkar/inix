/*
 * The big kernel lock (see <sys/systm.h>).  It is a ticket lock owned by
 * a CPU rather than a thread: a thread switch inside the kernel hands the
 * lock over to the next thread, which releases it on its way out.
 */
#include <sys/cpu.h>
#include <sys/machdep.h>
#include <sys/spinlock.h>
#include <sys/systm.h>
#include <machine/cpufunc.h>

static spinlock_t klock = SPINLOCK_INIT;
static volatile int klock_owner = -1;

void kernel_lock(void)
{
	uint32_t ticket = __atomic_fetch_add(&klock.next, 1, __ATOMIC_RELAXED);
	while (__atomic_load_n(&klock.owner, __ATOMIC_ACQUIRE) != ticket) {
		/* Service requests (e.g. TLB shootdowns) that need us while we wait. */
		cpu_lock_spin_hook();
		cpu_relax();
	}
	klock_owner = this_cpu()->id;
}

void kernel_unlock(void)
{
	KDASSERT(klock_owner == (int)this_cpu()->id);
	klock_owner = -1;
	spin_unlock(&klock);
}

bool kernel_locked(void)
{
	return klock_owner == (int)this_cpu()->id;
}
