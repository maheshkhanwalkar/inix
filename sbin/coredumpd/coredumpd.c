/*
 * coredumpd: writes the cores of processes that die of a signal that
 * dumps core (SIGSEGV, SIGABRT, ...), as ELF core files debuggers read.
 *
 *	coredumpd [-d directory]
 *
 * The kernel freezes such a process, if its core limit (ulimit -c) is
 * not 0, and tells us (<sys/core.h>); we write its memory and its
 * threads' registers to /var/crash/NAME.PID.core, then let it die.  The
 * file is its user's, mode 0600, or root's if the process changed its
 * credentials since it began (what it saw before may still be in its
 * memory).  It is at most the core limit long; memory never touched is
 * holes in it.  Each one is logged (syslog, daemon facility).
 *
 * The layout is Linux's (the notes: NT_PRSTATUS, NT_FPREGSET, ... in
 * the layouts of <sys/core.h>), which LLDB and gdb know: the thread
 * that faulted first.  Device memory is in it with no contents.
 *
 * We stay in the foreground: svcd starts us (/etc/svc.conf).  Processes
 * the kernel froze for us die without a core if we go.
 */
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <inix/ipc.h>
#include <inix/sys.h>
#include <inix/sys/core.h>

#if defined(__x86_64__)
#define MACHINE         EM_X86_64
#define NREGS           27              /* struct user_regs_struct */
#elif defined(__aarch64__)
#define MACHINE         EM_AARCH64
#define NREGS           34              /* x0 - x30, sp, pc, pstate */
#else
#error "coredumpd: which registers?"
#endif

#define PAGE            4096
#define CHUNK           (64 * 1024)     /* read and written at a time */

/* Linux's struct elf_prstatus (64-bit). */
struct prstatus {
	int32_t si_signo, si_code, si_errno;
	int16_t cursig;
	uint16_t pad0;
	uint64_t sigpend, sighold;
	int32_t pid, ppid, pgrp, sid;
	int64_t times[8];               /* user, system, children's: timevals */
	uint64_t regs[NREGS];
	int32_t fpvalid;
	int32_t pad1;
};
_Static_assert(sizeof(struct prstatus) == 112 + NREGS * 8 + 8, "prstatus");

/* Linux's struct elf_prpsinfo (64-bit). */
struct prpsinfo {
	char state, sname, zomb, nice;
	uint32_t pad0;
	uint64_t flag;
	uint32_t uid, gid;
	int32_t pid, ppid, pgrp, sid;
	char fname[16];
	char psargs[80];
};
_Static_assert(sizeof(struct prpsinfo) == 136, "prpsinfo");

/* Linux's siginfo_t, as NT_SIGINFO has it (128 bytes). */
struct siginfo_note {
	int32_t signo, errno_, code, pad;
	uint64_t addr;
	char rest[104];
};
_Static_assert(sizeof(struct siginfo_note) == 128, "siginfo");

#ifndef NT_SIGINFO
#define NT_SIGINFO      0x53494749
#endif
#ifndef NT_ARM_TLS
#define NT_ARM_TLS      0x401
#endif

static const char *dir = "/var/crash";

/* The notes, as they are built. */
static char *notes;
static size_t notes_len, notes_cap;

static void note(const char *name, uint32_t type, const void *desc, size_t len)
{
	size_t namesz = strlen(name) + 1;
	size_t need = 12 + ((namesz + 3) & ~3ul) + ((len + 3) & ~3ul);
	if (notes_len + need > notes_cap) {
		notes_cap = (notes_len + need) * 2;
		char *n = realloc(notes, notes_cap);
		if (!n) {
			syslog(LOG_ERR, "out of memory");
			exit(1);
		}
		notes = n;
	}
	char *p = notes + notes_len;
	memset(p, 0, need);
	uint32_t hdr[3] = { namesz, len, type };
	memcpy(p, hdr, sizeof(hdr));
	memcpy(p + 12, name, namesz);
	memcpy(p + 12 + ((namesz + 3) & ~3ul), desc, len);
	notes_len += need;
}

/* A list from the kernel (CORE_REGIONS, CORE_THREADS): *n of them. */
static void *get_list(int op, int h, size_t size, size_t *n)
{
	void *list = NULL;
	long got = 16;
	for (;;) {
		size_t want = got;
		void *l = realloc(list, want * size);
		if (!l)
			break;
		list = l;
		got = sys_core(op, h, list, want, 0);
		if (got < 0)
			break;
		if ((size_t)got <= want) {
			*n = got;
			return list;
		}
	}
	free(list);
	errno = got < 0 ? -got : ENOMEM;
	return NULL;
}

static bool all_zero(const char *p, size_t n)
{
	for (size_t i = 0; i < n; i++)
		if (p[i])
			return false;
	return true;
}

/* The notes for p: what it is, why it dies, each thread's registers. */
static void make_notes(const struct core_info *ci, const struct core_thread *t, size_t nt)
{
	struct prpsinfo ps = {
		.state = 0, .sname = 'R', .uid = ci->uid, .gid = ci->gid,
		.pid = ci->pid, .ppid = ci->ppid, .pgrp = ci->pgid, .sid = ci->sid,
	};
	strncpy(ps.fname, ci->name, sizeof(ps.fname));
	strncpy(ps.psargs, ci->name, sizeof(ps.psargs) - 1);
	note("CORE", NT_PRPSINFO, &ps, sizeof(ps));

	struct siginfo_note si = { .signo = ci->sig, .code = ci->code };
	if (ci->code > 0 && ci->code < 0x80)
		si.addr = ci->addr;     /* (a fault's address) */
	note("CORE", NT_SIGINFO, &si, sizeof(si));

	for (size_t i = 0; i < nt; i++) {
		struct prstatus pr = {
			.si_signo = ci->sig, .si_code = ci->code, .cursig = ci->sig,
			.pid = t[i].tid, .ppid = ci->ppid, .pgrp = ci->pgid, .sid = ci->sid,
			.fpvalid = t[i].fpsize != 0,
		};
		memcpy(pr.regs, t[i].regs, sizeof(pr.regs));
		note("CORE", NT_PRSTATUS, &pr, sizeof(pr));
		if (t[i].fpsize)
			note("CORE", NT_FPREGSET, t[i].fp, t[i].fpsize);
#ifdef __aarch64__
		note("LINUX", NT_ARM_TLS, &t[i].tls, sizeof(t[i].tls));
#endif
	}
}

/*
 * Write p's core to fd: at most limit bytes.  Returns its size, or -1
 * (errno set).
 */
static off_t write_core(int fd, int h, const struct core_info *ci)
{
	static char buf[CHUNK];
	size_t nr, nt;
	off_t ret = -1;

	struct core_region *r = get_list(CORE_REGIONS, h, sizeof(*r), &nr);
	struct core_thread *t = get_list(CORE_THREADS, h, sizeof(*t), &nt);
	if (!r || !t)
		goto out;
	notes_len = 0;
	make_notes(ci, t, nt);

	/* The headers, the notes, then each region's contents from a page on. */
	size_t nph = 1 + nr;
	Elf64_Phdr *ph = calloc(nph, sizeof(*ph));
	if (!ph)
		goto out;
	off_t at = sizeof(Elf64_Ehdr) + nph * sizeof(Elf64_Phdr);
	ph[0] = (Elf64_Phdr){ .p_type = PT_NOTE, .p_offset = at, .p_filesz = notes_len, .p_align = 4 };
	at = (at + notes_len + PAGE - 1) & ~(off_t)(PAGE - 1);
	for (size_t i = 0; i < nr; i++) {
		uint64_t size = r[i].end - r[i].start;
		bool read = (r[i].prot & PROT_READ) && !(r[i].flags & CORE_SKIP);
		ph[1 + i] = (Elf64_Phdr){
			.p_type = PT_LOAD, .p_offset = at, .p_vaddr = r[i].start,
			.p_filesz = read ? size : 0, .p_memsz = size, .p_align = PAGE,
			.p_flags = (r[i].prot & PROT_READ ? PF_R : 0) |
				   (r[i].prot & PROT_WRITE ? PF_W : 0) |
				   (r[i].prot & PROT_EXEC ? PF_X : 0),
		};
		at += ph[1 + i].p_filesz;
	}
	off_t size = at;
	Elf64_Ehdr eh = {
		.e_ident = { ELFMAG0, ELFMAG1, ELFMAG2, ELFMAG3, ELFCLASS64, ELFDATA2LSB,
			     EV_CURRENT, ELFOSABI_NONE },
		.e_type = ET_CORE, .e_machine = MACHINE, .e_version = EV_CURRENT,
		.e_phoff = sizeof(Elf64_Ehdr), .e_ehsize = sizeof(Elf64_Ehdr),
		.e_phentsize = sizeof(Elf64_Phdr), .e_phnum = nph,
	};
	if (ph[0].p_offset + notes_len > ci->limit) {
		errno = EFBIG;          /* (not even the registers fit) */
		goto out_ph;
	}
	if (pwrite(fd, &eh, sizeof(eh), 0) != sizeof(eh) ||
	    pwrite(fd, ph, nph * sizeof(*ph), sizeof(eh)) != (ssize_t)(nph * sizeof(*ph)) ||
	    pwrite(fd, notes, notes_len, ph[0].p_offset) != (ssize_t)notes_len)
		goto out_ph;

	/* The memory: chunks of zeroes are left as holes. */
	if ((uint64_t)size > ci->limit)
		size = ci->limit;
	for (size_t i = 1; i < nph; i++) {
		for (uint64_t done = 0; done < ph[i].p_filesz; ) {
			off_t to = ph[i].p_offset + done;
			size_t n = ph[i].p_filesz - done < CHUNK ? ph[i].p_filesz - done : CHUNK;
			if (to >= size)
				break;
			long err = sys_core(CORE_READ, h, buf, n, ph[i].p_vaddr + done);
			if (err < 0) {
				errno = -err;
				goto out_ph;
			}
			if (to + (off_t)n > size)
				n = size - to;
			if (!all_zero(buf, n) && pwrite(fd, buf, n, to) != (ssize_t)n)
				goto out_ph;
			done += n;
		}
	}
	if (ftruncate(fd, size) < 0)
		goto out_ph;
	ret = size;
out_ph:
	free(ph);
out:
	free(r);
	free(t);
	return ret;
}

static void dump(int h, const struct core_info *ci)
{
	char path[PATH_MAX], why[64];
	const char *s = strsignal(ci->sig);
	bool dumped = false;

	if (ci->code > 0 && ci->code < 0x80)
		snprintf(why, sizeof(why), "%s at %#llx", s, (unsigned long long)ci->addr);
	else
		snprintf(why, sizeof(why), "%s", s);
	snprintf(path, sizeof(path), "%s/%s.%d.core", dir, ci->name, ci->pid);
	/* (One there already is an earlier process's of that pid: replaced.) */
	unlink(path);
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	off_t size = -1;
	if (fd >= 0) {
		uid_t uid = ci->credchanged ? 0 : ci->uid;
		gid_t gid = ci->credchanged ? 0 : ci->gid;
		if (fchown(fd, uid, gid) == 0)
			size = write_core(fd, h, ci);
		int e = errno;
		if (close(fd) < 0 && size >= 0)
			size = -1;
		else
			errno = e;
		if (size < 0) {
			e = errno;
			unlink(path);
			errno = e;
		}
	}
	if (size >= 0) {
		dumped = true;
		syslog(LOG_NOTICE, "%s[%d] (uid %u): %s: core dumped to %s (%lld KiB%s)",
		       ci->name, ci->pid, ci->uid, why, path, (long long)(size + 1023) / 1024,
		       (uint64_t)size == ci->limit ? ", cut short by its limit" : "");
	} else {
		syslog(LOG_WARNING, "%s[%d] (uid %u): %s: no core: %s: %s",
		       ci->name, ci->pid, ci->uid, why, path, strerror(errno));
	}
	sys_core(CORE_DONE, h, (void *)(uintptr_t)dumped, 0, 0);
}

int main(int argc, char **argv)
{
	int c;

	while ((c = getopt(argc, argv, "d:")) != -1) {
		switch (c) {
		case 'd':
			dir = optarg;
			break;
		default:
			fprintf(stderr, "usage: coredumpd [-d directory]\n");
			return 2;
		}
	}
	openlog("coredumpd", LOG_PID, LOG_DAEMON);
	mkdir(dir, 0755);
	int ep = sys_endpoint_create();
	long err = ep < 0 ? ep : sys_core(CORE_WATCH, ep, (void *)1, 0, 0);
	if (err < 0) {
		fprintf(stderr, "coredumpd: %s\n", err == -EBUSY ? "another one runs" :
			strerror(-err));
		return 1;
	}
	for (;;) {
		struct core_info ci;
		int h;
		while ((h = sys_core(CORE_TAKE, 0, &ci, 0, 0)) >= 0) {
			dump(h, &ci);
			sys_handle_close(h);
		}
		struct ipc_msg m = { 0 };
		while (ipc_recv(ep, &m) < 0 || IPC_LABEL(m.tag) != IPC_LABEL_NOTIFY)
			continue;
	}
}
