# arm64 kernel sources.
kern-y += sys/arch/arm64/arm64/locore.S
kern-y += sys/arch/arm64/arm64/switch.S
kern-y += sys/arch/arm64/arm64/machdep.c
kern-y += sys/arch/arm64/arm64/acpi_madt.c
kern-y += sys/arch/arm64/arm64/clock.c
kern-y += sys/arch/arm64/arm64/gic.c
kern-y += sys/arch/arm64/arm64/intr.c
kern-y += sys/arch/arm64/arm64/pmap.c
kern-y += sys/arch/arm64/arm64/vm_machdep.c
kern-y += sys/arch/arm64/arm64/trap.c
kern-y += sys/arch/arm64/arm64/sig_machdep.c
kern-$(CONFIG_SERIAL_CONSOLE) += sys/arch/arm64/arm64/pl011.c
kern-$(CONFIG_SMP) += sys/arch/arm64/arm64/mp_machdep.c
