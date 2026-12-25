/*
 * arm64 CPU setup, machine startup, PSCI (the firmware's interface for
 * turning CPUs on, and the machine off or round), and what else the
 * machine independent kernel asks of a port.
 */
#include <sys/machdep.h>
#include <sys/boot.h>
#include <sys/cpu.h>
#include <sys/reboot.h>
#include <sys/sysinfo.h>
#include <sys/systm.h>
#include <dev/acpi/acpivar.h>
#include <machine/armreg.h>
#include <machine/cpufunc.h>
#include <machine/intr.h>

void serial_init(void);

#define PSCI_SYSTEM_OFF   0x84000008
#define PSCI_SYSTEM_RESET 0x84000009

static bool psci_hvc;                   /* the conduit (else smc) */

/* A PSCI call (SMC Calling Convention): the result in x0. */
long psci_call(uint64_t fn, uint64_t a, uint64_t b, uint64_t c)
{
	register uint64_t x0 __asm__("x0") = fn, x1 __asm__("x1") = a;
	register uint64_t x2 __asm__("x2") = b, x3 __asm__("x3") = c;
	if (psci_hvc)
		__asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
	else
		__asm__ volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
	return (long)x0;
}

/*
 * Run on every CPU: FP/SIMD for user mode (the kernel itself never uses
 * those registers), the caches and the MMU as the kernel wants them,
 * and no counter or timer access from user mode.  User mode may manage
 * the caches by address (code it writes itself must reach the
 * instruction caches) and zero lines (dc zva), as on Linux.
 */
void arch_cpu_setup(void)
{
	WRITE_SPECIALREG(cpacr_el1, CPACR_FPEN);
	WRITE_SPECIALREG(sctlr_el1, SCTLR_RES1 | SCTLR_M | SCTLR_C | SCTLR_I | SCTLR_SA |
			 SCTLR_SA0 | SCTLR_DZE | SCTLR_UCT | SCTLR_UCI);
	WRITE_SPECIALREG(cntkctl_el1, 0);
	isb();
}

void arch_early_init(void)
{
	cpus[0].id = 0;
	WRITE_SPECIALREG(tpidr_el1, &cpus[0]);
	arch_cpu_setup();
	serial_init();
}

/*
 * Machine dependent startup once memory management works: the CPUs and
 * the interrupt controller (from ACPI), and the clock on the boot CPU.
 */
void cpu_startup(void)
{
	if (!acpi_init())
		panic("ACPI tables are required on arm64");
	const struct acpi_fadt *fadt = (const void *)acpi_find_table("FACP", 0);
	if (fadt && fadt->hdr.length >= offsetof(struct acpi_fadt, arm_boot_arch) + 2)
		psci_hvc = fadt->arm_boot_arch & FADT_ARM_PSCI_HVC;
	cpus[0].arch.mpidr = READ_SPECIALREG(mpidr_el1) & 0xff00fffffful;
	madt_init();
	intr_init();
	gic_init();
	gic_init_cpu();
	clock_init();
	clock_init_cpu();
}

/* RNDR (ID_AA64ISAR0_EL1.RNDR), which may fail now and then: retry. */
bool cpu_random(uint64_t *v)
{
	static int have = -1;
	if (have < 0)
		have = (READ_SPECIALREG(id_aa64isar0_el1) >> 60) != 0;
	for (int i = 0; have && i < 10; i++) {
		uint64_t ok;
		__asm__ volatile("mrs %0, s3_3_c2_c4_0; cset %1, ne" : "=r"(*v), "=r"(ok) : : "cc");
		if (ok)
			return true;
	}
	return false;
}

uint64_t cpu_counter(void)
{
	return cntvct();
}

void cpu_reboot(unsigned how)
{
	if (how == RB_POWER_OFF)
		psci_call(PSCI_SYSTEM_OFF, 0, 0, 0);
	if (how == RB_AUTOBOOT)
		psci_call(PSCI_SYSTEM_RESET, 0, 0, 0);
	printf("halted: it is safe to turn the machine off\n");
	arch_halt();
}

/* What init needs to know of the machine (see <sys/sysinfo.h>). */
void cpu_bootinfo(struct sys_bootinfo *b)
{
	if (boot_info.serial.type == BOOT_SERIAL_PL011) {
		b->serial_type = SERIAL_PL011;
		b->serial_base = boot_info.serial.base;
		b->serial_irq = boot_info.serial.irq;
	}
	const struct acpi_mcfg *mcfg = (const void *)acpi_find_table("MCFG", 0);
	if (mcfg && mcfg->hdr.length >= sizeof(*mcfg) + sizeof(mcfg->entries[0]) &&
	    mcfg->entries[0].segment == 0 && mcfg->entries[0].start_bus == 0) {
		b->pci_ecam = mcfg->entries[0].base;
		b->pci_buses = mcfg->entries[0].end_bus + 1;
	}
}
