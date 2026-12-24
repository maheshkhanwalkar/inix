# Networking: TCP/IP and local sockets

Sockets are served by two servers:

- **inet** for `AF_INET` and `AF_INET6`;
- **local** for `AF_UNIX`.

A socket is an open file of its server, so `read`, `write`, `close`,
`dup`, `epoll` and passing to a child all work as for any file.  libc
adds the BSD socket calls (`lib/libc/syscall/socket.c`): each becomes
one request (`SOCK_*`, `<inix/proto.h>`), and the two servers take the
same requests.  They carry addresses differently:

- inet's are three words;
- local's are names, sent as bulk data.

## inet

inet (`servers/inet`) is all of TCP/IP in one process:

- Ethernet and ARP;
- IPv4 and IPv6, ICMP and ICMPv6, neighbour discovery;
- UDP, TCP, and ICMP echo (for `ping`);
- a DHCP client.

It takes every interface the drivers registered in `/srv/net`, plus the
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

### How it's built

- **Threads.**  It is single-threaded, except for a ticker thread that
  sends a notification every 10 ms for the timers.
- **Receiving.**  A driver's notification makes inet fetch frames with
  `NET_RECV` until there are none left.  Frames are parsed where they
  lie.
- **Sending.**  Outgoing packets are built in a `struct pkt`, with
  headers pushed on in front of the payload.
- **Addresses.**  Above IP every address is an IPv6 address, with IPv4
  ones mapped (`::ffff:a.b.c.d`).  So TCP and UDP are the same code for
  both, and an `AF_INET6` socket takes IPv4 too unless `IPV6_V6ONLY` is
  set.
- **Waiting requests.**  A request that can't be answered yet (a
  receive with nothing to read, a send into a full buffer, an accept,
  a connect) waits in a queue of its socket.  `so_wakeup` answers it
  when something changes.
- **Interrupted calls.**  Received data is taken only once the reply
  carrying it has reached the caller, so a caller interrupted by a
  signal loses nothing.
- **Dead processes.**  Processes that die don't close their files.  So
  inet notes which processes use each socket, and closes a socket once
  all of them are gone (checked every second).

### Configuration

- **IPv4.**  Each Ethernet interface is configured by DHCP: an address,
  netmask, default gateway and name servers.  `ifconfig en0 10.0.2.20`
  and `route add default ...` set them by hand.
- **IPv6** configures itself:
  - a link-local address made from the MAC (modified EUI-64);
  - a router solicitation at start;
  - from router advertisements, addresses made from their /64
    prefixes (SLAAC), the default router, and name servers (RDNSS).

  `ifconfig en0 inet6 addr/len` adds an address by hand.

**Routing:**

- IPv4 goes by interface subnet, then the default gateway.
- IPv6 goes:
  - to the loopback for our own addresses;
  - out of the socket's scope interface for link-local and multicast
    addresses;
  - to on-link prefixes directly;
  - otherwise to the default router.

**Name resolution** (`getaddrinfo`, musl's resolver) tries `/etc/hosts`
first, then DNS (A and AAAA records).  It uses the name servers in
`/etc/resolv.conf`, or else those inet learnt from DHCP or router
advertisements.

### TCP

TCP (`tcp.c`, RFC 9293) has:

- retransmission timeouts from measured round trips, with exponential
  backoff (RFC 6298);
- slow start, congestion avoidance and fast retransmit (RFC 5681);
- Nagle's algorithm, off with `TCP_NODELAY`;
- out-of-order segments kept until the gap fills;
- zero-window probes;
- path MTU discovery, from ICMP;
- acknowledgements delayed to the end of each batch of received
  frames.

A connection's send and receive buffers are rings.  Sent data stays in
the send ring until acknowledged.

### Not done

- IP fragments: they are dropped, and inet never sends any (it sets
  "don't fragment");
- TCP window scaling, so at most 64 KiB is in flight each way per
  connection;
- TCP timestamps, selective acknowledgements, urgent data, keepalives;
- IPv6 duplicate address detection, multicast listener reports (MLD),
  privacy addresses, DHCPv6, and more than one default router.

### Commands

| Command | What it does |
|---|---|
| `ifconfig` | show interfaces; set addresses, `dhcp`, `up`/`down`, IPv6 addresses |
| `route` | show the routes; set or delete the default gateway and IPv6 router |
| `ping` | ICMP echo, IPv4 or IPv6 |
| `host` | look a name up |
| `nc` | connect or listen, TCP or UDP |
| `fetch` | an HTTP client |
| `netstat` | the sockets |

## local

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
  gets the new socket, unless the queue is full (the backlog), when
  `connect` waits.
- **Credentials.**  `SO_PEERCRED` gives the peer's pid, uid and gid.
- **Interrupted calls.**  Every request that may wait is answered only
  once its caller is known to be still waiting, so a caller that gave
  up takes no data and puts none in.

**Names are kept by the server**, not in a file system.  A name is
taken while its socket is open and goes when the socket closes.
Abstract names (a NUL byte first) are names like any other.  So:

- `ls` doesn't show a socket's name;
- the directory's permissions don't guard it;
- no descriptors or credentials pass over a socket (`SCM_RIGHTS`,
  `SCM_CREDENTIALS`).
