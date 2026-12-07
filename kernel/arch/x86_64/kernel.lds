/*
 * The kernel lives in the top 2 GiB of the address space so that it can be
 * compiled with -mcmodel=kernel (32-bit sign-extended absolute addresses).
 * Sections are page aligned so they can be mapped with distinct permissions.
 */
OUTPUT_FORMAT("elf64-x86-64")
OUTPUT_ARCH(i386:x86-64)
ENTRY(_start)

KERNEL_VBASE = 0xffffffff80000000;

PHDRS
{
	text   PT_LOAD FLAGS(5);   /* R-X */
	rodata PT_LOAD FLAGS(4);   /* R-- */
	data   PT_LOAD FLAGS(6);   /* RW- */
}

SECTIONS
{
	. = KERNEL_VBASE;
	__kernel_start = .;

	.text : ALIGN(4096) {
		*(.text.entry)
		*(.text .text.*)
	} :text
	__text_end = .;

	.rodata : ALIGN(4096) {
		*(.rodata .rodata.*)
	} :rodata
	__rodata_end = .;

	.data : ALIGN(4096) {
		*(.data .data.*)
	} :data

	.bss : ALIGN(4096) {
		*(.bss .bss.*)
		*(COMMON)
	} :data

	. = ALIGN(4096);
	__kernel_end = .;

	/DISCARD/ : { *(.comment) *(.eh_frame) *(.note*) }
}
