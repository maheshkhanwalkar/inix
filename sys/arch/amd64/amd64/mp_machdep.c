/*
 * Multiprocessor startup.
 *
 * The boot CPU wakes each application processor (AP) in turn with the
 * INIT-SIPI-SIPI sequence.  APs run the real-mode trampoline (mptramp.S)
 * from a low page, reach ap_main() in long mode, set up their own
 * descriptor tables, local APIC and clock, and then idle until the
 * scheduler gives them work.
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
#include <machine/cpufunc.h>
#include <machine/intr.h>
#include <machine/pmap.h>
#include <machine/segments.h>
#include <lib/libkern/libkern.h>

extern char mptramp_start[], mptramp_end[];
extern char tr_gdt_base[], tr_pm_entry[], tr_cr3[];
extern char tr_gdt_offset[], tr_protected_offset[];

/* Handed to ap_entry64 (locore.S); APs are started one at a time. */
uint64_t ap_boot_cr3;
uint64_t ap_boot_stack;
struct cpu *ap_boot_cpu;
static volatile bool ap_started;

/*
 * Four pages below 1 MiB: the trampoline code and a temporary PML4, PDPT
 * and page directory that identity map the first 2 MiB.  The physical
 * allocator never hands out memory below 1 MiB, so these are ours.
 */
#define TRAMP_PAGES 4

static paddr_t find_low_pages(void)
{
	for (uint32_t i = 0; i < boot_info.mem_count; i++) {
		const struct boot_mem_range *r = &boot_mem[i];
		paddr_t start = MAX(ALIGN_UP(r->base, PAGE_SIZE), 0x1000ul);
		paddr_t end = MIN(r->base + r->size, 0x9f000ul);
		if (r->type == BOOT_MEM_USABLE && start + TRAMP_PAGES * PAGE_SIZE <= end)
			return start;
	}
	return 0;
}

static paddr_t setup_trampoline(void)
{
	paddr_t base = find_low_pages();
	if (!base)
		return 0;

	uint8_t *code = phys_to_virt(base);
	uint64_t *pml4 = phys_to_virt(base + PAGE_SIZE);
	uint64_t *pdpt = phys_to_virt(base + 2 * PAGE_SIZE);
	uint64_t *pd = phys_to_virt(base + 3 * PAGE_SIZE);

	memcpy(code, mptramp_start, mptramp_end - mptramp_start);
#define PATCH(sym, val) \
	(*(uint32_t *)(code + ((sym) - mptramp_start)) = (uint32_t)(val))
	PATCH(tr_gdt_base, base + (uintptr_t)tr_gdt_offset);
	PATCH(tr_pm_entry, base + (uintptr_t)tr_protected_offset);
	PATCH(tr_cr3, base + PAGE_SIZE);
#undef PATCH

	/* Identity map 0-2 MiB; share the kernel half of the real PML4. */
	memset(pml4, 0, PAGE_SIZE);
	memset(pdpt, 0, PAGE_SIZE);
	memset(pd, 0, PAGE_SIZE);
	pd[0] = 0 | PG_V | PG_RW | PG_PS;
	pdpt[0] = (base + 3 * PAGE_SIZE) | PG_V | PG_RW;
	pml4[0] = (base + 2 * PAGE_SIZE) | PG_V | PG_RW;
	memcpy(pml4 + 256, (uint64_t *)phys_to_virt(pmap_kernel()->pm_root) + 256,
	       256 * sizeof(uint64_t));
	return base;
}

static void delay_us(uint64_t us)
{
	uint64_t end = nanouptime() + us * 1000;
	while (nanouptime() < end)
		cpu_relax();
}

static bool start_ap(struct cpu *c, paddr_t tramp)
{
	paddr_t stack = vm_phys_alloc(KSTACK_ORDER);
	if (!stack)
		return false;
	ap_boot_stack = (uint64_t)phys_to_virt(stack) + KSTACK_SIZE;
	ap_boot_cpu = c;
	ap_started = false;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);

	/* The INIT-SIPI-SIPI dance from the Intel MP specification. */
	lapic_send_init(c->arch.apic_id);
	delay_us(10000);
	for (int i = 0; i < 2 && !ap_started; i++) {
		lapic_send_startup(c->arch.apic_id, tramp >> PAGE_SHIFT);
		delay_us(200);
	}
	for (int i = 0; i < 1000 && !ap_started; i++)
		delay_us(100);
	if (!ap_started) {
		vm_phys_free(stack, KSTACK_ORDER);
		return false;
	}
	return true;
}

void cpu_boot_secondary_processors(void)
{
	if (cpu_count == 1)
		return;
	paddr_t tramp = setup_trampoline();
	if (!tramp) {
		log(LOG_ERR, "smp: no low memory for the AP trampoline\n");
		cpu_count = 1;
		return;
	}
	ap_boot_cr3 = pmap_kernel()->pm_root;

	unsigned started = 1;
	for (unsigned i = 1; i < cpu_count; i++) {
		if (start_ap(&cpus[i], tramp))
			started++;
		else
			printf("smp: CPU %u (APIC id %u) did not start\n", i,
			       cpus[i].arch.apic_id);
	}
	printf("smp: %u of %u CPUs online\n", started, cpu_count);
}

/* C entry point of an application processor. */
void ap_main(struct cpu *c)
{
	arch_cpu_setup();
	gdt_init_cpu(c);
	idt_load();
	lapic_init();
	sched_init_cpu(c);
	ap_started = true;

	kernel_lock();
	c->online = true;
	clock_init_cpu();
	sched_idle();
}
