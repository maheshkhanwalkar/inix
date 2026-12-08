/* x86_64 CPU feature detection and per-CPU control register setup. */
#include <sys/machdep.h>
#include <sys/cpu.h>
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <machine/segments.h>
#include <machine/intr.h>
#include <dev/acpi/acpivar.h>

struct cpu_features cpu_features;

void serial_init(void);

static void detect_features(void)
{
	uint32_t r[4];

	cpuid(1, 0, r);
	cpu_features.x2apic = r[2] & (1u << 21);
	cpu_features.tsc_deadline = r[2] & (1u << 24);
	cpu_features.xsave = r[2] & (1u << 26);
	cpuid(7, 0, r);
	cpu_features.smep = r[1] & (1u << 7);
	cpu_features.smap = r[1] & (1u << 20);
	cpuid(0x80000001, 0, r);
	cpu_features.pdpe1gb = r[3] & (1u << 26);
	cpuid(0x80000007, 0, r);
	cpu_features.invariant_tsc = r[3] & (1u << 8);
}

/*
 * Control register setup, run on every CPU.
 *
 * PAT is reprogrammed so the PWT bit selects write-combining, which we use
 * for framebuffers:  PAT0 = WB, PAT1 = WC, PAT2 = UC-, PAT3 = UC.
 */
void arch_cpu_setup(void)
{
	write_cr0(read_cr0() | CR0_WP);

	uint64_t cr4 = read_cr4() | CR4_PGE | CR4_OSFXSR | CR4_OSXMMEXCPT;
	if (cpu_features.smep)
		cr4 |= CR4_SMEP;
	/*
	 * The kernel never dereferences user pointers directly (it copies
	 * through the direct map after walking the page tables), so SMAP
	 * can be enabled unconditionally.
	 */
	if (cpu_features.smap)
		cr4 |= CR4_SMAP;
	write_cr4(cr4);

	wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_NXE | EFER_SCE);
	wrmsr(MSR_PAT, 0x0007010600070106ull);

	/*
	 * System calls: syscall loads CS from STAR[47:32] (SS = +8); sysret
	 * loads CS from STAR[63:48] + 16 and SS from STAR[63:48] + 8.  The
	 * base must include RPL 3: Intel forces it on both selectors, but
	 * AMD does not for SS, which would leave user SS = 0x18 and make the
	 * next iretq to that thread fault.  The flags listed in SFMASK (IF,
	 * TF, DF, AC, NT) are cleared on entry.
	 */
	extern char syscall_entry[];
	wrmsr(MSR_STAR, ((uint64_t)(GDT_KERNEL_DATA | 3) << 48) |
			((uint64_t)GDT_KERNEL_CODE << 32));
	wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);
	wrmsr(MSR_SFMASK, RFLAGS_IF | RFLAGS_AC | (1u << 8) | (1u << 10) | (1u << 14));
}

void arch_early_init(void)
{
	serial_init();
	detect_features();
	arch_cpu_setup();
	cpus[0].id = 0;
	gdt_init_cpu(&cpus[0]);
	idt_init();
	idt_load();
}

/*
 * Machine dependent startup once memory management works: discover the
 * CPUs and interrupt controllers and start the clock on the boot CPU.
 */
void cpu_startup(void)
{
	intr_init();
	if (!acpi_init())
		panic("ACPI tables are required on amd64");
	lapic_init();
	madt_init();
	clock_init();
	clock_init_cpu();
}

/* RDRAND (CPUID.1:ECX bit 30); it may fail briefly under load, so retry. */
bool cpu_random(uint64_t *v)
{
	static int have = -1;
	if (have < 0) {
		uint32_t r[4];
		cpuid(1, 0, r);
		have = (r[2] >> 30) & 1;
	}
	for (int i = 0; have && i < 10; i++) {
		uint8_t ok;
		__asm__ volatile("rdrand %0; setc %1" : "=r"(*v), "=qm"(ok));
		if (ok)
			return true;
	}
	return false;
}

uint64_t cpu_counter(void)
{
	return rdtsc();
}
