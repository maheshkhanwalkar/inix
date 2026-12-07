/* Temporary kernel stub: proves the boot path works. */
#include <inix/bootinfo.h>

static inline void outb(unsigned short port, unsigned char v)
{
	__asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

void kmain(struct bootinfo *bi)
{
	const char *msg = bi->magic == BOOTINFO_MAGIC ? "Inix kernel entered\r\n"
						       : "bad bootinfo\r\n";
	while (*msg)
		outb(0x3f8, *msg++);
	for (;;)
		__asm__ volatile("hlt");
}
