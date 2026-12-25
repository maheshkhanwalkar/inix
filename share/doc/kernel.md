# The kernel

The kernel is about 9,000 lines of C and assembly:

- `sys/kern`: the machine-independent half;
- `sys/vm`: memory;
- `sys/dev`: the boot consoles and ACPI;
- `sys/arch/amd64`, `sys/arch/arm64`: the machine-dependent half.

It does five things: memory, threads, interrupts, message passing, and
the handles that name kernel objects.  Message passing has a document
of its own, [ipc.md](ipc.md).

## Design choices

- **A big kernel lock.**  The kernel takes one lock on entry and holds
  it until it returns to user mode or switches thread
  (`sys/kern/kern_lock.c`).  It is a ticket lock owned by a CPU, not a
  thread: a switch inside the kernel hands it to the next thread.  The
  kernel isn't preemptible.  With so little in the kernel the lock is
  held briefly, and every kernel path can be read as single-threaded.
  The cost is that a long operation, such as loading a large program,
  delays other CPUs that want the lock.
- **Demand-zero memory, but no paging.**  Anonymous memory gets a
  zeroed page the first time it is touched (`sys/vm/vm_map.h`), so a
  large mapping costs nothing until used.  Nothing is ever written out
  to disk.  The kernel never takes a page fault on user memory: it
  reaches it only through `copyin`, `copyout` and `vm_copy`, which
  walk the page tables and fill in pages not touched yet.
- **No fork.**  Processes are made from an ELF image by `spawn`.  The
  parent chooses the child's handles, credentials, process group and
  priority.
- **Static, bounded tables.**  Threads have a fixed table (4096 by
  default), handle tables grow to 4096 entries, and small kernel
  objects come from per-size free lists that are never returned to the
  page allocator.

## Boot

The loader passes a `struct bootinfo` (`sys/sys/bootinfo.h`) with:

- the memory map;
- the framebuffer;
- the ACPI RSDP;
- the initrd's place;
- the kernel's physical base;
- the time of day.

`kmain` (`sys/kern/init_main.c`) then:

1. copies the boot information into the kernel;
2. sets up the boot CPU (`arch_early_init`: descriptor tables, traps,
   the serial console);
3. starts the page allocator, builds the kernel's own page tables and
   reclaims the loader's memory;
4. starts the framebuffer console for kernel messages;
5. brings up the CPU's devices (`cpu_startup`: the local APIC, the I/O
   APIC from ACPI's MADT, the clock);
6. sets up threads, futexes and the scheduler;
7. wakes the other CPUs (INIT-SIPI-SIPI, through the real-mode
   trampoline in `mptramp.S`);
8. turns the IOMMUs on, blocking every device's DMA (see IOMMUs);
9. loads init from the initrd, with driver rights and device resources
   for the whole machine;
10. becomes the boot CPU's idle thread.

The kernel's own messages go to a ring buffer, which `dmesg` reads
(`SYS_klog_read`), and to the serial line and framebuffer.  Once the
console server takes the screen it calls `console_release`, and the
framebuffer console then shows nothing but a panic.

## Memory

The virtual address space, the same on amd64 and arm64
(`sys/arch/*/include/vmparam.h`; on arm64 the user half is TTBR0's and
the kernel half TTBR1's):

| Address | What |
|---|---|
| `0x0000000000001000` | user space starts (programs are linked at 4 MiB) |
| `0x0000100000000000` | where `vm_alloc` and mappings go |
| `0xffff800000000000` | all of physical memory, mapped (the direct map) |
| `0xffffc00000000000` | the kernel's virtual area, for device registers |
| `0xffffffff80000000` | the kernel image |

- **Physical pages** come from a buddy allocator (`sys/vm/vm_phys.c`),
  with one byte of bookkeeping per page.  Free lists are threaded
  through the free pages themselves, by way of the direct map.
- **Kernel objects** come from `kmem` (`sys/kern/subr_kmem.c`):
  power-of-two size classes with free lists, refilled a page at a time.
  Larger requests go to the buddy allocator.
- **Page tables** (`sys/arch/amd64/amd64/pmap.c`) are reached through
  the direct map.  The kernel half of every PML4 points at the same
  256 PDPT pages, made once at boot, so kernel mappings appear in
  every address space.  (arm64's kernel half has tables of its own,
  in TTBR1, the same for every address space: `sys/arch/arm64/arm64/pmap.c`.)
  Switching address spaces flushes the TLB's user entries on amd64,
  which uses no PCIDs.  On arm64 each address space has an ASID, so
  the TLB keeps every one's entries apart and nothing is flushed.  Ids
  are given out in generations, and the TLBs are flushed when one is
  used up.
- **Address spaces** (`sys/vm/vm_map.c`) are a pmap and a sorted list
  of regions.  There are four kinds of region:
  - anonymous memory, demand-zero;
  - device memory (not owned);
  - DMA memory (physically contiguous, for drivers);
  - a memory object's pages (shared).

  `vm_protect` changes a region's protection within the most it was
  given, and changing part of a region splits it.
- **Demand zero.**  A page fault on a page not present, in anonymous
  memory whose protection allows the access, maps a zeroed page and
  the thread goes on (`vm_fault`); `vm_copy` does the same when the
  kernel touches the page first.  Memory is still charged, against
  `RLIMIT_AS` and the domain's limit, when it is mapped: limits hold
  what a process may come to use, and `mmap` is where it hears no.
  The machine's free memory isn't reserved, though: a page that can't
  be had when first touched is a `SIGBUS` (or `ENOMEM` from a call).
  A process's `memory` in `/proc/N/status` is what it has mapped;
  `resident` is how much of that is in memory.
- **Memory objects** (`sys/sys/memobj.h`) are pages that several
  processes map, by passing the handle.  A handle whose badge has
  `MEMOBJ_RDONLY` maps only read-only, however far it is passed on.
  libc builds `memfd_create`, `mmap(MAP_SHARED)` and process-shared
  futexes on them.

## Processes and threads

A process (`sys/sys/proc.h`) is:

- an address space;
- a handle table;
- credentials;
- signal state;
- timers;
- a process group;
- threads;
- which of its handles is its namespace, as libc says (`proc_setns`).
  The kernel only keeps the number, for the VFS to ask (`proc_ns`) when
  `/proc/N/ns` is read.

Each thread has its own kernel stack, with its user registers saved at
the top on entry.

Processes go through a fixed life cycle (`sys/kern/kern_proc.c`):

```
proc_create -> threads run -> proc_exit -> last thread gone
            -> proc_zombie -> last handle to it closed -> proc_free
```

- `proc_exit` may be called by any thread of the process, or by a
  killer.  It marks every thread for death and closes the process's
  handles.  The address space goes only with the last thread, since
  other CPUs may still be running on it.  A thread marked for death
  makes no more system calls.
- A process is waited for through a handle to it (`wait`, `waitpid`).
  A zombie lasts until the last handle is closed.
- `proc_watch` sends a notification to an endpoint when a process
  dies, so a server can watch its children while it serves.
- `ipc_watch` does the same for the process behind a call being
  answered, so a server learns when a client has died without saying
  goodbye.

Threads (`sys/kern/kern_thread.c`) are named by a thread id: the index
into the thread table, plus a generation in the upper bits, so a stale
id never matches the thread that later reuses the slot.  Ids stay below
2^30, as Linux's futex-based locks expect.  New threads come from
`thread_create`, or from `clone` for libc's pthreads, which also takes
the TLS pointer and the word to clear and wake at exit
(`set_tid_address`).

## Scheduling

Each CPU has a run queue of 32 FIFO lists, one per priority, and a
bitmap of the non-empty ones, so picking a thread is a find-first-set
(`sys/kern/kern_sched.c`).  Lower numbers run first:

| Priority | Who |
|---|---|
| 8 | drivers |
| 12 | servers |
| 16 | everything else |

Only a process with driver rights may spawn above 16.

A thread runs for a time slice (5 ticks) before others of its priority
get a turn.  A more urgent thread preempts as soon as it becomes
runnable.  A thread that yields, or whose slice runs out, keeps its
CPU if nothing as urgent is waiting there.  Threads stay on the CPU
they last ran on, and an idle CPU steals work from the others.  IPC often bypasses the scheduler: a call
to a waiting server switches straight to it (see [ipc.md](ipc.md)).

## The clock

The TSC gives the time since boot (`nanouptime`), and each CPU's local
APIC timer gives the clock interrupt (`sys/arch/amd64/amd64/clock.c`).
Both are calibrated against the PIT at boot, for 20 ms.  Under a
hypervisor that leaves the TSC's rate off by as much as 0.1%, so after
two seconds the kernel measures it again against the ACPI power
management timer, as Linux does, and goes on at that rate.  The timer
is set for the next tick (100 Hz), or for the first sleeper's wakeup if
that comes sooner, so sleeps end when they should.  On arm64 the generic timer does
both: its counter is the time, and each CPU's virtual timer the clock
interrupt (`sys/arch/arm64/arm64/clock.c`).

The time of day starts as the loader's, from the firmware, in whole
seconds.  For the first seconds the kernel watches the CMOS clock for
the start of a second, and corrects the time of day from it.

The kernel keeps the time of day (`realtime`), but changes it only as
the time server tells it (`clock_adjust`, `<sys/clock.h>`): timed alone
may, a right init gives it (`SPAWN_CLOCK`), and decides for everyone
else (see [userland.md](userland.md)).  The clock steps, or slews: runs
500 ppm fast or slow until the change is made up, as a function of
`nanouptime`, so it needs no ticking and never goes back.  Timers set
for a time of day move when the clock steps.  As BSD's kernels do, the
kernel writes the time to the hardware clock (`resettodr`): the CMOS
clock on amd64, QEMU virt's PL031 on arm64.  It does so when the clock
steps, every half hour while timed says it is synchronized, and at
reboot if it was ever set.

`sys/kern/kern_clock.c` also runs the timed events:

- sleeping threads;
- IPC receive deadlines;
- each process's interval timer (`setitimer`);
- each process's POSIX timers (`timer_create`), which send a signal
  to the process or one of its threads.

## Handles

Kernel objects are named by handles: small integers indexing a
per-process table (`sys/sys/kobj.h`, `sys/kern/kern_handle.c`).  There
are four kinds of object:

- processes;
- endpoints;
- device resources;
- memory objects.

Objects are reference-counted, one reference per handle.  Every handle
carries a *badge*, a 64-bit value set when the handle is made and never
changed after.

- `handle_dup(h, badge, flags)` copies a handle.  Only an unbadged
  handle, the endpoint owner's, may set a new badge; a copy of a badged
  handle keeps its badge.  So a server can give out handles to its
  endpoint knowing their holders can't forge one another's.  With
  `HANDLE_WATCH` the kernel counts the badge's handles and tells the
  owner when none are left.  With `HANDLE_WEAK` the copy isn't counted:
  it reaches the object without keeping it.
- `handle_close(h)` drops one.  At exit every handle is closed.
- A handle moves in a message (`IPC_TAG_HANDLE`), keeping its badge.
  A call copies it; a reply moves it (the sender's is closed, delivered
  or not).
- A spawned child gets the handles its parent lists, in slots 1 to n.
  libc names them (`startup_handle("ns")`).

[ipc.md](ipc.md) covers endpoints and badges in use.

## System calls

There are 71 (`sys/sys/syscall.h`).  Each handler lives with what it
works on; `sys/sys/sysproto.h` says where.  Handlers get the trap
frame, fetch their arguments with `frame_arg`, and copy user memory
with `copyin`/`copyout`.  The return value is a result or a negative
errno.

| Group | Calls |
|---|---|
| processes | `spawn`, `exit`, `wait`, `waitpid`, `proc_kill`, `proc_watch`, `proc_info`, `proc_info_in`, `getpid`, `getpgid` |
| threads | `thread_create`, `thread_exit`, `clone`, `set_tls`, `set_tid_address`, `yield`, `sleep` |
| memory | `vm_alloc`, `vm_free`, `vm_protect`, `vm_map_phys`, `vm_alloc_dma`, `memobj_create`, `memobj_size`, `memobj_resize`, `vm_map_obj` |
| handles | `handle_close`, `handle_dup`, `badge_released`, `proc_setns`, `proc_ns` |
| IPC | `endpoint_create`, `ipc_call`, `ipc_recv`, `ipc_reply`, `ipc_reply_recv`, `ipc_notify`, `ipc_watch`, `ipc_cred`, `ipc_setcred` |
| devices | `devres_create`, `devres_info`, `vm_map_phys`, `ioport_enable`, `irq_bind`, `irq_bind_msi`, `bootinfo`, `console_release` |
| credentials | `getcred`, `setcred` |
| signals | `kill`, `tkill`, `sigaction`, `sigprocmask`, `sigreturn`, `sigpending`, `sigsuspend`, `sigtimedwait`, `sigaltstack` |
| time | `clock`, `realtime`, `clock_adjust`, `getitimer`, `setitimer`, `timer_create`, `timer_settime`, `timer_gettime`, `timer_getoverrun`, `timer_delete` |
| other | `futex`, `getrandom`, `sysinfo`, `klog_read`, `reboot`, `debug_write` |

User code calls them through `<inix/sys.h>`, thin wrappers that return
the kernel's result as it is.  Programs don't call them directly: libc
does (see [libc.md](libc.md)).

## Devices

Drivers are user processes.  They reach hardware only through *device
resources* (`sys/sys/devres.h`, `sys/kern/kern_devres.c`), kernel
objects for a range of one kind:

| Kind | Used by | For |
|---|---|---|
| `DEVRES_MEM` | `vm_map_phys` | memory-mapped registers, a framebuffer |
| `DEVRES_PORT` | `ioport_enable` | I/O ports |
| `DEVRES_IRQ` | `irq_bind`, `irq_bind_msi` | interrupt lines, or MSI vectors |
| `DEVRES_PCI` | `vm_alloc_dma` | PCI functions (`segment << 16 \| requester id`), for their DMA |

- **Where they come from.**  The kernel gives init one resource of each
  kind covering everything.  Whoever holds a resource can make a
  smaller one with `devres_create` and pass it on.  init gives each
  driver its own registers, and pci gives the PCI drivers theirs.
- **No RAM.**  `vm_map_phys` never maps RAM; the initrd, read-only, is
  the one exception.  So no driver reaches the kernel's or another
  process's memory through the CPU.
- **I/O ports.**  These go by each CPU's TSS I/O permission bitmap,
  loaded with the running process's ports
  (`sys/arch/amd64/amd64/iomap.c`).  User code runs at IOPL 0, so it
  can't turn interrupts off.
- **Interrupts.**  An interrupt becomes a notification on the endpoint
  the driver bound it to: a message, received like any other.
- **Driver rights.**  The `SPAWN_DRIVER` flag gives a process the right
  to DMA memory without an IOMMU (below) and the boot information.
  Only a process that has these rights can pass them on.
- **DMA.**  `vm_alloc_dma` gives DMA memory for one PCI function,
  named by a `DEVRES_PCI` device resource (which pci gives its driver).
  Where an IOMMU confines that function, the memory is mapped for it,
  and nothing else is: having the resource is permission enough.
  Without one, the device could reach all of memory, so only a process
  with driver rights may, and the DMA drivers (ahci, nvme, e1000) are trusted
  with the whole machine.  See IOMMUs, below.

### IOMMUs

An IOMMU translates each DMA address a device sends through page
tables of its own, chosen by the device's requester id.  The kernel
drives Intel's VT-d (`sys/arch/amd64/amd64/dmar.c`, from ACPI's DMAR
table) and AMD's AMD-Vi (`amdvi.c`, from IVRS); `sys/dev/iommu/iommu.c`
does the rest.

- **Blocked by default.**  At boot, before init, every unit is turned
  on with no device given anything: a device's DMA is blocked until
  its driver gets DMA memory for it.  Only the memory the firmware says
  devices go on using (RMRR, IVMD: a framebuffer being scanned out, USB
  keyboards it emulates) is mapped for them first.
- **Identity mapped.**  A device's domain maps its DMA memory at its
  own physical address, so drivers give devices physical addresses
  with or without an IOMMU.  Memory freed is unmapped, and the unit's
  caches flushed, before the pages are used again.
- **Aliases.**  Devices behind a PCIe-to-PCI or conventional bridge
  can send DMA under the bridge's requester id; they share a domain.
- **Faults** are read 10 times a second (`hardclock`) and reported:
  `iommu: ...: device 00:04.0: blocked DMA read at 0x100000`.
- **What is confined** is said at boot, as is any device a unit does
  not cover.  `sysinfo`'s `iommu` says which kind, if any.
- **Off.**  `CONFIG_IOMMU=n` builds a kernel without them, for firmware
  whose tables are wrong; the drivers then need driver rights for DMA.

Only PCI segment 0 is supported, there is no interrupt remapping, and
a domain lives as long as the system does.

## Credentials

Each process has a user id, a group and up to 16 supplementary groups
(`sys/sys/ucred.h`).  A child gets its parent's, or others its parent
chooses if the parent is root.  The kernel checks credentials in only
four places:

- only root may change its own (`setcred`);
- only the machine's root may change those of a process calling it
  (`ipc_setcred`, which is how authd makes login a user);
- only the machine's root may restart the machine (`reboot`);
- only root, or someone of the same user, may signal a process (one
  it can see: below).

Everything else is up to servers, which ask who is calling with
`ipc_cred`.  See [security.md](security.md).

## Process domains

A namespace limits what a process can name, but not the kernel's own
calls, which take pids.  A *process domain* (`struct domain`,
`sys/sys/proc.h`, `sys/kern/kern_proc.c`) limits those, as a BSD jail
does:

- **Where.**  A process is in its parent's domain, or, spawned with
  `SPAWN_ISOLATE`, in a new one nested in it.  Domain 0 is the system's
  (init's and every server's).  A domain is counted by its processes
  and the domains nested in it, and freed with the last.
- **What it sees.**  A process sees the processes of its own domain
  and of those nested in it, and no others.  The others aren't there:
  `proc_info` skips them (a parent outside shows as pid 0), `kill`
  and `tkill` give `ESRCH`, and so do `getpgid` and a process group in
  `spawn`.  A process's handles are still its own to use, as ever.
- **Root.**  The domain's id is in the credentials (`cred.domain`),
  which the kernel sets and nobody else can.  The *machine's root* is
  root in domain 0 (`cred_is_root`), and only it may restart the
  machine and change a caller's credentials.  Root in a domain may still
  become any user there (`setcred` keeps the domain), and signal any of
  the domain's processes.
- **Servers** ask `cred_is_root` wherever root may do more than others,
  so root in a domain is an ordinary user to them (see
  [security.md](security.md)).  procfs and the VFS, which answer for
  processes by pid, ask the kernel as their caller's domain sees them
  (`proc_info_in`, for domain 0's processes only).

`ns -j` runs a command in a domain of its own, and only with `-n`:
root there is still root to the files it can name, so a jail is given
its files rather than all of its maker's.  jail(8) does the same, and
can give the jail a network of its own (see networking.md).

## Resource limits

`sys/sys/rlimit.h`, `sys/kern/kern_resource.c`.  There are two kinds.

**A process's** are POSIX's rlimits: inherited, lowered at will, soft
limits raised up to the hard ones, hard ones raised only by root
(`SYS_rlimit`, for our own process only).  The kernel enforces:

- `RLIMIT_CPU`: the clock marks a thread whose process has a limit,
  and it looks at its process's CPU time on its way back to user mode:
  `SIGXCPU` at the soft limit, and each second after, `SIGKILL` at the
  hard one;
- `RLIMIT_AS`: the memory a process maps (`vs_maxsize`);
- `RLIMIT_STACK`: the main thread's stack, set up at spawn (256 KiB to
  256 MiB);
- `RLIMIT_NPROC`: threads of the process's user, counted for each user
  (`struct uidinfo`) as threads come and go and credentials change.  As
  on Linux it counts threads, so it stops thread bombs too.  The
  machine's root isn't held to it.

libc holds new descriptors to `RLIMIT_NOFILE`.  The others are kept
but not enforced.  A session starts with the limits `/etc/limits`
gives its user (limits(5)), set by `auth_session` in login and su.

**A domain's** limit what all of its processes, and those of domains
nested in it, have together: memory, processes and threads
(`struct domain_limits`).  They're set as the domain is made
(`spawn_args.limits`, with `SPAWN_ISOLATE`) and never change; a
process reads its domain's with `SYS_domain_info`.  Each count is kept
in the domain and every domain around it, and checked against every
limit on the way up, so a nested domain can't get past its jail's.
Memory counted is what a process maps of its own (anon and DMA, as
`vs_domain` says) and memory objects, charged to the domain they were
made in for as long as they last, wherever they're mapped.  The
kernel's own memory for a process isn't counted, but processes and
threads are, which bounds it.

The credentials also say whom a process is charged to
(`cred.charged`, set by `cred_place`): its user, in domain 0; in a
domain, whoever made the outermost domain around it (or that domain
itself, as `CHARGED_DOMAIN | id`, if the machine's root made it).
Servers count their per-user shares by it (see security.md).

CPU time is counted at each switch (`account` in `kern_sched.c`):
the leaving thread's time goes to it and to its process, and a
process's, with its children's, goes to its parent when it becomes a
zombie.  User and system time aren't told apart.

## Signals

Signals follow Linux's numbers, flags and structures, so musl's code
fits as it is (`sys/sys/signal.h`, `sys/kern/kern_sig.c`).

- **Sending.**  A signal goes to a process (`kill`, also to a group)
  or to one thread (`tkill`).  Its action is taken at once if it
  terminates or stops the process.  Otherwise it is marked pending, and
  a thread that doesn't block it takes it on its way back to user mode.
- **Interrupting.**  A thread waiting in the kernel is woken with
  `EINTR`.  The IPC calls and `wait` are made again if the handler has
  `SA_RESTART`, or if no handler ran.
- **Handlers.**  A handler runs in a frame the kernel builds on the
  user stack, or on the alternate signal stack (`cpu_sendsig`).  The
  handler returns through libc's restorer to `sigreturn`.
- **Stopping.**  `SIGSTOP`, `SIGTSTP`, `SIGTTIN` and `SIGTTOU` stop the
  process: its threads wait in `userret` until `SIGCONT`.  Stopping
  interrupts nothing.
- **Interrupted IPC.**  A signal never makes a server do something
  twice.  An interrupted call that a server is already working on
  waits for the server to answer it or set it aside first (see
  [ipc.md](ipc.md)).

## Futexes

`futex` (`sys/kern/kern_futex.c`) is Linux's `FUTEX_WAIT` and
`FUTEX_WAKE`, with bitsets.  A sleeper waits on a hashed queue, keyed by
the word's address:

- for a private futex, the address in its own address space;
- for a shared one, the physical address, the same in every process
  that maps the word.

The check of the word and the queueing are done under the kernel lock,
as are wakeups, so no wakeup is lost.  An uncontended lock makes no
system call.

## Random numbers

`getrandom` uses the CPU's generator (RDRAND) when it has one.
Otherwise it uses a state stirred with the cycle counter and the clock,
which is good enough for hash seeds but not for cryptography; the
kernel says so once.
