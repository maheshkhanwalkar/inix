# Chapter 12. Message Passing

## 12.1. Synopsis

Everything in Inix outside the kernel is a server, and everything a
program does beyond computing is a message to one.  This chapter
describes the kernel's IPC (`sys/sys/ipc.h`, `sys/kern/kern_ipc.c`),
the conventions every protocol follows (`include/inix/proto.h`), and
the library servers are written with (`include/inix/server.h`,
`lib/libc/inix/server.c`).

After reading this chapter, you will know:

- the IPC model, and how it compares with L4's and seL4's;
- how a call proceeds, what it costs, and what happens when it is
  interrupted or a server dies;
- how badges let servers tell their objects and clients apart;
- how handles travel in messages, and how notifications work;
- how servers learn that an object is no longer held, even by clients
  that died;
- how protocols are laid out, and how to write a server.

## 12.2. The model

IPC is synchronous and unbuffered, in the style of L4 and seL4.

- An **endpoint** is a kernel object that a server creates
  (`endpoint_create`) and owns.  Only threads of the owning process
  receive on it; others send to it through handles.
- A **message** is:
  - a *tag*: a 32-bit label, plus flags;
  - four 64-bit words, `w[0]` to `w[3]`, carried in registers;
  - optional *bulk data*, up to 64 KiB, copied by the kernel straight
    from the sender's memory to the receiver's;
  - optionally one *handle*, in `w[3]` with `IPC_TAG_HANDLE`.
- The receiver also learns the **badge** of the handle the message
  came through, and a **reply token** for answering it.

The operations (`<inix/ipc.h>`):

| Call | What it does |
|---|---|
| `ipc_call(ep, m)` | send `m` and wait for the reply, which overwrites `m` |
| `ipc_rpc(ep, m)` | `ipc_call`, then return the reply's result (`w[0]`) or the call's error |
| `ipc_recv(ep, m)` | wait for a message on an endpoint we own |
| `ipc_recv_until(ep, deadline, m)` | the same, giving up with `ETIMEDOUT` at a time on `sys_clock()` |
| `ipc_reply(token, m)` | answer the call the token names |
| `ipc_reply_recv(token, ep, m)` | answer, then wait for the next message: a server's loop, in one system call |
| `ipc_notify(ep, bits)` | set bits in the endpoint's notification word, without waiting |

`struct ipc_msg` describes both directions: what to send (`tag`, `w`,
`sbuf` and `slen`) and where received bulk data may go (`rbuf` and
`rmax`).  On return it holds what came back, with `badge`, `token` and
`rlen`.  Bulk data that does not fit is cut short, and the receiver
sees `IPC_TAG_TRUNCATED`.

### 12.2.1. Compared with L4 and seL4

The resemblance is deliberate, and so are the differences:

- **Bulk data is copied by the kernel**, up to 64 KiB, rather than
  passed through a per-thread IPC buffer or shared memory.  It costs a
  copy, but it means a file read is one call with no setup, and
  servers need no buffer management with their clients.
- **Replies are named by tokens**, not by a one-shot reply capability.
  The token names the caller's thread and how many calls that thread
  has made, so any thread of a server may reply, at any time, and a
  stale token can never reach a later call.
- **Callers wait on the server process**, not on a particular server
  thread, which is what lets a multi-threaded server hand a request
  from the thread that received it to another.
- **Credentials come from the kernel.**  A server may ask the kernel
  who sent a call (`ipc_cred`); there is no need to pass identity in
  badges.

## 12.3. How a call proceeds

Nothing is ever buffered:

- **A sender that finds no receiver waits** on the endpoint, with its
  message still in its registers.
- **A receiver that finds no sender waits**, with the description of
  its buffer in its registers.
- **Whoever comes second copies** the message from one trap frame to
  the other.  For calls and `reply_recv` it then switches straight to
  the other thread on the same CPU, without the scheduler.

A round trip (a call and its reply) is two system calls and two thread
switches.  Under KVM it takes about 0.5 µs, and a null system call
about 35 ns.

**A caller waiting for its reply** sits on the server *process's*
callers queue.  The reply token is the caller's thread id, with the
number of calls that thread has made in its upper half.  So:

- any thread of the server may answer;
- a reply to a call whose caller gave up (interrupted by a signal, or
  dead) never reaches the caller's next call.

**If a server dies,** every caller on its queue, and every sender
waiting on its endpoints, fails with `EPIPE`.

### 12.3.1. Interrupted calls

A signal sent to a thread waiting in `ipc_call` must not make a server
do something twice.  So it depends on where the call is:

- **Still waiting for a receiver:** the call is withdrawn, and made
  again after the handler (with `SA_RESTART`, or if no handler ran) as
  if it had never been sent.
- **Already taken by a server thread:** the signal waits until that
  thread answers the call or goes back to receive on the endpoint it
  took it from.  A receive anywhere else is part of serving the call:
  a driver waiting for its device's notification, say, is still at
  work on it.  A server that puts a call aside (`SERVER_DEFER`,
  Section 12.9) has done nothing yet, by the servers' rule, and drops
  the call when it finds the caller gone.

Death does not wait: a killed caller simply goes, and its server
learns of it from a failed reply, or from a notification if it asked
for one.

## 12.4. Badges

A server tells its clients and its objects apart by badge.

- **Only the owner mints badges.**  `handle_dup(h, badge, 0)` makes a
  copy of handle `h` with a new badge, but only if `h` is unbadged,
  which only the endpoint's owner holds.  A copy of a badged handle
  keeps its badge.  So clients cannot forge badges, and badge 0 is
  never given away.
- **`BADGE_SERVICE` (1)** marks a handle to a service itself: what the
  name service hands out.
- **Other badges** name the server's objects: an open file, a socket, a
  pipe end, a terminal.  Servers usually put an index in the low half
  and a generation in the high half (`slot | gen << 32`), so a handle
  to a closed object never reaches the next object in its slot.
- **Some badges stand for kinds of client.**  init gives the VFS
  `BADGE_MOUNT` and gives `/srv/init` `BADGE_CONTROL`, for reboot; the
  seat has one badge for drivers and one for each session.

A server checks a request against its badge before anything else.  A
request on a file's handle is about that file and nothing else.

## 12.5. Handles in messages

A message may carry one handle, in `w[3]` with `IPC_TAG_HANDLE`, which
goes into the receiver's table with its badge.  In a call the kernel
*copies* it: the caller keeps its own.  In a reply it *moves* it: the
kernel closes the server's once the caller has it, or if the reply
cannot be delivered.  So a server never holds on to what it handed
out, which would keep a watched badge (Section 12.6.1) from being
released, and never has to clean up after a caller that went away.

One handle per message is a real limit, and protocols work around it:

- the pipe server gives the read end on `PIPE_CREATE`, and the write
  end on a second request (`PIPE_WRITER`, sent on the read end);
- sudo sends its three descriptors to authd one at a time
  (`AUTH_SUDO_FD`).

## 12.6. Notifications

`ipc_notify(ep, bits)` ORs bits into the endpoint's notification word
and returns at once.  The owner receives them as a message with label
`IPC_LABEL_NOTIFY`, the accumulated bits in `w[0]`, and token 0, so no
reply.  Several notifications before a receive arrive as one.
If the endpoint's owner has died, `ipc_notify` fails with `EPIPE`, so
`ipc_notify(ep, 0)`, which sets nothing, asks whether a server is still
there.  The name service asks it of a name's handle before giving it
out (Section 13.3).

The kernel uses notifications for everything asynchronous:

| Source | Set up with | What it says |
|---|---|---|
| interrupts | `irq_bind`, `irq_bind_msi` | the device needs attention |
| process death | `proc_watch(proc, ep, bits)` | a process we hold a handle to has died |
| client death | `ipc_watch(token, ep, bits)` | the process behind a call we are answering has died |
| servers | `FILE_POLL` | a file became ready (epoll; Chapter 19) |
| watched badges | `handle_dup(h, badge, HANDLE_WATCH)` | no handle with that badge is left |

### 12.6.1. Watched badges

The owner of an endpoint may mint a badge that the kernel counts.
Every handle with that badge adds one: copies, handles passed in
messages, handles given to spawned children.  Every close takes one
away, at exit too.  When none is left, the owner gets
`IPC_NOTIFY_RELEASED` (bit 63), and `badge_released(ep, &badge)` tells
it which badges, one at a time, until it returns `EAGAIN`.

So a server learns that what a badge stands for is no longer anyone's,
even if its holders died without saying so.  Every server whose
clients hold its objects works this way: open files in libfs, pipes,
sockets, ptys, and the VFS's namespaces.  The count lives on the
endpoint, so an endpoint with no watched badges pays nothing for it.

A *weak* copy (`handle_dup` with `HANDLE_WEAK`) is not counted: it
reaches the object while it lasts, without keeping it.  The VFS holds
the files it shows at a path (a session's `/dev/tty`) this way.

A client may hand a server back a handle the server made, in a request:
a graphics driver's buffer, shared as a file (a dma-buf), given to
another of its clients.  The server asks which of its badges the handle
carries (`handle_badge(ep, h, &badge)`: only for a handle to an
endpoint of its own, else `ENOENT`), and so knows the thing it named.

## 12.7. Credentials and large data

A server asks who is calling with `sys_ipc_cred(token, &cred)`: the
caller's user id, groups, process domain and whom it is charged to,
as the kernel knows them.  There is no other way to learn them, and no
way to lie about them.  The machine's root may change a caller's
credentials with `ipc_setcred`, which is how authd logs people in.

Bulk data is copied once, up to 64 KiB per message.  For more, or for
memory several processes share, use a memory object: create it, map
it, and pass the handle (Chapter 11).  Drivers avoid copies in their
own ways: the disk drivers transfer straight from their DMA buffers,
which are where the IPC copies data to and from, and network drivers
leave received frames in their rings until inet fetches them.

## 12.8. Protocols

Every protocol is in `include/inix/proto.h`, which is worth reading
whole.  The conventions:

- **Requests** put their arguments in `w[]` and bulk data.  **Replies**
  put the result in `w[0]`, a value or a negative errno, and return
  data as bulk.  `ipc_rpc` returns `w[0]`.
- **Handles** travel in `w[3]`.
- **Labels** are grouped by protocol, so a message sent to the wrong
  kind of server fails visibly, usually with `ENOSYS`:

| Labels | Protocol | Spoken by |
|---|---|---|
| `0x0010` | `SRV_ANNOUNCE` | a new server, to its parent |
| `0x01xx` | `NS_*`, `INIT_REBOOT` | the name service (init), through the VFS |
| `0x02xx` | `FILE_*` | every server with files: read, write, stat, readdir, ioctl, poll, lock, close |
| `0x03xx` | `VFS_*` | the VFS, and file systems behind it |
| `0x04xx` | `BLK_*` | block devices (libblk: ahci, nvme, usb) |
| `0x05xx` | `CON_*` | the console |
| `0x06xx` | `PIPE_*` | the pipe server |
| `0x07xx` | `AUTH_*` | authd |
| `0x08xx` | `NET_*` | network interfaces (drivers, and the switch's ports) |
| `0x09xx` | `INET_*`, `SOCK_*` | inet; `SOCK_*` also local sockets |
| `0x0axx` | `PCI_*` | the pci server |
| `0x0bxx` | `SEAT_*` | the seat |
| `0x0cxx` | `SWITCH_*` | the switch |
| `0x0dxx` | `PTY_*` | the pty server |
| `0x0exx` | `LOCAL_*` | local sockets |
| `0x0fxx` | `TIME_*` | timed |
| `0x10xx` | `CRON_*` | cron |
| `0x11xx` | `WLAN_*` | wireless interfaces (iwm) |

### 12.8.1. The file protocol

The file protocol (`FILE_*`) is the one most servers share.  An open
file is a badged handle to whoever serves it, whether a file system, a
pipe, a terminal or a socket.  The C library's `read`, `write`,
`fstat`, `getdents`, `ioctl`, `fcntl` locks, `fsync` and `close` each
send one message on it.

A file is open while anyone holds a handle to it, which the server
learns from its watched badges.  `FILE_CLOSE` only says that a process
closes a descriptor (so its POSIX locks go), and closes nothing.  So no
client can close a file for the others, nor keep one open by dying.

## 12.9. Writing a server

`server_run` (`<inix/server.h>`) is the loop: receive, call your
function, send its reply and receive again, all through `reply_recv`.
A complete server:

```c
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>

#define COUNTER_ADD 0x0f80              /* w0: how much -> w0: the new total */

static long total;

static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	if (req->badge != BADGE_SERVICE)
		return -EBADF;
	switch (IPC_LABEL(req->tag)) {
	case COUNTER_ADD:
		total += req->w[0];
		return total;                   /* becomes the reply's w[0] */
	default:
		return -ENOSYS;
	}
}

int main(void)
{
	static char buf[256];
	int ep = sys_endpoint_create();
	if (ep < 0 || server_announce(ep) < 0)  /* tell our parent we're ready */
		return 1;
	server_run(ep, buf, sizeof(buf), request);
}
```

Its parent starts it with `spawnv_server`, which waits for the
announcement and gives back a `BADGE_SERVICE` handle, and registers it
in `/srv` (root only):

```c
int ep, proc = spawnv_server("/sbin/counter", (char *[]){ "counter", NULL }, NULL, &ep);
if (proc >= 0)
	ns_register("counter", ep);
```

A client looks it up and calls it:

```c
int counter = ns_lookup("counter", true);       /* true: wait until it is there */
struct ipc_msg m = { .tag = COUNTER_ADD, .w = { 5 } };
long total = ipc_rpc(counter, &m);
```

### 12.9.1. The rules of server_run

- **Your return value** becomes the reply's `w[0]`.  Fill in `reply`
  for anything else: more words, bulk data (`sbuf` and `slen`, in
  memory that outlives the call, since the reply is sent after you
  return), a handle.
- **A handle sent with the request** is closed after you return,
  unless you keep it with `server_take_handle(req)`.
- **A handle sent with the reply** is closed once it is on its way, so
  replies move handles rather than copy them.
- **Return `SERVER_DEFER`** to answer later, yourself, with
  `ipc_reply(req->token, ...)`.  This is how a server waits without
  blocking: a read with nothing to read, a lock that is held, a lookup
  for a name not yet registered.  A deferred request must have done
  nothing yet, and do its work only when answered.  Before acting on
  it, check that the caller is still there (`sys_ipc_cred` fails if
  not), and do not take data on behalf of a caller that has gone.
  `server_reply(token, result, data, len)` sends such an answer.  Used
  on the request you are handling, it holds a small answer until you
  return, so that it goes with the next receive, which switches
  straight to the caller rather than waking another CPU.
- **Notifications** reach your function too, with label
  `IPC_LABEL_NOTIFY` and token 0, and get no reply.
- **For timeouts,** use `server_run_timer` with a tick function that
  does what is due and returns when it next wants to run.

### 12.9.2. Patterns

- **Never wait on a client.**  A server that sends to its clients could
  be held up by one that never answers.  The seat queues events and
  sends a notification; the session then fetches them.  Network
  drivers do the same for received frames.
- **Let the kernel count handles.**  Processes that die close their
  handles but say nothing.  Objects clients hold go when their watched
  badges are released: `struct objs` (`<inix/server.h>`) keeps a table
  of them, with generations in the badges, for pipe, pty and local.
  State kept for a caller rather than an object (a lock, a request put
  aside) uses `ipc_watch`.
- **Readiness for epoll.**  Keep a `struct watchers` for each thing
  that can be waited for.  Answer `FILE_POLL` with `server_poll`, call
  `server_wake` whenever readiness may have changed, and
  `server_unwatch` when the thing goes.
- **Threads.**  Most servers have one thread and need no locking.  The
  VFS and the disk file systems have pools, because a request may wait
  on something slow.  Any thread may reply by token, and the pool grows
  when the last idle thread takes a request.
- **Generations in badges** keep a stale handle from reaching a reused
  slot.  libfs, pipe, pty, local, inet and pci all do this.

Chapter 21 covers the rest of writing a server: where it goes in the
tree, how it is built, and how init starts it.
