# Chapter 7. Network Configuration

## 7.1. Synopsis

This chapter covers connecting Inix to a network: wired Ethernet,
IPv4 and IPv6, name resolution, and Wi-Fi, and finding out why a
connection does not work.

After reading this chapter, you will know:

- how interfaces are named, and how they get their addresses;
- how to set addresses and routes by hand;
- how names are resolved;
- how to join, list and forget Wi-Fi networks;
- which tools show what the network stack is doing, and how to read
  them when a connection stalls.

Before reading this chapter, you should be familiar with IP
addressing and with the usual Unix network tools.  Chapter 16
describes how the network stack works inside.

## 7.2. Interfaces

All of TCP/IP is one server, `inet`.  It takes every interface the
system has:

| Interface | What it is |
|---|---|
| `lo` | the loopback |
| `en0`, `en1`, ... | Ethernet controllers (e1000) |
| `wl0` | the Wi-Fi card (iwm), which the rest of the system sees as an Ethernet interface |
| `vn0` | in a jail with its own network, the jail's port (Chapter 8) |

`ifconfig` shows them:

    $ ifconfig en0
    en0: flags=<UP,RUNNING,DHCP> mtu 1500
            ether 52:54:00:12:34:56
            inet 10.0.2.15 netmask 255.255.255.0 broadcast 10.0.2.255
            inet6 fe80::5054:ff:fe12:3456%en0 prefixlen 64
            inet6 fec0::5054:ff:fe12:3456 prefixlen 64 autoconf valid 86400 s
            lease 86385 s left
            RX packets 120 bytes 15000
            TX packets 98 bytes 9000 dropped 0

`RUNNING` means the link is up: a cable is connected, or the Wi-Fi
card is in a network with its keys.

## 7.3. IPv4

Each Ethernet interface is configured by DHCP when its link comes up:
an address, a netmask, a default gateway and name servers.  Nothing
needs configuring on a network with a DHCP server.

To set an address by hand, and the default gateway:

    # ifconfig en0 192.168.1.20 netmask 255.255.255.0
    # route add default 192.168.1.1

`ifconfig en0 dhcp` asks DHCP again.  `route` shows the routing table:

    $ route
    Destination                Gateway                    Interface
    10.0.2.0/24                -                          en0
    default                    10.0.2.2                   en0

Routing is simple: a destination on an interface's subnet goes out of
that interface, and everything else to the default gateway.

## 7.4. IPv6

IPv6 configures itself.  Each interface has a link-local address made
from its MAC address, sends a router solicitation when its link comes
up, and from router advertisements takes addresses in their /64
prefixes (SLAAC), the default router, and name servers (RDNSS).

An address can also be added or removed by hand, and a router set:

    # ifconfig en0 inet6 2001:db8::20/64
    # ifconfig en0 -inet6 2001:db8::20
    # route add -inet6 default fe80::1%en0

A link-local address needs its interface after a `%`, as above.  An
`AF_INET6` socket takes IPv4 too, as IPv4-mapped addresses, unless
`IPV6_V6ONLY` is set.

> **Note:** IPv6 support lacks duplicate address detection, MLD,
> privacy addresses and DHCPv6, and uses only one default router.

## 7.5. Name resolution

`getaddrinfo` (and so every program) looks names up in `/etc/hosts`
first, then by DNS, for A and AAAA records.  It asks the name servers
of `/etc/resolv.conf`, if the file exists, or else those inet learnt
from DHCP and router advertisements.  Neither file is needed on a
network with DHCP.

    $ host example.com
    $ cat /etc/resolv.conf
    nameserver 192.168.1.1

## 7.6. Wi-Fi

Wi-Fi needs the iwm driver, the card's firmware and `wpa_supplicant`
from ports (Chapter 3, Section 3.6).  The driver presents the card as
`wl0`; `wpa_supplicant` does the joining, and the `wifi` command
manages it.

### 7.6.1. Finding networks

    # wifi scan
    SSID                              BSSID               CH  SIGNAL  SECURITY
    My network                        7c:f1:7e:90:8a:33   44  -35 dBm  WPA2/WPA3
    Neighbours                        a0:04:60:12:34:56    6  -71 dBm  WPA2

A scan listens on every channel the card may use, and takes a few
seconds.  The signal is in dBm: -50 is strong, -80 weak.

### 7.6.2. Joining and forgetting networks

    # wifi join 'My network'
    Passphrase:
    wl0: in "My network", link up (an address comes by DHCP)

`wifi join` asks for the passphrase (an empty one for an open network),
keeps the network in `/etc/wpa_supplicant.conf` with the key derived
from the passphrase (never the passphrase itself), and has
`wpa_supplicant` read the file again, or starts it.  It then waits up
to 30 seconds for the link, and if the link does not come up, says how
far it got: the network was not found, did not accept us, or accepted
us but the keys never came (usually a wrong passphrase).
`wpa_supplicant` keeps trying meanwhile.

Networks kept are joined again at every boot, the one joined last
preferred among those in reach:

    # wifi networks
      NETWORK                           SECURITY  PRIORITY
    * My network                        WPA2      2
      Office                            WPA2      1
    # wifi forget Office

Once the link is up, `inet` configures `wl0` by DHCP and SLAAC like any
Ethernet interface.

`/etc/wpa_supplicant.conf` belongs to root, mode 600, and may be
edited by hand (wpa_supplicant.conf(5)); `wifi` changes only the blocks
of the networks it is given.  `wpa_supplicant` logs to
`/var/log/messages`.

### 7.6.3. The link's state

`wifi status` shows what the card is doing:

    # wifi status
    wl0: running, address bc:a8:a6:9e:85:90
    network "My network", access point 7c:f1:7e:90:8a:33, channel 44
    signal -35 dBm, sending at 54 Mb/s
    sent 172 frames, 0 failed, 0 dropped, 0 in the queue
    received 304 frames, 0 dropped, 0 again

The counters cover data frames since the network was joined.  Frames
*failed* were not acknowledged after the card's retries, frames
*dropped* found the card's queue full, and frames received *again* were
the access point's retries of frames already had.  Growing failure or
drop counts point at the radio link; counters that stop growing while
a connection is stalled point at the peer or the path beyond.

> **Note:** Wi-Fi support is limited to WPA2 with a passphrase (and
> mixed WPA2/WPA3 networks, joined as WPA2) and open networks.
> WPA3-only (SAE), enterprise (EAP) networks and protected management
> frames are not supported.  The card sends at legacy rates, at most
> 54 Mb/s, and does not roam between access points.

## 7.7. Diagnosing problems

| Tool | What it shows |
|---|---|
| `ifconfig` | interfaces, addresses, link state, packet counts |
| `route` | the routes and default routers |
| `ping`, `ping -6` | whether a host answers, and the round trip |
| `host name` | what a name resolves to |
| `netstat`, `netstat -v` | the sockets, and with `-v` the state of each TCP connection |
| `nc host port`, `nc -l port` | a raw TCP or UDP connection, either end |
| `fetch url` | an HTTP or HTTPS request |
| `wifi status` | the Wi-Fi link |
| `dmesg`, `/var/log/messages` | drivers' and servers' messages |

### 7.7.1. A connection that stalls

`netstat -v` shows, for each TCP connection, where it stands:

    $ netstat -v
    Proto Recv-Q Send-Q Local Address        Foreign Address      State       User
    tcp6       0      0 [2001:db8::20]:54575 [2606:4700::1]:443   ESTABLISHED root
          windows: theirs 65535, ours 65535; in flight 0 of 6029 (congestion);
          0 bytes early; 0 retransmissions, timeout 200 ms; heard from 18.790 s ago

- **windows** are the receive windows as last advertised: *theirs*
  says how much we may send, *ours* how much they may.
- **in flight** is how much we have sent and not had acknowledged,
  against the congestion window.
- **bytes early** arrived out of order, and wait for a gap before them
  to be filled.
- **retransmissions** and the **timeout** show loss on our side.
- **heard from** is the time since the peer's last segment.

Read together, they say which side is waiting.  A connection stalled
with *heard from* growing, our window open and nothing in flight is
waiting for the peer: look at the path, or at what we told the peer
(a window of 0 on our side would stop it).  Data in *Recv-Q* that a
program does not read means the program is not reading.  A growing
retransmission count with data in flight means our segments, or their
acknowledgements, are being lost.

> **Note:** inet's TCP has no selective acknowledgements, so it
> recovers from more than one loss in a window by timing out, which is
> slow: on a lossy path (a weak Wi-Fi signal) expect much less than the
> link's speed.

### 7.7.2. Testing in QEMU

QEMU's user-mode network ends TCP connections inside QEMU (Chapter 2,
Section 2.7.1), so problems that depend on a real peer's behaviour, its
initial sequence numbers, its round trips or its losses, do not show
there.  Test network changes on a real network too.

## 7.8. Jails' networks

A jail can have a network of its own: an address on a virtual switch
in front of the controller, and its own copy of `inet`.  Chapter 8
describes how to make one.
