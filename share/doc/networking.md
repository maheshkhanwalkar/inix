# Chapter 16. Networking Internals

## 16.1. Synopsis

Sockets are served by two servers: inet for `AF_INET` and `AF_INET6`,
and local for `AF_UNIX`.  Between inet and the network drivers sits the
switch, which lets several copies of inet share a controller.  This
chapter describes all three.  Chapter 7 covers configuring the network.

After reading this chapter, you will know:

- how sockets reach their servers, and why they are ordinary files;
- how inet is structured, and how a packet goes in and out;
- how interfaces are configured, and how routing works;
- what inet's TCP implements, and what it lacks;
- how the switch gives jails networks of their own;
- how local sockets work, and their limitations.

## 16.2. Sockets

A socket is an open file of its server, so `read`, `write`, `close`,
`dup`, epoll and passing to a child all work as for any file.  The C
library adds the BSD socket calls (`lib/libc/syscall/socket.c`): each
becomes one request (`SOCK_*`, `<inix/proto.h>`), and both servers
take the same requests.  They carry addresses differently: inet's are
three words, local's are names sent as bulk data.

## 16.3. inet

inet (`servers/inet`) is all of TCP/IP in one process: Ethernet and
ARP; IPv4 and IPv6, ICMP and ICMPv6, neighbour discovery; UDP, TCP, and
ICMP echo for `ping`; and a DHCP client.  It takes every interface in
`/srv/net`, which are the switch's ports (Section 16.5), plus the
loopback.

| File | What it does |
|---|---|
| `main.c` | the server loop: requests, notifications, timers |
| `if.c` | interfaces, the loopback, ARP and the neighbour cache |
| `ip.c` | IPv4: checking, dispatching, routing, ICMP |
| `ip6.c` | IPv6, ICMPv6, neighbour discovery, router advertisements |
| `socket.c` | sockets, waiting requests, UDP, ping |
| `tcp.c` | TCP |
| `dhcp.c` | the DHCP client |

### 16.3.1. Structure

- **Threads.**  inet is single-threaded, apart from a ticker thread
  that sends it a notification every 10 ms for its timers.  So none of
  the protocol code needs locking.
- **Receiving.**  A driver's notification makes inet fetch frames with
  `NET_RECV`, many per call, until there are none left.  Frames are
  parsed where they lie.
- **Sending.**  Outgoing packets are built in a `struct pkt`, with
  headers pushed on in front of the payload.
- **Addresses.**  Above IP, every address is an IPv6 address, with IPv4
  ones mapped (`::ffff:a.b.c.d`).  So TCP and UDP are the same code for
  both, and an `AF_INET6` socket takes IPv4 too unless `IPV6_V6ONLY` is
  set.
- **Waiting requests.**  A request that cannot be answered yet (a
  receive with nothing to read, a send into a full buffer, an accept, a
  connect) waits in a queue of its socket, deferred, and `so_wakeup`
  answers it when something changes.
- **Interrupted calls.**  Received data is taken only once the reply
  carrying it has reached the caller, so a caller interrupted by a
  signal loses nothing.
- **Dead processes.**  A socket's badge is watched, so inet closes it
  when its last handle goes, however it went.

### 16.3.2. Configuration

Each Ethernet interface is configured by DHCP when its link comes up.
IPv6 configures itself: a link-local address made from the MAC
(modified EUI-64); a router solicitation at link up; and from router
advertisements, addresses in their /64 prefixes (SLAAC), the default
router, and name servers (RDNSS).  When a link comes up again, or an
interface's address changes, as a Wi-Fi card's link does when it joins
a network, inet takes the interface's address afresh and starts DHCP
and router solicitation again.

**Routing** is simple.  IPv4 goes by interface subnet, then the default
gateway.  IPv6 goes to the loopback for our own addresses; out of the
socket's scope interface for link-local and multicast addresses; to
on-link prefixes directly; and otherwise to the default router.

**Name resolution** is musl's resolver: `/etc/hosts`, then DNS, with
the name servers in `/etc/resolv.conf`, or else those inet learnt from
DHCP or router advertisements.

### 16.3.3. TCP

TCP (`tcp.c`, RFC 9293) implements:

- retransmission timeouts from measured round trips, with exponential
  backoff (RFC 6298);
- slow start, congestion avoidance and fast retransmit (RFC 5681);
- window scaling (RFC 7323), so more than 64 KiB can be in flight;
- Nagle's algorithm, off with `TCP_NODELAY`;
- out-of-order segments, kept until the gap fills;
- zero-window probes;
- path MTU discovery, from ICMP;
- acknowledgements delayed to the end of each batch of received
  frames, so a burst is acknowledged once.

A connection's send and receive buffers are rings.  Sent data stays in
the send ring until acknowledged.  The window advertised is the free
space in the receive ring, and never shrinks below what was last
advertised.

The rings start at 64 KiB, which is all most connections need, and
grow, doubling up to 1 MiB, for connections that move a lot.  The
receive ring grows when, in one round trip, the peer has sent at least
three quarters of the ring while the reader kept it less than half
full: the window, not the reader, is then what holds the peer back.
This is how Linux tunes its receive buffers; the round trip comes from
the connection's own estimate, which the handshake starts.  The send
ring grows when a writer would wait for room and both the peer's
window and the congestion window would take more than it holds.  Our
window scale is 5, the one a 1 MiB ring needs; a peer that does not
offer scaling gets windows of at most 64 KiB, and the receive ring then
stays as it is.

`netstat -v` reports each connection's state from inside TCP
(`tcp_info`): both windows, the data in flight against the congestion
window, out-of-order bytes held, retransmissions, the timeout, and the
time since the peer last sent.  Chapter 7, Section 7.7.1, shows how to
read it.

### 16.3.4. Testing TCP

QEMU's user network ends TCP connections inside QEMU, so tests through
it never meet a real peer, losses or reordering.  So inet is tested
against itself instead: `tcptest` runs a server in a jail whose link
the switch makes bad (Section 16.5) and connects to it from outside,
over several connections at once, sending a stream from a seeded
generator and checking that exactly it comes back, in order, followed
by the end.  The integration tests run it on a good link, a delayed
one, and one that loses, reorders and duplicates frames:

    # jail -a 10.0.2.64/24 -L loss=5%,reorder=5%,dup=2%,seed=1 -n /tests /tests/tcptest -s 7800 -k 4 &
    # /tests/tcptest -n 4 -b 300000 10.0.2.64 7800

`-m send` and `-m recv` move data one way only, the far end checking
it, which is how to measure throughput:

| One way, 8 MB, one connection | 64 KiB windows | Scaled windows | And counting bytes |
|---|---|---|---|
| 20 ms round trip | 2.2 MB/s | 6.3 MB/s | 18 MB/s |
| 50 ms round trip | 0.89 MB/s | 2.6 MB/s | 7.8 MB/s |
| 1% loss, 20 ms round trip | 0.36 MB/s | 0.35 MB/s | 0.85 MB/s |

The last column is the congestion window growing by the bytes each
acknowledgement covers (RFC 3465) rather than by a segment for each:
inet acknowledges a batch of frames at once, so counting
acknowledgements held the sender back.  With loss, the limit is Reno's
own: each loss halves the window, so a path that loses p of its
segments carries about 1.2 MSS / (RTT × √p), whatever the link.

### 16.3.5. What is not done

- IP fragments are dropped, and inet never sends any (it sets "don't
  fragment").
- TCP timestamps, selective acknowledgements, urgent data and
  keepalives.  Congestion control is Reno's, which halves the window
  at each loss, so lossy paths run far below the link's speed.  (SACK
  and NewReno were tried, and gained under 20% on the harness: the
  halving, not the recovery, is the limit.)
- IPv6 duplicate address detection, multicast listener reports (MLD),
  privacy addresses, DHCPv6, and more than one default router.
- Quality of service: `IP_TOS` and `IPV6_TCLASS` are kept, and read
  back, but not sent.

## 16.4. Drivers' side

A network interface speaks `NET_*` (`<inix/proto.h>`): `NET_INFO` (the
link state, MTU and MAC address), `NET_ATTACH` (an endpoint to notify
when frames arrive or the link changes), `NET_SEND` (one frame) and
`NET_RECV` (received frames, many per call).
The e1000 driver serves Ethernet controllers this way, and the iwm
driver presents its Wi-Fi card the same way, converting between
802.11 data frames and Ethernet frames, so neither the switch nor inet
knows the difference.  Chapter 17 describes the drivers.

## 16.5. The switch, and jails' networks

A jail can have a network of its own: an interface with its own
address, and an inet of its own on it, mounted at the jail's
`/srv/inet`.  It reaches only the addresses it has, its root may
configure them, and nothing it does touches the system's network.
This is FreeBSD's VNET, which there required making the kernel's
network stack into many; here inet is a process, and a jail's is
another copy of it.

What that needs is a way for several copies of inet to share a
controller, which a driver gives to one client.  That is the switch
(`servers/switch`, switch(4)):

- **Ports.**  The drivers register their controllers as `nic/en0`, ...
  The switch attaches to each (receiving every address, `NET_PROMISC`)
  and registers a port for it as `net/en0`, with the controller's
  address, so the system's inet sees what it would without the switch.
  `SWITCH_PORT` (root's) makes another port with an address of its own,
  `02:49:4e:<controller>:00:<slot>`, as a watched handle: the port goes
  when its handles do.  A port speaks `NET_*` as a driver does.
- **Switching.**  Each port's address was given by the switch, so it
  learns nothing: a frame goes to the port with its destination
  address, to every port and out if broadcast or multicast, and out of
  the controller otherwise.  From the controller, frames for no port
  are dropped.  Frames between ports never leave the machine.
- **Who may.**  The system's ports, like the controllers, are root's to
  use, since anyone can look their names up.  A jail's port is whoever
  holds its handle.  A port sends from its own address only: the switch
  writes it into each frame.
- **Queues.**  Each port keeps up to 64 frames for its client; more are
  dropped, as a full ring would drop them.  The switch never waits on a
  port's client, only on the controllers, which answer at once.
- **Bad links, for testing.**  `SWITCH_IMPAIR`, on a port, makes its
  link lose, duplicate and reorder frames at random, and delay them,
  each way (jail's `-L`).  Delayed frames wait in two queues, one for
  those only delayed and one for those held back to be reordered, each
  in the order it is due, which the switch's timer goes through.  The
  randomness is a generator seeded by the request.  This is how inet's
  TCP is tested against another inet: Section 16.3.4.
- **Link changes.**  When a controller's link changes, the switch asks
  it for its address again and passes the change on to its ports, so
  that inet, too, takes the address afresh and starts over.

A jail's inet is given its port as the startup handle `net`, and calls
it `vn0`.  Its admin is root of its own process domain, so the jail's
root configures its own interface.  `jail` starts it, mounts it at the
jail's `/srv/inet` (`VFS_MOUNT_SERVICE`), sets the address or waits for
DHCP's, runs the command, and stops the inet when the command is done.

The cost is one more hop, an IPC and a copy, for each batch of frames,
and a check of the caller's credentials on each request to a system
port or controller.

## 16.6. local

local (`servers/local`) serves `AF_UNIX` sockets: streams, datagrams
and sequenced packets.

- **Making them.**  `LOCAL_SOCKET` makes a socket, and `LOCAL_PAIR` a
  connected pair (`socketpair`).  Sockets bind to a name, listen,
  accept and connect as usual.
- **Buffers.**  What is sent waits in the receiving socket, up to 128
  KiB.  A send waits until all of it fits: a stream's whole write, or
  one message.  With `MSG_DONTWAIT` it puts in what fits (a stream) or
  fails with `EAGAIN`.
- **Connecting** happens at once, as on Linux: the listener's queue
  gets the new socket, unless the queue is full, when `connect` waits.
- **Credentials.**  `SO_PEERCRED` gives a connected peer's pid, uid and
  gid.
- **Descriptors** pass (`SCM_RIGHTS`) as handles the server keeps: the
  sender gives each first (`SOCK_PASSFD`), then sends the data, and
  they go with its first byte.  A stream's receive reads such a byte
  apart from what came before it; a receive that asks for them is told
  how many came, and takes each (`SOCK_TAKEFD`); any other read closes
  them.  A socket passed over itself keeps itself open: nothing
  collects such cycles.
- **Interrupted calls.**  Every request that may wait is answered only
  once its caller is known to be still waiting, so a caller that gave
  up takes no data and puts none in.

**Names are kept by the server**, not in a file system.  A name is
taken while its socket is open and freed when the socket closes.
Abstract names (a NUL byte first) are names like any other.  So `ls`
does not show a socket's name, the directory's permissions do not
guard it, and no credentials pass over a socket (`SCM_CREDENTIALS`;
`SO_PEERCRED` gives a peer's).  Programs that rely on file permissions
to protect a socket, such as `wpa_cli`'s control interface, cannot be
used safely until this changes.
