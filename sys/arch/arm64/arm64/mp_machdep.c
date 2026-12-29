/*
 * Multiprocessor startup.
 *
 * The boot CPU asks the firmware (PSCI CPU_ON) to start each other CPU
 * in turn at ap_entry (locore.S), with the MMU off.  That turns it on
 * with the kernel's tables and an identity map of the kernel image (for
 * the instructions until the jump to the kernel's addresses), reaches
 * ap_main(), sets up the CPU's GIC interface and clock, and idles until
 * the scheduler gives it work.
 */
#include <sys/boot.h>
#include <sys/cpu.h>
#include <sys/kernel.h>
#include <sys/machdep.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/systm.h>
#include <vm/pmap.h>
#include <vm/vm.h>
#include <vm/vm_phys.h>
#include <machine/armreg.h>
#include <machine/cpufunc.h>
#include <machine/intr.h>

#define PSCI_CPU_ON 0xc4000003

long psci_call(uint64_t fn, uint64_t a, uint64_t b, uint64_t c);
paddr_t pmap_kernel_root(void);
void ap_entry(void), ap_virtual(void);
void ap_main(struct cpu *c);

/* What ap_entry reads, with the caches off (the offsets are in locore.S). */
static struct ap_boot {
	uint64_t ttbr0, ttbr1, tcr, sctlr;
	uint64_t virt;                  /* ap_virtual */
	uint64_t stack;
	struct cpu *cpu;
} __aligned(64) ap_boot;
static volatile bool ap_started;

/* Write [p, p + len) back to memory, for a CPU whose caches are off. */
static void clean_to_poc(const void *p, size_t len)
{
	for (uintptr_t a = (uintptr_t)p & ~63ul; a < (uintptr_t)p + len; a += 64)
		__asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
	dsb_ish();
}

/* An identity map of the 1 GiB around the kernel image, for ap_entry. */
static paddr_t make_idmap(void)
{
	paddr_t l0 = vm_phys_alloc_zeroed(0), l1 = vm_phys_alloc_zeroed(0);
	if (!l0 || !l1)
		return 0;
	paddr_t pa = virt_to_phys((void *)ap_entry) & ~((1ul << 30) - 1);
	uint64_t *t0 = phys_to_virt(l0), *t1 = phys_to_virt(l1);
	t0[(pa >> 39) & 511] = l1 | PTE_VALID | PTE_TABLE;
	t1[(pa >> 30) & 511] = pa | PTE_VALID | PTE_AF | PTE_SH_IS | PTE_ATTR(ATTR_NORMAL) |
			       PTE_UXN;
	clean_to_poc(t0, PAGE_SIZE);
	clean_to_poc(t1, PAGE_SIZE);
	return l0;
}

static void delay_us(uint64_t us)
{
	uint64_t end = nanouptime() + us * 1000;
	while (nanouptime() < end)
		cpu_relax();
}

static bool start_ap(struct cpu *c)
{
	paddr_t stack = vm_phys_alloc(KSTACK_ORDER);
	if (!stack)
		return false;
	ap_boot.stack = (uint64_t)phys_to_virt(stack) + KSTACK_SIZE;
	ap_boot.cpu = c;
	ap_started = false;
	clean_to_poc(&ap_boot, sizeof(ap_boot));

	long r = psci_call(PSCI_CPU_ON, c->arch.mpidr, virt_to_phys((void *)ap_entry),
			   virt_to_phys(&ap_boot));
	for (int i = 0; r == 0 && i < 10000 && !ap_started; i++)
		delay_us(100);
	if (!ap_started) {
		if (r != 0)
			printf("smp: PSCI CPU_ON: %ld\n", r);
		vm_phys_free(stack, KSTACK_ORDER);
		return false;
	}
	return true;
}

void cpu_boot_secondary_processors(void)
{
	if (cpu_count == 1)
		return;
	ap_boot = (struct ap_boot){
		.ttbr0 = make_idmap(),
		.ttbr1 = pmap_kernel_root(),
		.tcr = READ_SPECIALREG(tcr_el1),
		.sctlr = READ_SPECIALREG(sctlr_el1),
		.virt = (uint64_t)ap_virtual,
	};
	if (!ap_boot.ttbr0) {
		log(LOG_ERR, "smp: no memory to start the other CPUs\n");
		cpu_count = 1;
		return;
	}
	unsigned started = 1;
	for (unsigned i = 1; i < cpu_count; i++) {
		if (start_ap(&cpus[i]))
			started++;
		else
			printf("smp: CPU %u (affinity %#lx) did not start\n", i, cpus[i].arch.mpidr);
	}
	printf("smp: %u of %u CPUs online\n", started, cpu_count);
}

/* C entry point of another processor (from ap_virtual). */
void ap_main(struct cpu *c)
{
	arch_cpu_setup();
	pmap_init_cpu();                        /* (away from the identity map) */
	gic_init_cpu();
	sched_init_cpu(c);
	ap_started = true;

	kernel_lock();
	c->online = true;
	clock_init_cpu();
	sched_idle();
}
