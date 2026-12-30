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
#include <sys/kobj.h>
#include <sys/notifyvar.h>
#include <sys/signalvar.h>
#include <sys/time.h>
#include <sys/timervar.h>
#include <sys/rlimit.h>
#include <sys/ucred.h>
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
struct endpoint;

TAILQ_HEAD(threadq, thread);

struct thread {
	struct md_thread td_md;         /* machine dependent state (registers) */
	struct proc *td_proc;
	uint32_t td_tid;                /* global thread id (see kern_thread.c) */
	enum thread_state td_state;
	int td_prio;
	struct cpu *td_cpu;             /* CPU it runs or last ran on */

	TAILQ_ENTRY(thread) td_runq;    /* run queue or wait queue linkage */
	struct threadq *td_waitq;       /* wait queue we are blocked on, if any */
	int td_wait_result;             /* set by whoever wakes us */
	LIST_ENTRY(thread) td_plist;    /* the process's thread list */

	void *td_kstack;                /* bottom of the kernel stack */
	struct trap_frame *td_frame;    /* user registers, at the stack top */

	uint64_t td_runtime;            /* ns of CPU time, to its last switch out */
	bool td_cpucheck;               /* look at RLIMIT_CPU on the way to user mode */
	uint64_t td_wakeup;             /* timed sleep: wakeup time in ns */
	TAILQ_ENTRY(thread) td_sleepq;
	bool td_sleeping;
	bool td_killed;                 /* exit at the next return to user */
	uint32_t td_restart;            /* the system call to make again (EINTR), or 0 */
	sigset_t td_sigmask;            /* signals this thread blocks */
	sigset_t td_sigpending;         /* sent to this thread (tkill, faults), not yet taken */
	sigset_t td_sigwait;            /* sigtimedwait: blocked, but wake us */
	sigset_t td_oldmask;            /* sigsuspend: the mask to go back to */
	bool td_oldmask_set;
	struct ksiginfo td_siginfo[NSIG]; /* about each signal in td_sigpending */
	uintptr_t td_altstack;          /* sigaltstack: the alternate stack, or 0 */
	size_t td_altstack_size;
	uintptr_t td_futex;             /* the futex we sleep on (kern_futex.c), or 0, */
	const void *td_futex_space;     /* ... in this address space (NULL: physical) */
	uint32_t td_futex_bits;         /* ... for wakes with these bits (FUTEX_WAKE_BITSET) */
	uintptr_t td_cleartid;          /* zeroed, and woken as a futex, when we exit */

	uint64_t td_ipc_badge;          /* IPC: badge of the handle we are sending through */
	uint64_t td_ipc_token;          /* IPC: the reply token of our call (see kern_ipc.c) */
	uint32_t td_ipc_calls;          /* IPC: calls made, for the tokens */
	uint32_t td_ipc_server;         /* IPC: the thread that took our call (tid), or 0 */
	uint32_t td_ipc_taken;          /* IPC: its td_ipc_recvs when it took it */
	bool td_ipc_intr_held;          /* IPC: an interrupt waits for the server */
	uint32_t td_ipc_recvs;          /* IPC server: receives begun where it takes calls */
	struct endpoint *td_ipc_from;   /* IPC server: where it last took a call (only compared) */
	bool td_ipc_holds;              /* IPC server: callers' interrupts may wait for us */

	void (*td_kfunc)(void *);       /* kernel threads: entry point */
	void *td_karg;
	char td_name[16];
};

/* p_flags */
#define P_DRIVER   0x1              /* may have DMA memory and urgent priorities;
					devices need resources (<sys/devres.h>) */
#define P_EXITING  0x2              /* exit in progress, threads are dying */
#define P_ZOMBIE   0x4              /* all threads gone, exit status available */
#define P_STOPPED  0x8              /* stopped (SIGSTOP...): threads wait in userret */
#define P_STOPNOTE 0x10             /* a stop not yet reported by SYS_wait */
#define P_CONTNOTE 0x20             /* a continue not yet reported by SYS_wait */
#define P_WAITED   0x40             /* its exit was reported by SYS_waitpid */
#define P_CLOCK    0x80             /* may change the time of day (SPAWN_CLOCK) */
#define P_EXEC     0x100            /* a thread execs: the others are dying */
#define P_VFORK    0x200            /* a vfork child, on its parent's memory */
#define P_DUMPING  0x400            /* frozen, for its core to be dumped (<sys/core.h>) */
#define P_CORETAKEN 0x800           /* ... and the dumper has it */
#define P_CREDCHANGED 0x1000        /* its credentials changed since it exec'd */

/* An endpoint to notify when a process exits (proc_watch, ipc_watch). */
struct proc_watch {
	struct proc_watch *next;
	struct kobj *ep;
	uint64_t bits;
};
#define PROC_WATCH_MAX  16              /* endpoints watching one process */

/*
 * A process domain: the processes a process can see and signal (by pid:
 * its handles are its to use) are those in its domain and the domains
 * nested in it.  A process is in its parent's, or in a new one nested in
 * it (SPAWN_ISOLATE).  Root in any domain but domain0 is not the
 * machine's root (<sys/ucred.h>).  Counted by its processes and nested
 * domains.
 */
struct domain {
	uint32_t d_id;
	int d_refs;
	struct domain *d_parent;
	struct domain_limits d_limit;   /* (0: none of its own) */
	struct domain_limits d_used;    /* what it and the domains in it have */
	uint32_t d_charged;             /* who is charged for it (<sys/ucred.h>) */
};

extern struct domain domain0;

/* Is 'of' domain d or nested in it? */
bool domain_sees(const struct domain *d, const struct domain *of);
/* A new domain nested in d, made by maker, counted once; NULL if out of memory. */
struct domain *domain_new(struct domain *d, const struct cred *maker);
/* Set cr's domain, and whom it is charged to, for a process in d. */
void cred_place(struct cred *cr, const struct domain *d);
void domain_put(struct domain *d);

struct proc {
	struct kobj p_kobj;             /* must be first: processes are kernel objects */
	int p_pid;
	int p_ppid;
	unsigned p_flags;
	int p_status;                   /* exit status */
	struct vmspace *p_vmspace;      /* NULL for the kernel */
	struct pmap *p_pmap;
	LIST_HEAD(, thread) p_threads;
	int p_nthreads;
	struct handle *p_handles;
	int p_nhandles;
	struct threadq p_waiters;       /* threads in SYS_wait on us */
	struct threadq p_childq;        /* our threads in SYS_waitpid, for our children */
	struct ktimer p_itimer;         /* ITIMER_REAL */
	struct ktimer *p_timers[TIMER_MAX]; /* timer_create's, by id (NULL: free) */
	struct threadq p_stopq;         /* our threads, while we are stopped */
	struct threadq p_lastq;         /* our thread in exec, until it is the only one */
	struct threadq p_vforkq;        /* P_VFORK: our parent's thread, until we let go */
	int p_stopsig;                  /* what stopped us */
	int p_coresig;                  /* P_DUMPING: what we die of, */
	struct ksiginfo p_coreinfo;     /* ... sent as this, */
	uint32_t p_coretid;             /* ... hitting this thread (0: none) */
	struct threadq p_callers;       /* IPC callers waiting for our reply */
	struct cred p_cred;             /* who the process acts for */
	struct domain *p_domain;        /* (counted; p_cred.domain is its id) */
	uint64_t p_runtime;             /* ns of CPU time its threads have had */
	uint64_t p_cruntime;            /* ... and its children's, once they are gone */
	struct krlimit p_rlimit[KRLIM_NLIMITS];  /* (<sys/rlimit.h>) */
	uint64_t p_xcpu_at;             /* CPU seconds at which to send SIGXCPU again */
	uint64_t p_klog_tat;            /* kernel log rate limit (subr_log.c) */
	unsigned p_klog_dropped;        /* ... lines dropped since the last written */
	int p_pgid;                     /* process group (for signals) */
	int p_sid;                      /* session: its leader's pid (for terminals) */
	int p_ns;                       /* the handle that is our namespace (0: none said) */
	struct sigaction p_sigacts[NSIG];
	sigset_t p_sigpending;          /* sent, not yet taken by a thread */
	struct ksiginfo p_siginfo[NSIG]; /* about each signal in p_sigpending */
	struct proc_watch *p_watches;   /* endpoints to notify when we exit */
	struct notify_set p_sigwatch;   /* ... when a signal is made pending (sig_watch) */
	LIST_HEAD(, endpoint) p_endpoints; /* endpoints we own (receive from) */
	LIST_ENTRY(proc) p_list;        /* all processes */
	struct md_proc p_md;            /* machine dependent state */
	char p_name[16];
};

LIST_HEAD(proclist, proc);
extern struct proclist allproc;
extern unsigned nprocs, nthreads;

extern struct proc proc0;           /* the kernel itself */

/* Resource limits and what is counted for them (kern_resource.c). */
int domain_charge_mem(struct domain *d, size_t bytes);      /* 0, or -ENOMEM */
void domain_uncharge_mem(struct domain *d, size_t bytes);
void domain_count_proc(struct domain *d, int n);
int domain_proc_check(const struct domain *d);              /* 0, or -EAGAIN */
void rlimit_init(struct proc *p);
void rlimit_clock(struct thread *td);
void rlimit_cpu(struct thread *td);
int res_thread_check(const struct proc *p);         /* 0, or -EAGAIN */
void res_thread_count(const struct proc *p, int n);
void res_set_cred(struct proc *p, const struct cred *cr);

/* CPU time in ns: of td, and of p (counting td's time since its last switch, if p's). */
uint64_t thread_runtime(const struct thread *td);
uint64_t proc_runtime(const struct proc *p);

#define curthread (this_cpu()->ci_curthread)
#define curproc   (curthread->td_proc)

/* kern_thread.c */
void thread_init(void);
struct thread *thread_alloc(struct proc *p, const char *name, int prio);
void thread_free(struct thread *td);
struct thread *thread_lookup(uint32_t tid);
struct thread *kthread_create(void (*fn)(void *), void *arg, const char *name, int prio);
void thread_exit(void) __dead;
void thread_kill(struct thread *td);
void thread_interrupt(struct thread *td);  /* stop waiting (EINTR), see userret() soon */
/*
 * Should td not start waiting (EINTR)?  It has been killed, or has a
 * signal to take.  thread_interrupt() only wakes threads already
 * blocked: a thread on its way to block, on another CPU, would miss a
 * signal sent meanwhile, so each wait a signal interrupts asks this
 * first (with the kernel lock, which senders hold too).
 */
bool thread_interrupted(const struct thread *td);
void userret(void);

/* kern_futex.c */
void futex_init(void);
/* Wake n sleepers on addr, move m more to addr2: the number woken and moved. */
/* A thread's exit cleared its tid: wake whoever waits for that, privately or shared. */
void futex_wake_exit(struct vmspace *vs, uintptr_t addr);

/* kern_proc.c */
struct proc *proc_create(const char *name, unsigned flags);
struct proc *proc_find(int pid);             /* NULL if there is none */
bool pgrp_exists(int pgid);                  /* a group we see? */
void proc_vfork_done(struct proc *p);        /* kern_fork.c: off its parent's memory */
void proc_exit(struct proc *p, int status); /* status: W_EXITCODE (<sys/wait.h>) */
void proc_zombie(struct proc *p);
void proc_alarm_clear(struct proc *p);     /* kern_clock.c: its interval timer off */

/* kern_exec.c: load an ELF image from 'src' (NULL: kernel memory) into 'to'. */
struct vmspace;
int exec_load(struct vmspace *to, struct vmspace *src, uintptr_t image, size_t len,
	      uintptr_t *entry);
int exec_setup_stack(struct proc *p, struct vmspace *to, struct vmspace *src,
		     uintptr_t startup, size_t len, uintptr_t *sp);

#endif
