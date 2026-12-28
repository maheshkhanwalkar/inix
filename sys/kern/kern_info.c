/*
 * What the system tells about itself, and handing the machine over:
 * sysinfo, the boot information for drivers, the boot console, reboot.
 */
#include <sys/boot.h>
#include <sys/cons.h>
#include <sys/cpu.h>
#include <sys/errno.h>
#include <sys/klog.h>
#include <sys/memobj.h>
#include <sys/iommu.h>
#include <sys/kernel.h>
#include <sys/machdep.h>
#include <sys/proc.h>
#include <sys/reboot.h>
#include <sys/sysinfo.h>
#include <sys/sysproto.h>
#include <sys/systm.h>
#include <sys/version.h>
#include <vm/vm_map.h>
#include <vm/vm_phys.h>
#include <machine/frame.h>
#include <lib/libkern/libkern.h>

/* -------------------------------------------------------- information */

long sys_sysinfo(struct trap_frame *f)
{
	struct sys_sysinfo si = { 0 };
	struct vm_phys_stats st;

	vm_phys_stats(&st);
	si.uptime_ns = nanouptime();
	si.boot_time = boot_info.boot_time;
	si.boot_time_ns = realtime_base(si.uptime_ns);
	si.mem_total = st.total_pages * PAGE_SIZE;
	si.mem_free = st.free_pages * PAGE_SIZE;
	si.mem_cached_kib = memobj_cached() * (PAGE_SIZE / 1024);
	for (unsigned i = 0; i < cpu_count; i++)
		si.ncpus += cpus[i].online;
	si.nprocs = nprocs;
	si.nthreads = nthreads;
	si.hz = hz;
	si.iommu = iommu_kind();
	strlcpy(si.sysname, INIX_NAME, sizeof(si.sysname));
	strlcpy(si.release, INIX_VERSION, sizeof(si.release));
	strlcpy(si.machine, CONFIG_ARCH, sizeof(si.machine));
	return copyout(&si, (void *)frame_arg(f, 0), sizeof(si));
}

long sys_bootinfo(struct trap_frame *f)
{
	struct sys_bootinfo b = {
		.fb_phys = boot_info.fb.phys,
		.fb_size = boot_info.fb.size,
		.fb_width = boot_info.fb.width,
		.fb_height = boot_info.fb.height,
		.fb_pitch = boot_info.fb.pitch,
		.fb_red_shift = boot_info.fb.red_shift,
		.fb_green_shift = boot_info.fb.green_shift,
		.fb_blue_shift = boot_info.fb.blue_shift,
		.initrd_phys = boot_info.initrd_phys,
		.initrd_size = boot_info.initrd_size,
	};
	memcpy(b.boot_part, boot_info.boot_part, sizeof(b.boot_part));
	memcpy(b.root, boot_info.root, sizeof(b.root));
	b.root[sizeof(b.root) - 1] = '\0';
	cpu_bootinfo(&b);
	if (!(curproc->p_flags & P_DRIVER))
		return -EPERM;
	return copyout(&b, (void *)frame_arg(f, 0), sizeof(b));
}

/* (what: CONSOLE_SCREEN, CONSOLE_SERIAL; see <sys/klog.h>) */
long sys_console_release(struct trap_frame *f)
{
	unsigned what = frame_arg(f, 0);

	if (!(curproc->p_flags & P_DRIVER))
		return -EPERM;
	if (what & CONSOLE_SCREEN)
		fbcon_disable();
	return console_release(what & CONSOLE_SERIAL ? "serial" : NULL);
}

/*
 * Restart or stop the machine at once.  Whoever calls this has written
 * back what matters (init unmounts every file system first).
 */
long sys_reboot(struct trap_frame *f)
{
	unsigned how = frame_arg(f, 0);

	if (!cred_is_root(&curproc->p_cred))
		return -EPERM;
	if (how != RB_AUTOBOOT && how != RB_HALT_SYSTEM && how != RB_POWER_OFF)
		return -EINVAL;
	console_reclaim();
	printf("%s\n", how == RB_AUTOBOOT ? "rebooting" :
	       how == RB_HALT_SYSTEM ? "halting" : "powering off");
	clock_shutdown();
	cpu_halt_others();
	cpu_reboot(how);
}
