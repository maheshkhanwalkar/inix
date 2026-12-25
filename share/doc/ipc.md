# Message passing, handles and badges

Everything in Inix outside the kernel is a server, and everything a
program does beyond computing is a message to one.  This document
describes the kernel's IPC (`sys/sys/ipc.h`, `sys/kern/kern_ipc.c`),
the conventions every protocol follows (`include/inix/proto.h`), and
the library servers are written with (`include/inix/server.h`,
`lib/libc/inix/server.c`).

## The model

IPC is synchronous and unbuffered, in the style of L4 and seL4.

- An **endpoint** is a kernel object that a server creates
  (`endpoint_create`) and owns.  Only threads of the owning process
  receive on it.  Others send to it through handles.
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
| `ipc_reply(token, m)` | answer the call that token names |
| `ipc_reply_recv(token, ep, m)` | answer, then wait for the next message: a server's loop, in one system call |
| `ipc_notify(ep, bits)` | set bits in the endpoint's notification word, without waiting |

`struct ipc_msg` describes both directions: what to send (`tag`, `w`,
`sbuf`/`slen`) and where received bulk data may go (`rbuf`/`rmax`).  On
return it holds what came back, along with `badge`, `token` and `rlen`.
Bulk data that doesn't fit is cut short, and the receiver sees
`IPC_TAG_TRUNCATED`.

## How a call goes

Nothing is ever buffered.

- **A sender that finds no receiver waits** on the endpoint, with its
  message still in its registers.
- **A receiver that finds no sender waits** with the description of its
  buffer in its registers.
- **Whoever comes second copies** the message from one trap frame to
  the other.  For calls and `reply_recv` it then switches straight to
  the other thread on the same CPU, without the scheduler.

A round trip (call and reply) is two system calls and two thread
switches.  Under KVM it takes about 0.5 µs, and a null system call
about 35 ns.

**A caller waiting for its reply** sits on the server *process's*
callers queue, not on a thread.  The reply token names the call: the
caller's thread id, and in its upper half how many calls that thread
has made.  So:

- any thread of the server may answer, which is how multi-threaded
  servers hand work around;
- a reply to a call the caller gave up on (interrupted by a signal, or
  dead) never reaches the caller's next call.

**If a server dies,** every caller on its queue, and every sender
waiting on its endpoints, fails with `EPIPE`.

## Interrupted calls

A signal sent to a thread waiting in `ipc_call` must not make a server
do something twice.  So it depends on where the call is:

- **Still waiting for a receiver:** the call is withdrawn, and made
  again after the handler (`SA_RESTART`, or if no handler ran) as if it
  had never been sent.
- **Already taken by a server thread:** the signal waits until that
  thread answers the call or goes back to receive.  A server that puts
  a call aside (`SERVER_DEFER`, below) has done nothing yet, by the
  servers' rule, and drops the call when it finds the caller gone.

Death doesn't wait: a killed caller simply goes, and its server learns
of it from a failed reply, or a notification if it asked for one.

## Badges

A server tells its clients and its objects apart by badge.

- **Only the owner mints badges.**  `handle_dup(h, badge, 0)` makes a
  copy of handle `h` with a new badge, but only if `h` is unbadged,
  which only the endpoint's owner has.  A copy of a badged handle keeps
  its badge.  So clients can't forge badges, and badge 0 is never given
  away.
- **`BADGE_SERVICE` (1)** marks a handle to a service itself: what the
  name service hands out.
- **Other badges** name the server's objects: an open file, a socket, a
  pipe end, a terminal.  Servers usually put an index in the low half
  and a generation in the high half (`slot | gen << 32`), so a handle
  to a closed object never reaches the next object in its slot.
- **Some servers give out badges for kinds of client:**
  - init: `BADGE_MOUNT` for the VFS, `BADGE_CONTROL` for reboot;
  - the seat: one badge for drivers, one for each session.

A server checks a request against its badge before anything else.  A
request on a file's handle is about that file and nothing else.

## Handles in messages

A message may carry one handle, in `w[3]` with `IPC_TAG_HANDLE`, which
goes into the receiver's table with its badge.  In a call the kernel
*copies* it: the caller keeps its own.  In a reply it *moves*: the
kernel closes the server's once the caller has it, or if the reply
can't be delivered.  So a server never holds on to what it handed out
(which would keep a watched badge from being released), and never has
to clean up after a caller that went away.

One handle per message is a real limit, and protocols work around it:

- the pipe server gives the read end on `PIPE_CREATE`, and the write
  end on a second request (`PIPE_WRITER`, sent on the read end);
- sudo sends its three descriptors to authd one at a time
  (`AUTH_SUDO_FD`).

## Notifications

`ipc_notify(ep, bits)` ORs bits into the endpoint's notification word
and returns at once.  The owner receives them as a message: label
`IPC_LABEL_NOTIFY`, the accumulated bits in `w[0]`, and token 0, so no
reply.  Several notifications before a receive arrive as one.

The kernel uses them for everything asynchronous:

| Source | Set up with | What it says |
|---|---|---|
| interrupts | `irq_bind`, `irq_bind_msi` | the device needs attention |
| process death | `proc_watch(proc, ep, bits)` | a process we hold a handle to has died |
| client death | `ipc_watch(token, ep, bits)` | the process behind a call we are answering has died |
| servers | `FILE_POLL` | a file became ready (epoll; see [libc.md](libc.md)) |
| watched badges | `handle_dup(h, badge, HANDLE_WATCH)` | no handle with that badge is left |

### Watched badges

The owner of an endpoint may mint a badge that the kernel counts.
Every handle with that badge adds one: copies, handles passed in
messages, handles given to spawned children.  Every close takes one
away, at exit too.  When none is left the owner gets
`IPC_NOTIFY_RELEASED` (bit 63), and `badge_released(ep, &badge)` tells
it which, one at a time, until it returns `EAGAIN`.

So a server can learn that what a badge stands for is no longer
anyone's, even if its holders died without saying so.  Every server
whose clients hold its objects works this way: open files in libfs,
pipes, sockets, ptys, and the VFS's namespaces.

A *weak* copy (`handle_dup` with `HANDLE_WEAK`) isn't counted: it
reaches the object while it lasts, without keeping it.  The VFS holds
the files it shows at a path (a session's `/dev/tty`) this way.

## Credentials

A server asks who is calling with `sys_ipc_cred(token, &cred)`: the
caller's user id, group and groups, as the kernel knows them.  There
is no other way to learn them, and no way to lie about them.  Root may
change the caller's credentials with `ipc_setcred`, which is how authd
logs people in.

## Large data

Bulk data is copied, once, up to 64 KiB per message.  For more, or
for memory that several processes share, use a memory object: create
it, map it, and pass the handle (see [kernel.md](kernel.md#memory)).
Drivers avoid copies differently:

- the disk drivers read and write straight from their DMA buffers,
  which are also where the IPC copies data to and from;
- e1000 leaves received frames in its ring until inet fetches them.

## Protocols

Every protocol is in `include/inix/proto.h`, which is worth reading
whole.  The conventions:

- **Requests** put their arguments in `w[]` and bulk data.  **Replies**
  put the result in `w[0]`, a value or a negative errno, and return
  data as bulk.  `ipc_rpc` returns `w[0]` for you.
- **Handles** travel in `w[3]`.
- **Labels** are grouped by protocol, so a message sent to the wrong
  kind of server fails visibly (usually `ENOSYS`):

| Labels | Protocol | Spoken by |
|---|---|---|
| `0x0010` | `SRV_ANNOUNCE` | a new server, to its parent |
| `0x01xx` | `NS_*`, `INIT_REBOOT` | the name service (init), through the VFS |
| `0x02xx` | `FILE_*` | every server with files: read, write, stat, readdir, ioctl, poll, lock, close |
| `0x03xx` | `VFS_*` | the VFS, and file systems behind it |
| `0x04xx` | `BLK_*` | block devices (ahci, nvme: libblk) |
| `0x05xx` | `CON_*` | the console |
| `0x06xx` | `PIPE_*` | the pipe server |
| `0x07xx` | `AUTH_*` | authd |
| `0x08xx` | `NET_*` | network interfaces (e1000) |
| `0x09xx` | `INET_*`, `SOCK_*` | the Internet server; `SOCK_*` also local sockets |
| `0x0axx` | `PCI_*` | the pci server |
| `0x0bxx` | `SEAT_*` | the seat |
| `0x0cxx` | `SWITCH_*` | the switch (jails' networks) |
| `0x0dxx` | `PTY_*` | the pty server |
| `0x0exx` | `LOCAL_*` | local sockets |

**The file protocol** (`FILE_*`) is the one most servers share.  An
open file is a badged handle to whoever serves it, whether a file
system, a pipe, a terminal or a socket.  libc's `read`, `write`,
`fstat`, `getdents`, `ioctl`, `fcntl` locks, `fsync` and `close` each
send one message on it.  A file is open while anyone holds a handle to
it, which the server learns from its watched badges; `FILE_CLOSE` only
says that a process closes a descriptor (so its POSIX locks go), and
closes nothing.  So no client can close a file for the others, nor
keep one open by dying.

## Writing a server

`server_run` (`<inix/server.h>`) is the loop: receive, call your
function, send its reply, receive again, all through `reply_recv`.

```c
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>

#define COUNTER_ADD 0x0f00              /* w0: how much -> w0: the new total */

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

Its parent starts it with `spawnv_server(path, argv, opts, &ep)`, which
waits for the announcement and gives back a `BADGE_SERVICE` handle,
then registers it (root only):

```c
int ep, proc = spawnv_server("/sbin/counter", (char *[]){ "counter", NULL }, NULL, &ep);
if (proc >= 0)
	ns_register("counter", ep);
```

A client finds it in `/srv` and calls it:

```c
int counter = ns_lookup("counter", true);       /* true: wait until it's there */
struct ipc_msg m = { .tag = COUNTER_ADD, .w = { 5 } };
long total = ipc_rpc(counter, &m);
```

The rules of `server_run`:

- **Your return value** becomes the reply's `w[0]`.  Fill in `reply`
  for anything else: more words, bulk data (`sbuf`/`slen`, in memory
  that outlives the call, since the reply is sent after you return), a
  handle.
- **A handle sent with the request** is closed after you return,
  unless you keep it with `server_take_handle(req)`.
- **A handle sent with the reply** is closed once it is on its way, so
  replies move handles rather than copy them.
- **Return `SERVER_DEFER`** to answer later, yourself, with
  `ipc_reply(req->token, ...)`.  This is how a server waits without
  blocking: a read with nothing to read, a lock that is held, a lookup
  for a name not yet registered.  A deferred request must have done
  nothing yet, and do its work only when answered.  Before acting on
  it, check the caller is still there (`sys_ipc_cred` fails if not),
  and don't take data on behalf of a caller that has gone.
  `server_reply(token, result, data, len)` sends such an answer.  Used
  on the request you are handling, as code that queues every request
  and then answers what it can often does, it holds a small answer
  until you return.  The answer then goes with the next receive, which
  switches straight to the caller, rather than waking another CPU for
  it.
- **Notifications** reach your function too, with label
  `IPC_LABEL_NOTIFY` and token 0, and get no reply.
- **For timeouts,** use `server_run_timer` with a tick function that
  does what is due and returns when it next wants to run.

### Patterns that recur

- **Never wait on a client.**  A server that sends to its clients could
  be held up by one that never answers.  The seat queues events and
  sends a notification; the session then fetches them.  e1000 does the
  same for received frames.
- **Let the kernel count handles.**  Processes that die close their
  handles but say nothing.  Objects clients hold go when their watched
  badges are released: `struct objs` (`<inix/server.h>`) keeps a table
  of them, with generations in the badges, for pipe, pty and local.
  State kept for a caller rather than an object (a lock, a request put
  aside) uses `ipc_watch`.
- **Readiness for epoll.**  Keep a `struct watchers` per thing that can
  be waited for.  Answer `FILE_POLL` with `server_poll`, call
  `server_wake` whenever readiness may have changed, and
  `server_unwatch` when the thing goes.
- **Threads.**  Most servers have one thread and need no locking.  The
  VFS has a pool, because a request may wait on a file system that
  hangs.  Any thread may reply by token, and the pool grows when the
  last idle thread takes a request.
- **Generations in badges** keep a stale handle from reaching a reused
  slot.  libfs, pipe, pty, local, inet and pci all do this.
