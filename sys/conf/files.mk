#
# Machine independent kernel sources.  Optional files are added with
# kern-$(CONFIG_FOO) += ..., which expands to kern-y only when enabled.
#
kern-y += sys/kern/init_main.c
kern-y += sys/kern/kern_clock.c
kern-y += sys/kern/kern_cpu.c
kern-y += sys/kern/kern_devres.c
kern-y += sys/kern/kern_exec.c
kern-y += sys/kern/kern_fork.c
kern-y += sys/kern/kern_futex.c
kern-y += sys/kern/kern_handle.c
kern-y += sys/kern/kern_info.c
kern-y += sys/kern/kern_ipc.c
kern-y += sys/kern/kern_lock.c
kern-y += sys/kern/kern_proc.c
kern-y += sys/kern/kern_prot.c
kern-y += sys/kern/kern_random.c
kern-y += sys/kern/kern_resource.c
kern-y += sys/kern/kern_sched.c
kern-y += sys/kern/kern_sig.c
kern-y += sys/kern/kern_core.c
kern-y += sys/kern/kern_syscall.c
kern-y += sys/kern/kern_thread.c
kern-y += sys/kern/subr_kmem.c
kern-y += sys/kern/subr_log.c
kern-y += sys/kern/subr_notify.c
kern-y += sys/kern/subr_prf.c

kern-y += sys/vm/vm_kern.c
kern-y += sys/vm/vm_map.c
kern-y += sys/vm/vm_memobj.c
kern-y += sys/vm/vm_phys.c
kern-y += sys/vm/vm_syscalls.c

kern-y += sys/dev/acpi/acpi.c
kern-$(CONFIG_IOMMU) += sys/dev/iommu/iommu.c

kern-$(CONFIG_FB_CONSOLE) += sys/dev/fbcon.c
kern-$(CONFIG_FB_CONSOLE) += sys/dev/wsfont/spleen8x16.c

kern-y += common/lib/libc/string.c
kern-y += common/lib/libc/format.c
