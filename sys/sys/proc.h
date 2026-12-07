/*
 * Processes and threads.
 *
 * A process is an address space plus resources (handles, later); threads
 * are the schedulable entities.  Every thread has its own kernel stack,
 * at the top of which its user registers are saved on kernel entry.
 */
#ifndef _SYS_PROC_H_
#define _SYS_PROC_H_

#include <sys/cpu.h>
#include <sys/queue.h>
#include <sys/types.h>
#include <machine/proc.h>
#include <machine/vmparam.h>

#define NPRIO          32           /* priorities: 0 is the highest */
#define PRIO_DRIVER     8
#define PRIO_DEFAULT   16

#define KSTACK_ORDER    2           /* 16 KiB kernel stacks */
#define KSTACK_SIZE     (PAGE_SIZE << KSTACK_ORDER)

enum thread_state {
	TDS_RUNNABLE,                   /* on a run queue */
	TDS_RUNNING,                    /* on a CPU */
	TDS_BLOCKED,                    /* waiting for an event */
	TDS_ZOMBIE,                     /* exited, waiting to be freed */
};

struct trap_frame;
struct proc;

struct thread {
	struct md_thread td_md;         /* machine dependent state (registers) */
	struct proc *td_proc;
	uint32_t td_tid;                /* global thread id (see kern_thread.c) */
	enum thread_state td_state;
	int td_prio;
	struct cpu *td_cpu;             /* CPU it runs or last ran on */

	TAILQ_ENTRY(thread) td_runq;    /* run queue or wait queue linkage */
	LIST_ENTRY(thread) td_plist;    /* the process's thread list */

	void *td_kstack;                /* bottom of the kernel stack */
	struct trap_frame *td_frame;    /* user registers, at the stack top */

	uint64_t td_wakeup;             /* timed sleep: wakeup time in ns */
	TAILQ_ENTRY(thread) td_sleepq;
	bool td_sleeping;
	bool td_killed;                 /* exit at the next return to user */

	void (*td_kfunc)(void *);       /* kernel threads: entry point */
	void *td_karg;
	char td_name[16];
};

struct proc {
	int p_pid;
	struct pmap *p_pmap;
	LIST_HEAD(, thread) p_threads;
	int p_nthreads;
	char p_name[16];
};

extern struct proc proc0;           /* the kernel itself */

#define curthread (this_cpu()->ci_curthread)
#define curproc   (curthread->td_proc)

/* kern_thread.c */
void thread_init(void);
struct thread *thread_alloc(struct proc *p, const char *name, int prio);
void thread_free(struct thread *td);
struct thread *thread_lookup(uint32_t tid);
struct thread *kthread_create(void (*fn)(void *), void *arg, const char *name, int prio);
void thread_exit(void) __dead;
void userret(void);

#endif
