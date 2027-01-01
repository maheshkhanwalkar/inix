# Chapter 11. The Kernel

## 11.1. Synopsis

The Inix kernel is about 15,000 lines of C and assembly, half of it in
`sys/arch`.  It provides address spaces, threads, scheduling, time,
interrupts, message passing and handles, and almost nothing else.
This chapter describes each of those except message passing, which
has Chapter 12 to itself.

After reading this chapter, you will know:

- the kernel's main design decisions, and what they cost;
- how the kernel boots, and how memory is laid out and managed;
- how processes and threads are made, live and die;
- how scheduling, the clock and timers work;
- how handles name kernel objects, and how drivers reach devices,
  with and without an IOMMU;
- how credentials, process domains, resource limits, signals and
  futexes work.

Before reading this chapter, you should have read Chapter 10.

## 11.2. Design decisions

- **A big kernel lock.**  The kernel takes one lock on entry and holds
  it until it returns to user mode or switches thread
  (`sys/kern/kern_lock.c`).  It is a ticket lock owned by a CPU, not a
  thread: a switch inside the kernel hands it to the next thread.  The
  kernel is not preemptible.  With so little in the kernel, the lock is
  usually held briefly, and every kernel path can be read as
  single-threaded, which makes the kernel much easier to get right.
  The cost is that a long operation, such as loading a large program
  in `spawn`, delays other CPUs that want the lock.  The lock would be
  split only for a workload that measurably suffers.
- **Demand-zero memory, no paging.**  Anonymous memory gets a zeroed
  page the first time it is touched, so a large mapping costs nothing
  until used.  Nothing is ever written out to disk.  What the kernel
  takes back when memory runs short is servers' caches, which they
  keep in discardable memory objects (Section 11.4.5).
- **The kernel never faults on user memory.**  It reaches user memory
  only through `copyin`, `copyout` and `vm_copy`, which walk the page
  tables and fill in pages not touched yet.  So there are no fault
  handlers inside the kernel, and no partially completed copies to undo.
- **Spawn first, fork by copy-on-write.**  Processes are made from an
  ELF image by `spawn`.  The parent chooses the child's handles,
  credentials, namespace, process group and priority.  `fork`, `vfork`
  and `exec` are there for Unix programs; fork copies nothing until it
  must: the address space is shared copy-on-write, and the handle
  table is copied (Section 11.5.2).
- **Bounded tables.**  Threads have a fixed table (4096 by default),
  handle tables grow to at most 4096 entries, and small kernel objects
  come from per-size free lists that are never returned to the page
  allocator.

## 11.3. Boot

The loader passes a `struct bootinfo` (`sys/sys/bootinfo.h`): the
memory map, the framebuffer, the ACPI RSDP, the initrd's place, the
kernel's physical base, the boot partition's GUID, and the time of day
from the firmware.  `kmain` (`sys/kern/init_main.c`) then:

1. copies the boot information into the kernel;
2. sets up the boot CPU (`arch_early_init`: descriptor tables or
   exception vectors, traps, the serial console);
3. starts the page allocator, builds the kernel's own page tables, and
   reclaims the loader's memory;
4. starts the framebuffer console, which shows kernel messages from
   then on;
5. brings up the CPU's devices (`cpu_startup`: the local APIC and I/O
   APICs from ACPI's MADT on amd64, the GIC on arm64, and the clock);
6. sets up threads, futexes and the scheduler;
7. starts the other CPUs (INIT-SIPI-SIPI through the real-mode
   trampoline in `mptramp.S` on amd64; PSCI on arm64);
8. turns the IOMMUs on, blocking every device's DMA (Section 11.10);
9. loads init from the initrd, with driver rights and device resources
   for the whole machine;
10. becomes the boot CPU's idle thread.

The kernel's messages go to its message buffer (Section 11.17), which
shows them on the serial line and framebuffer.  Once the console
server takes the screen and the serial port it calls `console_release`
for each; after that the kernel writes there only a panic, which takes
them back, and the server shows the buffer's records itself.  (Two
writers on one serial port mix their output a character at a time: a
log line written in the middle of a shell's prompt broke both.)

## 11.4. Memory

### 11.4.1. The address space

The layout is the same on amd64 and arm64
(`sys/arch/*/include/vmparam.h`).  On arm64 the user half is TTBR0's
and the kernel half TTBR1's.

| Address | What |
|---|---|
| `0x0000000000001000` | user space starts (programs are linked at 4 MiB) |
| `0x0000100000000000` | where `vm_alloc` and mappings go |
| `0xffff800000000000` | all of physical memory, mapped: the *direct map* |
| `0xffffc00000000000` | the kernel's virtual area, for device registers |
| `0xffffffff80000000` | the kernel image |

### 11.4.2. Physical memory and kernel objects

- **Physical pages** come from a buddy allocator (`sys/vm/vm_phys.c`)
  with one byte of bookkeeping per page.  Free lists are threaded
  through the free pages themselves, by way of the direct map.
- **Kernel objects** come from `kmem` (`sys/kern/subr_kmem.c`):
  power-of-two size classes with free lists, refilled a page at a time.
  Larger requests go to the buddy allocator.

### 11.4.3. Page tables and the TLB

Page tables (`sys/arch/amd64/amd64/pmap.c`, `sys/arch/arm64/arm64/pmap.c`)
are reached through the direct map.  On amd64, the kernel half of every
PML4 points at the same 256 PDPT pages, made once at boot, so kernel
mappings appear in every address space without copying.  On arm64 the
kernel half lives in TTBR1, the same for every address space.

Switching address spaces flushes the TLB's user entries on amd64,
which uses no PCIDs.  On arm64 each address space has an ASID, so the
TLB keeps every address space's entries apart and nothing is flushed;
ASIDs are given out in generations, and the TLBs are flushed when one
is used up.  TLB shootdowns are IPIs on amd64; arm64's broadcast TLB
instructions reach every CPU by themselves.

### 11.4.4. Address spaces

An address space (`sys/vm/vm_map.c`) is a pmap and a sorted list of
regions.  There are four kinds of region:

- anonymous memory, demand-zero, or a private copy of a memory object;
- device memory (not owned);
- DMA memory (physically contiguous, for drivers);
- a memory object's pages (shared).

`vm_protect` changes a region's protection within the most it was
given, and changing part of a region splits it.  `vm_remap` makes a
region shorter, or a memory object's longer, mapping more of the
object elsewhere (`mremap`).  `vm_discard` frees a range's anonymous
pages, which are zero again when next touched (a copy's, its object's
page again), as `madvise`'s `MADV_DONTNEED`; a shared mapping's pages
stay, being the object's.

A page fault on a page not present, in anonymous memory whose
protection allows the access, maps a zeroed page and the thread goes
on (`vm_fault`); `vm_copy` does the same when the kernel touches the
page first.  A write to a page shared copy-on-write (after `fork`,
Section 11.5.2) faults too, as the page is read-only, and gives the
writer a copy of its own; `vm_copy` again does the same for the
kernel's writes.  Memory is charged, against `RLIMIT_AS` and the domain's
limit (Section 11.13), when it is mapped, so the limits are commit
limits and `mmap` is where a process hears no.  The machine's free
memory is not reserved, though: a page that cannot be had when first
touched raises `SIGBUS`, or fails a system call with `ENOMEM`.  In
`/proc/N/status`, `memory` is what a process has mapped and `resident`
how much of it is in memory.

Anonymous memory may start as a memory object's contents instead of
zeroes (`vm_map_copy`): a private copy of the object, copy on write,
which is how programs and libraries are mapped.  A page read is the
object's own, mapped read-only, so every process copying the object
shares it; a page written is copied first, as after `fork`, and the
object is left alone.  The region keeps a reference to the object and
the offset it starts at, and a page present in it is the object's if
it is the object's page at that offset, the region's own if not: no
state is kept for each page.  Past the object's end it is zeroes.
Only what may be written is charged to the domain: a read-only copy
(a program's text) is the object's pages, charged where the object
was made, until `vm_protect` makes it writable.  As a page not
written is the object's, an object that changes shows the change in
its copies' pages not written yet: whoever hands out an object to
copy keeps it as it is.

`vm_alloc` and `vm_map_copy` map where they are told, if given an
address, and fail if something is mapped there, unless `VM_REPLACE`
is or'ed into the protection: then it is unmapped first, in the same
call.  That is mmap's `MAP_FIXED`, as the dynamic linker uses it to
map a library's segments into room it reserved; unmapping first with
`vm_free` would leave a hole another thread's mapping could take.

### 11.4.5. Memory objects

Memory objects (`sys/sys/memobj.h`, `sys/vm/vm_memobj.c`) are pages
that several processes map, by passing a handle.  A handle whose badge
has `MEMOBJ_RDONLY` maps only read-only, however far it is passed on.
The C library builds `memfd_create`, `mmap(MAP_SHARED)` and
process-shared futexes on them.  `memobj_read` and `memobj_write`
copy out of and into an object, without mapping it.

A *DMA* object (`MEMOBJ_DMA`, made with a PCI function's device
resource) is an ordinary one whose pages that function reaches too, as
it does `vm_alloc_dma` memory: a GPU's buffers, which programs map and
the device reads.  Its pages are not contiguous.  The driver, holding
the function's resource, gets their physical addresses with
`memobj_pages`, and nobody else can.  The permission is
`vm_alloc_dma`'s: the resource where an IOMMU confines the device,
driver rights too where none does.  When the object goes, its pages
are unmapped for the device, and the unit's caches flushed, before
they are freed.  A DMA object does not grow.  With `MEMOBJ_WC` too
(`memobj_create_wc`), every mapping of it is write-combining, and its
pages are in no CPU cache when made, nor after `memobj_read` and
`memobj_write`: for a device that reads memory without looking in the
CPUs' caches, as a display does its framebuffers.  The kernel copies
to and from user memory through the direct map, which is cached: a
user page mapped write-combining or uncached has its lines flushed
before the copy (the CPU may have fetched them ahead of the page's
writers) and, written to, after it.

A *discardable* object (`MEMOBJ_DISCARDABLE`) holds a cache: memory
the kernel may take back rather than fail an allocation.  It starts
with no pages, is never mapped, only copied in and out of, and may be
larger than an ordinary one (2 GiB).  When the buddy allocator has no
block to give, `vm_phys_alloc` calls `memobj_reclaim`, which frees
pages of discardable objects by the clock algorithm (a page read since
the hand last passed is spared once), and tries again while any are
freed.  A page taken back is gone: reading it, or writing part of it,
fails with `ENOENT`, and the holder fetches the data again and writes
it whole (`MEMOBJ_FILL`, which gives the page back zeroed first).

Because the copying is done in the kernel, under the kernel lock,
nothing can take a page back while it is being copied, except the
copy itself, which may need a page of the caller's memory: an object
being copied is marked busy, and the clock passes it over.  Because
the object is never mapped, taking a page back is only freeing it: no
mapping anywhere has to be found and removed.  The file systems' data
cache (Section 15.5) is the one user so far.  `sysinfo` reports what
discardable objects hold as `mem_cached_kib`, which `free` shows as
cache, available as good as free memory.

## 11.5. Processes and threads

A process (`sys/sys/proc.h`) is an address space, a handle table,
credentials, signal state, timers, a process group, its threads, and a
note of which of its handles is its namespace, set by the C library
(`proc_setns`) and asked for by the VFS (`proc_ns`) when
`/proc/N/ns` is read.  Each thread has its own kernel stack, with its
user registers saved at the top on entry.

### 11.5.1. Making a process

`spawn` takes an ELF image in the parent's memory, a list of handles
to give the child, credentials, a process group, a priority and flags.
The kernel (`sys/kern/kern_exec.c`) makes an address space, gives each
`PT_LOAD` segment an anonymous region and copies the file's contents
into it from the parent, sets up the stack with a *startup block* the
parent built (arguments, environment, descriptors; Chapter 13), and
starts the main thread.  Images are static ELF64 executables, or
position independent ones (the dynamic linker, Section 19.5.3), loaded
at the bottom of the mmap area.

The C library maps the program file to spawn it, a read-only private
mapping: for a disk file, a copy of the file's memory object (Section
11.4.4, Section 15.5.3).  When the image is such a copy, nothing is
copied: each segment whose file offset and address agree within a page
becomes a copy of the same object (`vm_copy_source`, `vm_map_copy`),
its pages the object's until the process writes them, shared by every
process running the program.  Only the page where the segment's file
data ends is copied, to have zeroes past it, and the rest of the
segment (its bss) is anonymous memory.  So starting a program costs
the same whatever its size, and a hundred shells have one copy of the
shell's text.  An image the parent read in (a server with no object
to give, or init's, from the initrd in kernel memory) is copied as
before.

### 11.5.2. fork, vfork and exec

`fork` (`sys/kern/kern_fork.c`) makes a copy of the calling process:

- **Memory** is shared copy-on-write (`vmspace_fork`): each page the
  parent has is mapped read-only in both, and counted (a 16-bit count
  per page frame, beside the page allocator's own byte).  The first to
  write it gets a copy of its own; the last to keep it gets it back
  writable without a copy.  Pages not touched yet stay demand-zero in
  both.  Memory objects stay shared.  DMA and device memory are the
  parent's alone: a device is one process's.  The child is charged for
  all of its memory, as if it had mapped it.
- **Handles** are copied, each at its number, since the child's memory
  (the C library's descriptor table) names them so.  Open files,
  pipes and sockets are then the same in both, file positions
  included, which the file servers keep by badge.  Endpoints stay
  their maker's to receive from: the child may call them, not serve
  them.
- **One thread**, the caller's: its registers, FPU state, TLS pointer,
  signal mask and alternate signal stack.  It returns 0; the parent
  gets a handle to the child, and its pid.
- Credentials, domain, process group, limits, signal actions and the
  namespace are the parent's.  Pending signals, timers and CPU time
  start anew.

`fork` with `FORK_VFORK` is vfork: the child runs on its parent's
address space itself (it is counted, not copied), and the calling
thread waits until the child has exec'd or exited.  Nothing is
copied or charged.

`spawn` with `SPAWN_EXEC` is exec: the caller becomes the program
(`exec_self`).  The program is loaded into a new address space first,
so a failure leaves the caller as it was.  Then the other threads are
killed, and waited for; the handles given take slots 1..n, as a new
process's do, and the others are closed (the new ones are in before
the old go, so a file passed on is never closed in between); the
process's endpoints are killed, as at exit.  Caught signals go back to
their defaults, POSIX timers go, and the TLS pointer and FPU state are
reset.  The pid, parent, process group, credentials, domain, limits,
alarm, ignored and blocked signals stay.  A vfork child that execs
lets go of its parent's space, and the parent goes on.

`setpgid` moves the caller, or a child of its, to another process
group of its session, or a new one of its own.  `setsid` makes a new
session, led by the caller, in a new group of its own; not while
another process is in a group numbered as the caller is, which would
then span two sessions.  (POSIX refuses any group leader, but `spawn`
makes leaders of processes that never shared a group.)  Sessions are
for terminals: job control is among the groups of a terminal's session
(Chapter 18).

A futex word in anonymous memory is keyed by its address space and
address, shared or not, so that a parent and child mapping the same
page copy-on-write never take each other's wakeups.  Only in memory
objects are shared futexes keyed by the page.

### 11.5.3. Life and death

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
  A zombie lasts until the last handle to it is closed.
- `proc_watch` sends a notification to an endpoint when a process
  dies, so a server can watch its children while it serves.
- `ipc_watch` does the same for the process behind a call being
  answered, so a server learns when a client has died without saying
  goodbye (Chapter 12).

### 11.5.4. Threads

Threads (`sys/kern/kern_thread.c`) are named by a thread id: the index
into the thread table, plus a generation in the upper bits, so a stale
id never matches the thread that later reuses the slot.  Ids stay below
2^30, as Linux's futex-based locks expect.  New threads come from
`thread_create`, or from `clone` for the C library's pthreads, which
also takes the TLS pointer and the word to clear and wake at exit
(`set_tid_address`).

## 11.6. Scheduling

Each CPU has a run queue of 32 FIFO lists, one per priority, and a
bitmap of the non-empty ones, so picking the next thread is a
find-first-set (`sys/kern/kern_sched.c`).  Lower numbers run first:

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
they last ran on, and an idle CPU steals work from the others.

Much of the switching in a microkernel system bypasses the scheduler
altogether: a call to a waiting server switches straight to it, and its
reply straight back (Chapter 12).

CPU time is counted at each switch: the leaving thread's time goes to
it and to its process, and a process's, with its children's, goes to
its parent when it becomes a zombie.  User and system time are not
told apart.

## 11.7. The clock and timers

### 11.7.1. Time since boot

On amd64 the TSC gives the time since boot (`nanouptime`), and each
CPU's local APIC timer the clock interrupt
(`sys/arch/amd64/amd64/clock.c`).  The TSC's rate is the CPU's own
(CPUID leaf 0x15, as Linux's `native_calibrate_tsc`: Intel's since
Skylake), else measured against the PIT at boot, for 20 ms; the APIC
timer is measured against the TSC.  Neither is exact: a hypervisor's
PIT leaves the rate off by as much as 0.1%, some laptops' PIT is 1%
fast, and a CPU that does not say its crystal's rate has it guessed
from its base frequency.  So after two seconds the kernel measures the
TSC again against the ACPI power management timer, as Linux does, and
goes on at that rate (the log says it).  On arm64 the generic timer does both: its counter is the
time, and each CPU's virtual timer the clock interrupt
(`sys/arch/arm64/arm64/clock.c`).

The timer is set for the next tick (100 Hz), or for the first
sleeper's wakeup if that comes sooner, so sleeps end when they should
rather than at the next tick.

### 11.7.2. Time of day

The time of day starts as the firmware's, from the loader, in whole
seconds; for its first seconds the kernel watches the CMOS clock for
the start of a second and corrects it.

The kernel keeps the time of day (`realtime`) but changes it only as
the time server tells it (`clock_adjust`, `<sys/clock.h>`): timed alone
may, a right init gives it (`SPAWN_CLOCK`), and it decides for
everyone else (Chapter 13).  The clock either steps, or slews: runs
500 ppm fast or slow until a change is made up, computed as a function
of `nanouptime`, so it needs no ticking and never goes back.  Timers
set for a time of day move when the clock steps.

As the BSDs' kernels do, the kernel writes the time to the hardware
clock (`resettodr`): the CMOS clock on amd64, QEMU virt's PL031 on
arm64.  It does so when the clock steps, every half hour while timed
says the clock is synchronized, and at reboot if it was ever set.

### 11.7.3. Timed events

`sys/kern/kern_clock.c` runs the timed events: sleeping threads, IPC
receive deadlines, each process's interval timer (`setitimer`), and
POSIX timers (`timer_create`), which signal the process or one of its
threads, or for libc's `timerfd` count their expirations
(`SIGEV_COUNT`, Inix's own): `timer_take` takes the count, and
`timer_watch` has an endpoint notified at the next expiration.  The
same kind of one-shot notification, kept in a `struct notify_set`
(`sys/kern/subr_notify.c`), serves `sig_watch`: an endpoint notified
when one of a set of signals is made pending, for `signalfd`.  Firing
one only notifies, as is safe in the clock interrupt; the references
to the endpoints are dropped later, from system calls.

## 11.8. Handles

Kernel objects are named by handles: small integers indexing a
per-process table (`sys/sys/kobj.h`, `sys/kern/kern_handle.c`).  There
are five kinds of object: processes, endpoints, device resources,
memory objects and the log (Section 11.17).  Objects are
reference-counted, one reference per handle.

Every handle carries a *badge*, a 64-bit value set when the handle is
made and never changed after:

- `handle_dup(h, badge, flags)` copies a handle.  Only an unbadged
  handle, which only the endpoint's owner has, may set a new badge; a
  copy of a badged handle keeps its badge.  So a server can give out
  handles to its endpoint knowing their holders cannot forge one
  another's.  With `HANDLE_WATCH` the kernel counts the badge's handles
  and tells the owner when none are left.  With `HANDLE_WEAK` the copy
  is not counted: it reaches the object without keeping it.
- `handle_close(h)` drops one.  At exit every handle is closed.
- A handle moves in a message (`IPC_TAG_HANDLE`), keeping its badge.
  A call copies it; a reply moves it.
- A spawned child gets the handles its parent lists, in slots 1 to n,
  which the C library names (`startup_handle("ns")`).

Handles are the only way to reach a kernel object: there is no global
name space in the kernel.  This makes the kernel a capability system in
the sense of seL4 or KeyKOS, though a simpler one: handles cannot be
derived with fewer rights, except for read-only memory objects and
smaller device resources.  Chapter 12 shows how servers use badges.

## 11.9. System calls

There are 95 system calls (`sys/sys/syscall.h`).  Each handler lives
with what it works on, and `sys/sys/sysproto.h` says where.  Handlers
get the trap frame, fetch their arguments with `frame_arg`, and copy
user memory with `copyin` and `copyout`.  The return value is a result
or a negative errno.

| Group | Calls |
|---|---|
| processes | `spawn` (and exec), `fork` (and vfork), `exit`, `wait`, `waitpid`, `proc_kill`, `proc_watch`, `proc_info`, `proc_info_in`, `getpid`, `getpgid`, `setpgid`, `getsid`, `setsid` |
| threads | `thread_create`, `thread_exit`, `clone`, `set_tls`, `set_tid_address`, `thread_name`, `yield`, `sleep` |
| memory | `vm_alloc`, `vm_free`, `vm_protect`, `vm_remap`, `vm_discard`, `vm_map_phys`, `vm_alloc_dma`, `memobj_create`, `memobj_size`, `memobj_resize`, `vm_map_obj`, `vm_map_copy`, `memobj_read`, `memobj_write`, `memobj_pages` |
| handles | `handle_close`, `handle_dup`, `badge_released`, `handle_badge`, `proc_setns`, `proc_ns` |
| IPC | `endpoint_create`, `ipc_call`, `ipc_recv`, `ipc_reply`, `ipc_reply_recv`, `ipc_notify`, `ipc_watch`, `ipc_cred`, `ipc_setcred` |
| devices | `devres_create`, `devres_info`, `ioport_enable`, `irq_bind`, `irq_bind_msi`, `bootinfo`, `console_release` |
| credentials and limits | `getcred`, `setcred`, `rlimit`, `domain_info`, `cputime` |
| signals | `kill`, `tkill`, `sigaction`, `sigprocmask`, `sigreturn`, `sigpending`, `sigsuspend`, `sigtimedwait`, `sig_watch`, `sigaltstack`, `core` (core dumps) |
| time | `clock`, `realtime`, `clock_adjust`, `getitimer`, `setitimer`, `timer_create`, `timer_settime`, `timer_gettime`, `timer_getoverrun`, `timer_delete`, `timer_take`, `timer_watch` |
| the log | `klog_write`, `klog_read`, `klog_watch`, `klog_level` |
| other | `futex`, `getrandom`, `sysinfo`, `reboot` |

User code calls them through `<inix/sys.h>`, thin wrappers that return
the kernel's result as it is.  Programs do not call them directly: the
C library does (Chapter 19).

## 11.10. Devices

Drivers are user processes.  They reach hardware only through *device
resources* (`sys/sys/devres.h`, `sys/kern/kern_devres.c`), kernel
objects each covering a range of one kind:

| Kind | Used by | For |
|---|---|---|
| `DEVRES_MEM` | `vm_map_phys` | memory-mapped registers, a framebuffer |
| `DEVRES_PORT` | `ioport_enable` | I/O ports (amd64) |
| `DEVRES_IRQ` | `irq_bind`, `irq_bind_msi` | interrupt lines, or MSI vectors |
| `DEVRES_PCI` | `vm_alloc_dma` | PCI functions (`segment << 16 \| requester id`), for their DMA |

- **Where they come from.**  The kernel gives init one resource of each
  kind covering everything.  Whoever holds a resource can make a
  smaller one with `devres_create` and pass it on: init gives each
  driver its own registers, and pci gives each PCI driver its
  function's.
- **No RAM.**  `vm_map_phys` never maps RAM, the read-only initrd
  excepted.  So no driver reaches the kernel's or another process's
  memory through the CPU.
- **I/O ports** go by each CPU's TSS I/O permission bitmap, loaded with
  the running process's ports (`sys/arch/amd64/amd64/iomap.c`).  User
  code runs at IOPL 0, so it cannot turn interrupts off.
- **Interrupts** become notifications on the endpoint the driver bound
  them to: messages, received like any other.  A level-triggered
  line (arm64's device lines, as the board's devices raise them) is
  masked when it fires, and unmasked when the driver comes back to
  receive on that endpoint after taking the notification: by then it
  has served the device, and a device still wanting attention raises
  it again.  So a driver acknowledges nothing; it only goes back to
  receiving.  (As edges, a level raised from before the driver's last
  look until after it would never have fired again.)  amd64's ISA
  lines and MSIs are edges, never masked.
- **Driver rights.**  The `SPAWN_DRIVER` flag gives a process the right
  to DMA memory without an IOMMU, and to the boot information.  Only a
  process that has these rights can pass them on.
- **DMA.**  `vm_alloc_dma` gives physically contiguous memory for one
  PCI function, named by a `DEVRES_PCI` resource.  Where an IOMMU
  confines that function, the memory is mapped for it and nothing else
  is: holding the resource is permission enough.  Without one, the
  device could reach all of memory, so only a process with driver
  rights may; the DMA drivers are then trusted with the whole machine.

### 11.10.1. The IOMMU

An IOMMU translates each DMA address a device sends through page
tables of its own, chosen by the device's requester id.  The kernel
drives Intel's VT-d (`sys/arch/amd64/amd64/dmar.c`, from ACPI's DMAR
table) and AMD-Vi (`amdvi.c`, from IVRS); `sys/dev/iommu/iommu.c` has
the common code.

- **Blocked by default.**  At boot, before init runs, every unit is
  turned on with no device given anything: a device's DMA is blocked
  until its driver allocates DMA memory for it.  Only the memory the
  firmware says devices keep using (RMRR, IVMD: a framebuffer being
  scanned out, USB keyboards the firmware emulates) is mapped first.
- **Identity mapped.**  A device's domain maps its DMA memory at its
  own physical address, so drivers give devices physical addresses
  with or without an IOMMU.  Memory freed is unmapped, and the unit's
  caches flushed, before the pages are used again.
- **Aliases.**  Devices behind a PCIe-to-PCI or conventional PCI bridge
  can send DMA under the bridge's requester id, and share its domain.
- **Faults** are read ten times a second and reported:
  `iommu: ...: device 00:04.0: blocked DMA read at 0x100000`.
- `CONFIG_IOMMU=n` builds a kernel without IOMMU support, for firmware
  whose tables are wrong; the drivers then need driver rights for DMA.

Only PCI segment 0 is supported, interrupts are not remapped, and a
device's domain lasts as long as the system.

## 11.11. Credentials

Each process has a user id, a group and up to 16 supplementary groups
(`sys/sys/ucred.h`).  A child gets its parent's, or, if the parent is
root, others it chooses.  The kernel checks credentials in only four
places:

- only root may change its own (`setcred`);
- only the machine's root may change those of a process calling it
  (`ipc_setcred`, which is how authd logs people in);
- only the machine's root may restart the machine (`reboot`);
- only root, or a process of the same user, may signal a process (one
  it can see; Section 11.12).

Everything else is decided by servers, which ask who is calling with
`ipc_cred`.  Chapter 20 describes the model.

## 11.12. Process domains

A namespace limits what a process can name, but not the kernel's own
calls, which take pids.  A *process domain* (`struct domain`,
`sys/sys/proc.h`, `sys/kern/kern_proc.c`) limits those, as a FreeBSD
jail does:

- **Where.**  A process is in its parent's domain or, spawned with
  `SPAWN_ISOLATE`, in a new one nested in it.  Domain 0 is the
  system's: init's and every server's.  A domain is counted by its
  processes and the domains nested in it, and freed with the last.
- **What it sees.**  A process sees the processes of its own domain
  and of those nested in it, and no others.  The others are not there:
  `proc_info` skips them (a parent outside shows as pid 0), and
  `kill`, `tkill`, `getpgid`, `getsid` and a process group in `spawn` give
  `ESRCH`.  A process's handles remain its own to use.
- **Root.**  The domain's id is in the credentials (`cred.domain`),
  which only the kernel sets.  The *machine's root* is root in domain 0
  (`cred_is_root`), and only it may restart the machine and change a
  caller's credentials.  Root in a domain may still become any user
  there (`setcred` keeps the domain) and signal any of the domain's
  processes.
- **Servers** ask `cred_is_root` wherever root may do more than others,
  so root in a domain is an ordinary user to them.  procfs and the VFS,
  which answer for processes by pid, ask the kernel as their caller's
  domain sees them (`proc_info_in`).

`ns -j` and `jail` make domains (Chapter 8).

## 11.13. Resource limits

`sys/sys/rlimit.h`, `sys/kern/kern_resource.c`.  There are two kinds.

**A process's** limits are POSIX's rlimits: inherited, lowered at
will, soft limits raised up to the hard ones, hard ones raised only by
root.  The kernel enforces:

- `RLIMIT_CPU`: the clock marks a thread whose process has a limit,
  which checks its process's CPU time on the way back to user mode:
  `SIGXCPU` at the soft limit and each second after, `SIGKILL` at the
  hard one;
- `RLIMIT_AS`: the memory a process maps;
- `RLIMIT_STACK`: the main thread's stack, set up at spawn (1 MiB
  unless set, `USER_STACK_KB`; at most 256 MiB);
- `RLIMIT_NPROC`: threads of the process's user, counted per user
  (`struct uidinfo`).  As on Linux it counts threads, so it stops
  thread bombs too.  The machine's root is not held to it.

The C library holds new descriptors to `RLIMIT_NOFILE`.  The others
are kept but not enforced.

**A domain's** limits bound what all of its processes, and those of
domains nested in it, have together: memory, processes and threads
(`struct domain_limits`).  They are set when the domain is made and
never change, which keeps the interface small.  Each count is kept in
the domain and every domain around it, and checked against every limit
on the way up, so a nested domain cannot get past its jail's.  Memory
counted is what a process maps of its own (anonymous and DMA) and
memory objects, charged to the domain they were made in.

The credentials also say whom a process is *charged* to
(`cred.charged`): its user in domain 0; in a domain, whoever made the
outermost domain around it.  Servers count their per-user shares by it
(Chapter 20).

## 11.14. Signals

Signals follow Linux's numbers, flags and structures, so musl's code
fits unchanged (`sys/sys/signal.h`, `sys/kern/kern_sig.c`).

- **Sending.**  A signal goes to a process (`kill`, also to a group)
  or to one thread (`tkill`).  Its action is taken at once if it
  terminates or stops the process.  Otherwise it is marked pending, and
  a thread that does not block it takes it on its way back to user
  mode.
- **Interrupting.**  A thread waiting in the kernel is woken with
  `EINTR`.  The IPC calls and `wait` are restarted if the handler has
  `SA_RESTART`, or if no handler ran.
- **Handlers** run in a frame the kernel builds on the user stack, or
  on the alternate signal stack (`cpu_sendsig`), and return through the
  C library's restorer to `sigreturn`.
- **Stopping.**  `SIGSTOP`, `SIGTSTP`, `SIGTTIN` and `SIGTTOU` stop the
  process: its threads wait in `userret` until `SIGCONT`.
- **Interrupted IPC.**  A signal never makes a server do something
  twice: an interrupted call that a server is already working on waits
  for the server to answer it or set it aside first (Chapter 12).
- **Core dumps.**  The kernel writes no files, so a process dying of a
  signal that dumps core, with a core limit, is frozen instead (its
  threads wait in `userret`, taking no signal but `SIGKILL`) and the
  dumper is told (`kern_core.c`, `<sys/core.h>`).  The dumper,
  `coredumpd`, reads its regions, registers and memory with `core`,
  untouched pages as zeroes without making them, writes the file, and
  ends it with `WCOREFLAG` in its status.  If the dumper exits, the
  processes frozen for it die as they would have.

## 11.15. Futexes

`futex` (`sys/kern/kern_futex.c`) is Linux's `FUTEX_WAIT` and
`FUTEX_WAKE`, `FUTEX_REQUEUE` and `FUTEX_CMP_REQUEUE`, and the bitset
forms (`FUTEX_WAIT_BITSET`, whose timeout is a time of
`CLOCK_MONOTONIC`, or with `FUTEX_CLOCK_REALTIME` of the day, and
`FUTEX_WAKE_BITSET`, which wakes only sleepers with a bit in common:
Mesa's locks use them).  A sleeper waits on a hashed queue keyed by
the word's address: for a private futex, the virtual address; for a
shared one, the physical address, the same in every process that maps
the word.  The check of the word and the queueing are done under the
kernel lock, as are wakeups, so no wakeup is lost.  An uncontended lock
makes no system call.

## 11.16. Random numbers

`getrandom` uses the CPU's generator (RDRAND on amd64, RNDR on arm64)
when there is one.  Otherwise it uses a state stirred with the cycle
counter and the clock, good enough for hash seeds but not for
cryptography, and the kernel says so once, at the first such call.

## 11.17. The message buffer

The kernel keeps a log, its message buffer (`sys/sys/klog.h`,
`sys/kern/subr_log.c`): a ring of records, one line each, of the
kernel's own `printf`s and of the system's servers and drivers.  It is
the system's log until syslogd has it, so it must hold everything from
boot until then: 128 KiB by default (`KERNEL_LOG_SIZE`).  A new record
that does not fit pushes the oldest out.

A record holds the text (at most 256 bytes: a longer line is cut), a
priority as syslog's (facility and level), and what the kernel adds:
a number, one more than the record before's, the time since boot, and
the writer's process id and name, which the writer cannot choose.  The
kernel's own lines are `kern.info`, from process 0, "kernel".

Writing (`klog_write(log, pri, buf, len)`) needs a log handle, a kernel
object of which there is one, never freed.  The kernel gives init one,
in handle 5 (`KLOG_HANDLE_INIT`); init hands out copies to the servers
and drivers it starts.  A program without one logs through syslogd's
socket instead.  Writing never waits and needs no server, so a driver
can log from its first instruction, and the VFS in the middle of a
request.  Each line of what is written is a record.  A process may
write 50 lines a second, after a burst of 200, so one in a loop cannot
push the others' records out; what it loses is counted, in a record of
its own once it may write again.

Reading (`klog_read(buf, len, &seq)`) gives whole records numbered
`seq` or later, and moves `seq` on.  If those are gone, it starts at the
oldest kept: the reader sees how many it missed from the numbers.
Anyone may read.  `klog_watch(endpoint, bits)` has the kernel notify an
endpoint when there are new records: on the next clock tick, not as
they are written, since `printf` runs under locks an endpoint cannot be
touched under.  Root may have four endpoints watching.

The kernel's consoles, the serial line and the framebuffer, show the
records at the console level or more urgent, until the console server
takes them over (`console_release`, Section 11.3), which shows the same
on its first terminal and the serial port.  The level is `info` at
first (`CONFIG_CONSOLE_LEVEL`), leaving out `debug`; init makes it
`err` when the system is up, as it starts login, and `info` again as
the system stops.  `klog_level` sets it (root alone)
or asks it: `dmesg -n`.  The kernel's own lines are `info` from
`printf`; `log(level, ...)` gives one a level, as the banner (`notice`)
and the warnings and errors have, and a kernel exception makes all of
them errors (`klog_kernel_level`), so the lines before its panic show.
A panic is shown whatever the level.

