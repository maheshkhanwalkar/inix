/*
 * The dynamic linker's entry: libc.so is the dynamic linker as well
 * (musl's design).  libc runs it for a program that names it (PT_INTERP),
 * as it runs a script's interpreter: "ld-musl-<arch>.so.1 --argv0 name
 * path args...", musl's way of running the dynamic linker as a command.
 * It opens the program at path, maps it and the libraries it needs, and
 * starts it as Linux would, with argv as it was.
 *
 * The kernel starts it as it does any program (_dlstart_inix, in
 * <arch>/start.S), with the startup block, not with what Linux puts on
 * the stack, which musl's entry wants.  So __inix_dlstart makes that,
 * on its own stack: argc, argv, envp, then the auxiliary vector, with
 * the startup block in it (AT_INIX_STARTUP), for dynlink.c to take
 * before it opens anything; then it calls musl's _dlstart_c, which
 * relocates libc.so and goes on.  The program starts on that stack too
 * (its stack pointer in it), so what the vector points to is in it.  Until then nothing is relocated: no
 * global variable, and no function but hidden ones and inline system
 * calls.
 */
#include <elf.h>
#include <stddef.h>
#include <stdint.h>
#include <inix/sys.h>
#include "../syscall/startup.h"

#define hidden __attribute__((visibility("hidden")))

hidden void _dlstart_c(size_t *sp, size_t *dynv);
extern hidden const Elf64_Ehdr __ehdr_start;    /* our headers (the linker's) */
extern hidden size_t _DYNAMIC[];

#define NAUX 16

hidden _Noreturn void __inix_dlstart(const struct startup_hdr *h, size_t len);

void __inix_dlstart(const struct startup_hdr *h, size_t len)
{
	const uint32_t *offs = NULL;
	uint32_t argc = 0, envc = 0;
	struct cred cr;

	if (len >= sizeof(*h) && h->magic == STARTUP_MAGIC) {
		const struct startup_fd *fds = (const void *)(h + 1);
		const struct startup_handle *named = (const void *)(fds + h->nfds);
		offs = (const void *)(named + h->nhandles);
		argc = h->argc;
		envc = h->envc;
	}
	sys_getcred(&cr);

	size_t vec[1 + argc + 1 + envc + 1 + 2 * NAUX + 2], *p = vec;
	size_t *random = &vec[sizeof(vec) / sizeof(vec[0]) - 2];      /* (AT_RANDOM's 16 bytes) */
	sys_getrandom(random, 2 * sizeof(size_t));
	*p++ = argc;
	for (uint32_t i = 0; i < argc; i++)
		*p++ = (size_t)h + offs[i];
	*p++ = 0;
	for (uint32_t i = 0; i < envc; i++)
		*p++ = (size_t)h + offs[argc + i];
	*p++ = 0;
#define AUX(key, value) (p[0] = (key), p[1] = (value), p += 2)
	AUX(AT_PHDR, (size_t)&__ehdr_start + __ehdr_start.e_phoff);  /* (ours: a command) */
	AUX(AT_PHENT, __ehdr_start.e_phentsize);
	AUX(AT_PHNUM, __ehdr_start.e_phnum);
	AUX(AT_BASE, (size_t)&__ehdr_start);
	AUX(AT_PAGESZ, 4096);
	AUX(AT_UID, cr.uid);
	AUX(AT_EUID, cr.uid);
	AUX(AT_GID, cr.gid);
	AUX(AT_EGID, cr.gid);
	AUX(AT_SECURE, 0);
	AUX(AT_RANDOM, (size_t)random);
	AUX(AT_INIX_STARTUP, (size_t)h);
	AUX(AT_INIX_STARTUP_LEN, len);
	AUX(AT_NULL, 0);
	_dlstart_c(vec, _DYNAMIC);
	__builtin_trap();
}
