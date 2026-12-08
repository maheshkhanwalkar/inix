# amd64 kernel sources.
kern-y += sys/arch/amd64/amd64/locore.S
kern-y += sys/arch/amd64/amd64/vector.S
kern-y += sys/arch/amd64/amd64/machdep.c
kern-y += sys/arch/amd64/amd64/acpi_madt.c
kern-y += sys/arch/amd64/amd64/clock.c
kern-y += sys/arch/amd64/amd64/intr.c
kern-y += sys/arch/amd64/amd64/ioapic.c
kern-y += sys/arch/amd64/amd64/lapic.c
kern-y += sys/arch/amd64/amd64/gdt.c
kern-y += sys/arch/amd64/amd64/pmap.c
kern-y += sys/arch/amd64/amd64/switch.S
kern-y += sys/arch/amd64/amd64/vm_machdep.c
kern-y += sys/arch/amd64/amd64/trap.c
kern-y += sys/arch/amd64/amd64/sig_machdep.c
kern-$(CONFIG_SERIAL_CONSOLE) += sys/arch/amd64/amd64/com.c
kern-$(CONFIG_SMP) += sys/arch/amd64/amd64/mp_machdep.c
kern-$(CONFIG_SMP) += sys/arch/amd64/amd64/mptramp.S
