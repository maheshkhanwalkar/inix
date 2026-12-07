kernel-y += $(addprefix kernel/arch/x86_64/, \
	entry.S isr.S cpu.c gdt.c idt.c serial.c)
