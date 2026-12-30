# Chapter 17. Device Drivers

## 17.1. Synopsis

Inix's drivers are ordinary user processes.  They reach hardware only
through device resources, kernel objects naming the registers,
interrupts and DMA each may use, and they serve the rest of the system
by the same protocols as any server.  This chapter describes the
driver model, the libraries drivers are built on, and each driver.

After reading this chapter, you will know:

- what a driver is given, and how it reaches registers, interrupts and
  DMA memory;
- how the pci server hands PCI functions out, and what libpci gives a
  driver;
- how libblk turns a disk driver into block devices;
- how the AHCI, NVMe, USB, e1000, Intel Wi-Fi and PS/2 drivers work;
- how graphics drivers serve Linux's DRM interface, and the virtio GPU's;
- how the sound driver serves Linux's ALSA interface;
- how to start on a new driver.

Before reading this chapter, you should have read Chapter 11, Section
11.10, on device resources and the IOMMU.

## 17.2. The driver model

A driver is a process started by init, at priority 8, with:

- **device resources** for what it may touch, by name (`irq`, `data`,
  ...), or a handle to the pci server, which gives it its PCI
  function's;
- for DMA drivers, **driver rights** (`SPAWN_DRIVER`), needed for DMA
  memory where no IOMMU confines the device;
- a **handle to announce itself on**, once its devices are ready.

It then serves its devices under names in `/srv`: block devices in
`blk/`, network controllers in `nic/`, wireless control in `wlan/`;
or, for input drivers, sends events to the seat; or, for graphics
drivers, serves its devices as a small file system, which init mounts
at `/dev/dri` (Section 17.9).

| Mechanism | System calls | Notes |
|---|---|---|
| registers | `vm_map_phys(res, ...)` | memory-mapped; cached or uncached by the caller's choice |
| I/O ports | `ioport_enable(res)` | amd64; then plain `in` and `out` |
| interrupts | `irq_bind(res, ep, bits)`, `irq_bind_msi` | a notification on the driver's endpoint |
| DMA | `vm_alloc_dma(pci, size, &pa)` | physically contiguous, mapped for the function in its IOMMU domain |
| shared DMA | `memobj_create_dma(size, pci)`, `memobj_pages` | a memory object the function reaches too, page by page: buffers programs map (`memobj_create_wc`: mapped write-combining, for a display) |

Because a driver is a process, it can be killed, debugged with
`printf`, and its failures are its own: a driver that crashes takes its
devices with it, not the system.  Drivers are not restarted, though:
the pci server keeps a dead driver's function, and the names it
registered stay, dangling.

Interrupts arrive as messages, so a driver's structure is that of any
server: wait for a message, which is a request or an interrupt, and act
on it.  Drivers that must wait for the device in the middle of a
request (the disk drivers) wait on a second endpoint for their
interrupt notification, or poll where there is no MSI.

## 17.3. PCI

### 17.3.1. The pci server

The pci server (`servers/pci`) owns the PCI configuration space, by
I/O ports 0xcf8 and 0xcfc on a PC, or memory-mapped (ECAM) where ACPI's
MCFG table gives one (as on QEMU virt).  It holds init's
resources for configuration space, memory, I/O ports, MSI and PCI
functions (Chapter 13), and hands each function to one driver:

| Request | What it does |
|---|---|
| `PCI_FIND` | the next function of a class, subclass and interface (-1: any) not yet taken; it becomes the caller's |
| `PCI_READ`, `PCI_WRITE` | the function's configuration registers |
| `PCI_BAR` | a device resource for one of its BARs, after sizing it |
| `PCI_MSI` | route its MSI (or MSI-X's first vector) to an endpoint, as a notification |
| `PCI_DEVICE` | a `DEVRES_PCI` resource naming the function, for its DMA memory |
| `PCI_RELEASE` | give it back |
| `PCI_LIST` | every function there is, bridges too (which are never given out), and whether a driver has it: anyone's, through `/srv/pci` (`pciconf -l`) |
| `PCI_VBT` | an Intel GPU's Video BIOS Table, which the firmware leaves in the GPU's OpRegion (at the address in its configuration register 0xfc): firmware's memory, which only the pci server may map |

A driver may only touch the functions it found.  Each found function is
a new badge with a generation, so a handle from before a release does
nothing after.  The badge is watched: when its last handle goes (the
driver died, say), the function is given back, so that root may run
another driver by hand.  The device is left as it was.

MSI is the only interrupt the pci server routes: legacy INTx would
need ACPI's routing tables (AML), which Inix does not interpret.
Drivers poll devices without MSI.  On amd64 an MSI goes to a local
APIC vector; on arm64 to an SPI through the GIC's v2m frame.

### 17.3.2. libpci

libpci (`<inix/pci.h>`, `lib/libpci`) wraps the protocol for drivers:

```c
struct pci_dev d;
if (!pci_find_class(0x01, 0x08, 0x02, &d))      /* NVMe */
	return;
volatile uint32_t *regs = pci_map_bar(&d, 0, 0, &size);
pci_write16(&d, PCI_COMMAND, pci_read16(&d, PCI_COMMAND) | PCI_CMD_MEM | PCI_CMD_MASTER);
pci_enable_msi(&d, irq_ep, 1);                  /* notifications with bit 1 */
void *buf = pci_dma_alloc(&d, 65536, &pa);      /* pa: what to tell the device */
```

`pci_dma_alloc` memory is never freed; drivers allocate their rings
and buffers once.

## 17.4. Block devices: libblk

Every disk driver hands its disks to libblk (`<inix/blkdev.h>`,
`lib/libblk`), which serves them:

```c
struct blk_disk {
	uint64_t sectors;
	unsigned sector_size;
	unsigned max_sectors;   /* most one transfer may move (0: a buffer's worth) */
	char desc[64];          /* the model, for lsblk */
	uint8_t *buf;           /* its DMA buffer, BLK_BUF_SIZE (64 KiB) */
	int (*transfer)(struct blk_disk *d, uint64_t lba, unsigned count, bool write);
	int (*flush)(struct blk_disk *d);
	void *ctx;
};
```

The driver provides `transfer`, which moves sectors between the disk
and the disk's DMA buffer, and `flush`, which empties the disk's
write cache.  libblk does the rest:

- **Partitions.**  It reads the disk's partition table (GPT, or the four
  primary MBR entries; `lib/libblk/part.c`) and registers the disk and
  each partition: `blk/sd0`, `blk/sd0p1`, ...
- **The boot disk.**  The disk holding the partition whose GPT GUID the
  loader passed is also `blk/boot`, its partitions `blk/bootp1`, ...,
  whatever the controller, so `/etc/fstab` names the boot disk the same
  way on every machine.
- **The protocol.**  `BLK_INFO`, `BLK_READ`, `BLK_WRITE` and
  `BLK_SYNC`, root's only, at most 64 KiB per request.  Each device is
  also a file (`FILE_READ`, `FILE_WRITE`, `FILE_STAT`, `FILE_SYNC`) in
  bytes at any offset, for `dd` and `mkfs`; a write of part of a sector
  reads it first.
- **No copies.**  Requests are served one at a time through the disk's
  DMA buffer: write data is received into it, and read data replied
  straight from it, so the IPC's copy is the only one.

## 17.5. The disk drivers

**ahci** (`drivers/ahci`) drives SATA disks on AHCI controllers.  It
brings up each port with a disk, stopping it first if the firmware left
it running, and serves `blk/sd0`, ...  Each request is one ATA command
(`READ/WRITE DMA EXT`, `FLUSH CACHE EXT`) in command slot 0 of its
port.  Every wait on the controller has a time limit, and a port that
is slow to answer is reported with what it was doing, since real
machines' controllers and disks can take seconds where QEMU's take
none.  Interrupts are enabled for every FIS a command can end with: a
real disk ends `IDENTIFY` with a PIO setup FIS and no register FIS.

**nvme** (`drivers/nvme`) drives NVMe controllers: it resets and
enables each, with an admin queue pair and one I/O queue pair, and
serves each namespace as `blk/nvme0n1`, ...  Each request is one
command, its buffer described by a fixed list of the DMA buffer's pages
(PRPs).

Both announce themselves only once their disks are registered, so
`/etc/rc` finds them.

## 17.6. USB

The usb driver (`drivers/usb`) is a USB stack in one process: the xHCI
host controller, hubs, and drivers for keyboards, mice and disks.

| File | What it does |
|---|---|
| `usb.c` | devices: enumeration, descriptors, configuration, hubs; the threads |
| `xhci.c` | the xHCI controller: rings, contexts, commands, transfers |
| `hid.c` | keyboards and mice (HID boot protocol), for the seat |
| `msc.c` | disks (mass storage, bulk-only transport, SCSI commands), for libblk |

### 17.6.1. Threads

It has three threads, sharing one lock (`usb_lock`) that waits let go
of:

- **the event thread** takes the controllers' events, on their MSI or
  by polling, ends transfers and commands, and makes keys repeat;
- **the explore thread** looks at ports when something changed (a root
  port's event, a hub's interrupt), and attaches and detaches devices;
- **the main thread** looks at every port once at start and waits for
  the devices on them, so the disks are there when the driver
  announces itself, then serves the disks.

### 17.6.2. The controller

xHCI is driven as simply as it allows.  The controller is taken from
the firmware (the USB legacy support capability's semaphore), reset,
and given its contexts, a command ring and one event ring.  Each ring
is a page of TRBs with a link back to the start.  An endpoint has at
most one transfer on its ring at a time, and the controller at most
one command, so each event is matched to what it ends by its endpoint
alone, and no ring ever fills.  A transfer that fails or times out
leaves its endpoint halted, or is stopped, and the ring goes on after
it (Reset Endpoint or Stop Endpoint, then Set TR Dequeue Pointer).

### 17.6.3. Devices

- **Keyboards and mice** speak HID's boot protocol only, which every
  keyboard and mouse that a PC's firmware can use supports, so no
  report descriptors are parsed.  A keyboard reports changes only, so
  the driver repeats the last key itself.  There is no mouse wheel, and
  no keyboard LEDs.
- **Disks** use the bulk-only transport with SCSI commands: `INQUIRY`,
  `TEST UNIT READY`, `READ CAPACITY`, `READ`, `WRITE` and `SYNCHRONIZE
  CACHE`, 10- or 16-byte as the disk's size needs.  A disk is served
  only if it is present when the driver starts, since libblk names its
  devices once.  Keyboards and mice may come and go.

## 17.7. Network drivers

A network driver serves `NET_*` (Chapter 16, Section 16.4) as
`nic/<name>`, for the switch.

**e1000** (`drivers/e1000`) drives Intel's 8254x and 82574 Gigabit
controllers: QEMU's `e1000` and `e1000e`, through the register set they
share, with legacy descriptors.  Received frames stay in the receive
ring until fetched (`NET_RECV`), so an interrupt only says that there
is something to fetch, and frames are copied once, by the IPC.  The
8254x has no MSI, so it is polled at each clock tick.

### 17.7.1. Intel Wi-Fi: iwm

iwm (`drivers/iwm`) drives the Intel Wireless 3165 (the 7000 family).
It follows OpenBSD's iwm(4), which is ISC-licensed; `iwmreg.h` comes
from there.

| File | What it does |
|---|---|
| `iwm.c` | finding the card, the requests, and starting it once its firmware can be read |
| `trans.c` | the card: registers, power, DMA rings, interrupts, firmware loading, commands |
| `fw.c` | the firmware file, the init firmware, the card's NVM (address, bands, radio) |
| `scan.c` | scanning (the firmware's scan offload), and the networks found |
| `mlme.c` | joining a network, leaving it, and its keys |
| `data.c` | frames: 802.11 to Ethernet and back, EAPOL frames and events for the supplicant |

- **The firmware** is not in the base system: it comes from the
  `net/iwm-firmware` port, in `/local`, which `/etc/rc` mounts after
  the drivers start.  So the driver registers the card at once and
  looks for the file each second; it runs the init firmware
  (configuration and calibration), then the runtime firmware.
- **Two faces.**  The card is `nic/wl0`, an Ethernet interface to the
  rest of the system: the driver converts 802.11 data frames (three or
  four addresses, LLC/SNAP) to Ethernet frames and back.  It is also
  `wlan/wl0`, which speaks `WLAN_*` (`<inix/wlan.h>`): scanning, status,
  association, keys, the port, EAPOL frames, and events.
- **The supplicant does the security.**  WPA2's four-way handshake runs
  in `wpa_supplicant` (a port, with a driver for `WLAN_*`), over EAPOL
  frames the driver passes back and forth.  The keys it agrees go to the
  firmware, which does CCMP; the driver checks packet numbers against
  replays, as OpenBSD does.  So the driver holds no secrets beyond the
  keys it is given.
- **One thread.**  Where OpenBSD sleeps until its interrupt handler
  wakes it, `iwm_wait` runs the handler itself, on each MSI and every
  10 ms, until what it waits for is so.
- **What is missing**: HT (802.11n) and later rates, so at most 54 Mb/s;
  QoS (WMM); power saving; other cards of the family; WPA3 (SAE), which
  needs the supplicant to manage authentication.

## 17.8. Input: i8042 and the seat

Input drivers send events (`struct input_event`, `<inix/input.h>`:
keys by USB HID usage code, relative motion, buttons) to the seat
(`servers/seat`) with `SEAT_EVENTS`, on a handle `SEAT_DRIVER` gave
them.  The seat passes them on to whichever session's terminal is on
the screen (Chapter 18).

**i8042** (`drivers/i8042`) drives the PS/2 controller's two ports: the
keyboard (scan code set 1, which the controller translates to, made
into HID codes) and the mouse (three-byte packets, or four with a
wheel, which it turns on by the IntelliMouse sequence).  A key that
comes down again without going up is the keyboard repeating it.

The usb driver's keyboards and mice speak to the seat the same way.
Each key, and each report of a USB keyboard, ends with an `EV_SYN`,
as each mouse packet does: Linux's programs, through evdev (Chapter
18), take nothing until it comes.

## 17.9. Graphics: DRM over IPC

Graphics drivers speak Linux's interface to its graphics drivers, the
Direct Rendering Manager (DRM: `contrib/drm`), so that the programs
written for it work unchanged: libdrm, Mesa, Wayland compositors.  On
Linux it is a set of ioctls on `/dev/dri/card0`.  On Inix the driver is
a process, and the C library carries each ioctl to it as a message.

**The device file.**  A graphics driver serves its devices as a file
system of its own, a directory with `card0` in it, which init mounts at
`/dev/dri` (devfs has an empty directory there for it).  It is built on
libfs's device operations (Chapter 15): each `open` of `card0` gets
state of its own, as each open of a DRM device on Linux is a client
with its own buffers, and every request on the open file comes to the
driver first.  Beside it is `renderD128`, the render node, as on Linux:
its clients make buffers and use the driver's own requests (3D), but do
not set modes and are never the master, so any program may render while
another has the screen.  The two are devices 226:0 and 226:128 (`stat`'s
`st_rdev`), Linux's numbers, which libdrm and Mesa look for.  The files
are mode 0666, as nothing yet keeps one user's programs from another's
screen.

**Requests.**  An ioctl whose type is DRM's (`'d'`) is a `FILE_IOCTL`
with the request number in `w0` and the argument, a struct, as bulk
data, going as far as the request's direction says (`_IOC_WRITE`,
`_IOC_READ`).  Many of the structs point at arrays (the resources'
ids, a connector's modes, a property's values), and a pointer means
nothing in another process, so the arrays travel after the struct,
each padded to 8 bytes, as a table in the C library says for each
request (`lib/libc/syscall/ioctl.c`, `<inix/ioctl.h>`, which other
device interfaces share):

- an array going to the driver is sent whole, its length taken from
  the struct;
- for an array coming back, the length in the struct says how much
  room there is.  The driver sets it to how many there are, as Linux's
  does, and sends as many as fit; the library copies them to where the
  program's pointer points.

The driver uses the same table, from the C library it is linked with,
to find the arrays and to pack its reply.  A request and its reply
each fit in `IPC_MAX_BULK` (64 KiB), else `E2BIG`.  PRIME's requests
carry a file (below).  The table also has
the requests of the drivers' own (from `DRM_COMMAND_BASE`, virtio-gpu's
`virtgpu_drm.h`), which libdrmsrv hands the driver (its `ioctls`, as
`struct drm_req`: the struct and its arrays).

**Buffers.**  A buffer (a GEM object, on Linux) is a DMA memory object
(Section 11.10): the device reaches its pages, and programs map it.
`mmap` of `card0`, at the offset `DRM_IOCTL_MODE_MAP_DUMB` gave, is a
`FILE_MAP` request, which the driver answers with a handle to the
buffer's object, read-only unless the mapping writes; the C library
maps it (Chapter 19).  The driver tells the device the object's pages
with `memobj_pages`.

**PRIME** shares a buffer as a file, a dma-buf, as on Linux: the
render node's client that drew in it gives it to the card's, which
shows it, or a client gives it to another process (over a local
socket, say), which takes a handle of it.  A dma-buf is an open file of
the driver's, which libfs makes within the request (`fs_device_file`)
and the reply moves to the client (`PRIME_HANDLE_TO_FD`): its holder may
map the buffer (`mmap`, at offset 0), learn its size (`lseek` to the
end), and pass it on.  Given back (`PRIME_FD_TO_HANDLE`), its handle
goes with the request, and the driver asks the kernel which of its
badges it carries (`handle_badge`, Section 12.6.1, by way of libfs's
`fs_device_state`): so it knows the buffer, and a client cannot pass
off a file that is not one of its dma-bufs.  A client gets one handle
for a buffer however often it takes it, as on Linux.  The file keeps
the buffer, as handles and framebuffers do.  `DMA_BUF_IOCTL_SYNC` does
nothing: the memory is coherent.

**libdrmsrv** (`lib/libdrmsrv`, `<inix/drmsrv.h>`) is what Linux's DRM
core is to its drivers.  A driver describes its hardware as DRM's mode
objects (CRTCs, each showing a framebuffer through its primary plane,
encoders, and connectors with their modes), gives a few operations
(make a dumb buffer, show a framebuffer on a CRTC, show what changed
in one, flip a CRTC to another), and calls `drm_serve`.  libdrmsrv
does the rest: the object ids, the clients and their GEM handles, the
framebuffers (which go with the client that made them, turning off
whatever shows them), the properties, the events a client reads (a
page flip's), and the master, the one client that may set modes.  The
first to open the card for writing is the master, as on Linux, until
it closes it or drops it; another may take it then (`SET_MASTER`).  A
program opening it for reading only, to look (`display`), never is.

**Outputs**: a driver that can read a display's EDID (its maker, name,
size and modes) gives it to `drm_connector_edid`, which parses it
(`drm_edid_parse`: the detailed timings, the established and standard
ones, those of a CTA-861 extension, by VESA's DMT and CTA's tables or
else CVT), sets the connector's modes, preferred first, and its size,
and keeps it as the connector's `EDID` property (a blob: `GETPROPBLOB`).
`display` lists the outputs so.  A built-in panel's backlight is Inix's
own request, as Linux has it in `/sys` (`DRM_IOCTL_INIX_BACKLIGHT`:
anyone may ask, root and the master may set it), through the driver's
`backlight`; `backlight` sets it.  A mode a user chose for an output
is another (`DRM_IOCTL_INIX_USER_MODE`, root's: Linux's `video=`
option): libdrmsrv keeps its size and rate for the connector, marks
the mode that matches `DRM_MODE_TYPE_USERDEF` when the modes are
asked for, and tells the console (`drm_hotplug`).  `display -m` chooses
one, and `display -s` keeps it in `/etc/display.conf`, which `/etc/rc`
gives `display -r` at boot.

**Vertical blanks**: each CRTC counts them while it is on.  A driver
whose device interrupts at each says so (`drm_driver`'s `vblank_irq`)
and calls `drm_vblank`; for the others, a virtual GPU's, libdrmsrv
keeps them by the clock, at the mode's rate (its pixels, blanking too,
at its pixel clock: 60 Hz for the modes it makes), the first when the
mode is set.  A page flip is done at the next blank, and its event
comes then, with that blank's time and number; a second flip before it
is `EBUSY`, as on Linux, so a program drawing as fast as it can is held
to the display's rate.  (An async flip, `DRM_MODE_PAGE_FLIP_ASYNC`, is
done at once.)  `WAIT_VBLANK` tells where the count is, sends an event
at a blank (`_DRM_VBLANK_EVENT`), or waits for one: the request is put
aside (`SERVER_DEFER`) and answered then, so other clients are served
meanwhile.  `CRTC_GET_SEQUENCE` and `CRTC_QUEUE_SEQUENCE` do the same
with 64-bit counts.  A thread sleeps until the next blank anything
waits for, and wakes the requests' thread (`drm_notify`) to see to it.

**Cursors**: a driver with a cursor gives its largest size and two
operations, show a buffer (or none) with its hotspot, and move it; each
CRTC then has a cursor plane too.  `CURSOR` and `CURSOR2` (the master's)
show, move and hide it.  The buffer shown is kept while it is, even if
its handle goes, and the cursor is hidden when the master changes.

**The console** draws its terminals on the card, as Linux's does
(fbcon), when init gives it an open `card0` (`CON_DISPLAY`).  Its file
is the card's console client (`DRM_IOCTL_INIX_CONSOLE`, Inix's own:
root's alone): never the master, but it may set modes while there is
none.  So a program that opens the card is the master and has the
screen (modetest, run from a terminal, say), and when it goes the
console draws everything again.  The console reads two events of its
own (`<inix/drm.h>`): a master came or went, and the outputs changed,
which the driver says with `drm_hotplug`.  On that it looks at the
displays again.  It shows itself on each connected one: the first's
mode (the one its user chose, else the one it prefers, at its highest
rate) is the buffer's size, and the others show the same buffer in a
mode of that size if they have one, else the largest that fits; those
gone are turned off.  A new size is a new buffer, and its terminals
take it too, telling their programs (`SIGWINCH`).  A driver learns of such
changes on a thread of its own (the one taking the device's
interrupts), which has libdrmsrv call the driver's `notify` with the
requests (`drm_notify`, libfs's `fs_notify`).

**Where the card is**: Linux's libdrm reads a card's bus and IDs from
`/sys`, which Inix has not, so it asks the card itself
(`DRM_IOCTL_INIX_PCIINFO`, Inix's own: the PCI function's address,
vendor, device and revision, which a driver gives libdrmsrv as
`drm_driver`'s `pci`).  `graphics/libdrm`'s patch does that, and Mesa
finds the render node of the card it is given by it.

| Done | Not yet |
|---|---|
| dumb buffers, mapped; PRIME, between clients and processes | buffers shared between devices; fences (sync_file) |
| framebuffers of one plane, XRGB8888 and ARGB8888 | other formats, modifiers |
| legacy mode setting: `SETCRTC`, `PAGE_FLIP`, `DIRTYFB` | atomic mode setting |
| universal planes (a primary and a cursor for each CRTC), DPMS | overlay planes, gamma |
| vertical blanks: flips done at them, `WAIT_VBLANK`, `CRTC_*_SEQUENCE` | |
| cursors (`CURSOR`, `CURSOR2`) | |
| the render node; the driver's own requests | render nodes of more than one card |

**virtio-gpu** (`drivers/virtio-gpu`) drives the virtio GPU of virtual
machines (QEMU's `virtio-gpu-pci` and `virtio-vga`), its 2D part,
through libvirtio (`lib/libvirtio`, `<inix/virtio.h>`: virtio's modern
PCI transport and split virtqueues).  Each of the device's scanouts is
a CRTC with a virtual encoder and connector, whose modes are the size
of the host's window, then the usual smaller ones; its name and size
are those of the EDID the host makes for it (`GET_EDID`).  A buffer is also a
resource on the host, of the same size, whose memory ("backing") is
the buffer's object.  The host does not see what is drawn there until
it is told: showing a framebuffer is a copy of what changed into the
host's resource (`TRANSFER_TO_HOST_2D`), then `SET_SCANOUT` and
`RESOURCE_FLUSH`.  So a program must say what it drew (`DIRTYFB`) or
flip to the buffer it drew in.  Commands go one at a time on the
control queue, each waited for.  A thread takes the device's interrupt:
it wakes the command waiting, and when the host's displays change (its
window resized) has the driver look at them again, and tell the
console.

The host draws the cursor (in its window, where its pointer is: so
QEMU's screendumps do not show it).  Each scanout has a 64 by 64
ARGB8888 resource of the driver's own, which the client's buffer is
copied into, then to the host; `UPDATE_CURSOR` shows it (or none),
with its hotspot, and `MOVE_CURSOR` moves it, on the cursor queue.

Its 3D part is virgl: when the host offers it (QEMU's
`virtio-gpu-gl-pci`, drawing with the host's GPU through virglrenderer),
the driver serves Linux's virtio-gpu requests (`virtgpu_drm.h`), which
Mesa's virgl driver makes.  Each client gets a context on the host the
first time it needs one, and gives it Gallium's commands, encoded by
Mesa, to run (`EXECBUFFER`, `SUBMIT_3D`); its 3D resources (textures,
buffers) are made on the host (`RESOURCE_CREATE_3D`) with a buffer's
object as their backing, which `TRANSFER_TO_HOST` and `_FROM_HOST` copy
to and from.  A 3D resource is attached to the context of each client
with a handle for it (libdrmsrv's `bo_open` and `bo_close`), so one
taken with PRIME may be drawn in too.  The host's capability sets (`GET_CAPS`: what its GPU can
do) are read once.  The commands are not fenced: QEMU runs each before
answering it, and the driver waits for every answer, so a buffer is
always done with (`WAIT` returns at once).  A 3D resource may be shown
too, as a framebuffer, with nothing to copy.  A client's commands come
in its request, so they fit in 64 KiB.

The tests run QEMU with a virtio GPU beside the firmware's display
(`make test`'s `QEMU_GPU_TEST_DEVICES`), and a VNC server showing it.
When the host has a render node (`QEMU_GL_RENDERNODE`, by default
`/dev/dri/renderD128` if there is one; empty for none), it is
`virtio-gpu-gl-pci`, drawn with the host's GPU (`-display
egl-headless`), and the cases needing it (tagged `gl`) run.
The console moves to it.  `drmtest` draws, sets a mode, flips and says
what changed, then leaves its picture up, and the test case checks
pixels of it (`@ gpu x,y=rrggbb` in a cases file: Chapter 21).  It
checks the vertical blanks (flips a frame apart, `WAIT_VBLANK`'s ways,
the sequences) and shows a cursor, whose shape the case checks in what
the VNC server has (`@ cursor 64x64 1,2 x,y=rrggbb`); then
that the console's screen is back when it has gone, and that the
console follows the display's size when the VNC client asks for
another (`~ 800x600`).  `drmtest prime` shares a buffer as a dma-buf
with another client and another process.  `drmtest virgl` uses the
host's 3D without Mesa: it asks the render node what the host can do,
copies a buffer to the host and back, and has the host clear a texture
to magenta (virgl's `CLEAR`, encoded by hand), which the card takes
(PRIME) and shows.  With Mesa, `graphics/kmscube` (the ports' tests)
spins a cube with OpenGL ES on EGL and GBM, drawn by the host.  The boot loader takes the firmware's
graphics output with a framebuffer, not the virtio GPU's (whose
firmware driver draws only through its calls); with the virtio GPU
alone there is none, and the console is the serial line's alone until
the driver is up.

**Intel graphics** (`drivers/i915`) drives the integrated GPUs of
Gen 9 and 9.5 (Skylake to Comet Lake: HD and UHD Graphics 5xx and 6xx),
with the registers of Intel's public manuals (`i915reg.h`).  Init
starts it after the virtio GPU's driver, and mounts whichever finds a
card.  The built-in panel keeps the timings the firmware lit it with
(through a pipe, the eDP transcoder and DDI A), read from the
transcoder, the pixel clock from the link's rate and M/N; its smaller
modes are those timings with a smaller picture (`PIPESRC`), which the
pipe's scaler makes the panel's size, keeping its shape (black bars
around it), as Linux's do by default.  Each other port the VBT has
gets a pipe of its own and a DPLL, and is lit when a mode is set on it
(`modeset.c`, in the order of Linux's i915): a DisplayPort one if it
has an AUX channel (a USB-C port's, which the laptop's own controller
switches to DisplayPort), else HDMI.

- HDMI: the port's power, the DPLL at the mode's clock (as Linux's
  WRPLL sum has it), the DDI's levels for HDMI, the transcoder's
  timings, the pipe, the DDI; sent as DVI (so without info frames: RGB
  of the full range), at most 300 MHz.
- DisplayPort: the DPLL at the link's rate (the most the display's
  DPCD says, on as many lanes), the DDI's table of levels (Kaby Lake's,
  from Linux), the display woken (`SET_POWER`), the link trained
  (clock recovery, then equalization, at the levels the display asks
  for), then the transcoder's timings and its M/N; modes up to what
  the link carries.  The DDI's register says the lanes' number too:
  training passes on any (its patterns go on every lane), but the
  pixels go on as many as it says.

A pipe's part of the display's buffer is a share of what the panel's
leaves, its watermark two lines' worth.  A thread looks at the ports'
hotplug lines in the PCH twice a second; a display plugged in has its
EDID read on the serving thread (HDMI's over DDC, `gmbus.c`, the PCH's
I2C; DisplayPort's over AUX), and the console is told.  DDC is read
only when a display is there, and never on a port with AUX: pins with
nothing on them (the USB-C port's) may hold a read until it times out,
which leaves GMBUS stuck for every port.  Buffers are shown through the
pipes' primary planes.  It reads the panel's EDID over the DisplayPort AUX channel
(`aux.c`: native and I2C-over-AUX transactions, the DPCD), for its name
and size, and of the panel's modes offers the one the firmware set.
The backlight is the PCH's PWM, as the firmware set it up: its period
the most, its duty the brightness.  How the board is wired, which
DDIs it has and what each carries (eDP, DisplayPort, HDMI) with its
AUX channel and HDMI pins, the panel's power sequence and the
backlight's frequency, are the VBT's (`vbt.c`, after Linux's
`intel_vbt_defs.h`, MIT), which the pci server copies from the
firmware's OpRegion (`PCI_VBT`):

- buffers are DMA memory objects mapped write-combining
  (`memobj_create_wc`: the display does not look in the CPUs'
  caches), each at an address of the global GTT (the register BAR's
  second half) above the aperture's 256 MiB, where the firmware's own
  entries are left alone; the GTT's unused entries point at a scratch
  page, as the display reads entries ahead of a surface's end;
- a flip writes the plane's registers, its surface's last, which
  makes them count at the next vertical blank; the pipe's vertical
  blank interrupts by MSI, for `drm_vblank`; a buffer the plane still
  shows is freed only after the blank that takes it off;
- the cursor is the pipe's: two 64 by 64 ARGB images in turn, with the
  8 blocks of the display's buffer after the plane's (the firmware
  gave it none) and its watermark;
- a pipe whose display buffer runs dry (a plane's or the cursor's
  pixels late from memory: a FIFO underrun) says so in the log, the
  first time and then at most every 10 s, with how many since;
- shown nothing, and when told to end (SIGTERM), the plane shows the
  firmware's framebuffer again, where the console drew before it had
  the card.

**Drawing.**  The GPU's render engine runs Mesa's iris through Linux's
i915 requests (`gem.c`, `vm.c`, `exec.c`, `engine.c`).  Buffers are
DMA memory objects, mapped cached for the CPU (the GPU snoops its
caches) and uncached for the GPU once shown (the display does not
snoop); each context has an address space (a PPGTT of four levels),
shared or its own, where iris puts its buffers itself.  Batches run by
execlists, a context's requests at a time, each writing its number in
the engine's status page as it ends, with an interrupt; a buffer, a
context and its address space stay while a request uses them, and a
page flip waits for what the GPU draws in the buffer.  The GT's clock
follows its work (from 300 MHz up to its most, aiming at 75% busy),
and the GT sleeps when idle (RC6: forcewake is held only while the
engine has requests, as Linux's i915 parks it).  A request that runs
for 5 s has hung: the engine is reset (Linux's reset of one engine on
Gen 8 and 9) and set up again, and the context whose request hung is
banned (EXECBUFFER2 says EIO, GET_RESET_STATS why; iris makes
another); the others' requests run on.  `gputest` (`bo`, `exec`,
`hang`, `show`) tries all this without Mesa.

**The display's power.**  Power well 2 (the pipes but A, the DDIs but
A, and their AUX channels) is on only while an HDMI or DisplayPort
output is lit, or its AUX used (`power.c`).  The display's C states
(DC5, DC6), in which even the panel's pipe loses its power, its
registers kept by the display's own controller (the DMC), are allowed
when nothing needs them off (power well 2, AUX A, a mode set, the GT
awake), 100 ms after the last lets go.  The DMC's program is Intel's,
from the `graphics/i915-firmware` port; without it there are no DC
states.  The hardware enters them only when the display does nothing,
which with the panel lit needs the panel to refresh itself (PSR).

`i915 -i` says what the GPU is and what is on the display (the stolen
memory, the pipes, the plane's format, tiling, stride and surface, the
display buffer's parts, the panel's power and backlight, the power
wells, the GT's time in RC6, the DC states entered, the panel's DPCD
and EDID, and the VBT's ports), writing nothing; `i915 -m dir` starts the
driver by hand and mounts it.  What differs between generations
(registers, the GTT's entries, the planes) is to be a row of its table
of platforms, not code apart; QEMU has no Intel GPU, so each
generation needs a machine to be tried on (Gen 9.5: a Kaby Lake
laptop's UHD Graphics 620, with an HDMI monitor, and a DisplayPort
one on its USB-C port).  Not yet: the panel's other refresh rates
(which need its link set again), DisplayPort's dual mode (HDMI through
a passive adapter), MST, audio, raising the display's clock (CDCLK)
for modes above 300 MHz, the panel's self-refresh (PSR) and turning
it off (DPMS), and the GPU's other engines (video, copy).

## 17.10. Sound: ALSA over IPC

The sound card is served as Linux's are, by ALSA's interface
(`<sound/asound.h>`), so that alsa-lib and the programs on it work
unchanged.  `hda` drives Intel High Definition Audio controllers, the
sound of nearly every PC since 2004, and QEMU's (`intel-hda`); its
ioctls travel as the graphics drivers' do (Section 17.9).

**The controller.**  An HD Audio controller is a DMA engine on a serial
link to up to 15 codecs: the chips (Realtek's, the GPU's for HDMI)
that turn samples into sound.  Software talks to a codec through two
rings in memory, CORB (commands: a verb addressed to a node of a codec)
and RIRB (their responses, and unsolicited ones: a jack's change).  A
codec is a tree of widgets (converters, mixers, selectors, pins), and
which pin is the speaker, the headphone jack or the microphone, the
firmware's configuration defaults say.  `codec.c` reads them, and
finds a path from a DAC to each output: its volume is the output
amplifier nearest the DAC.  A stream descriptor plays a cyclic buffer,
in pieces described by a buffer descriptor list (BDL), sending its
samples on the link under a tag the DACs are set to; an interrupt (MSI)
at the end of each period tells the driver.

**The devices.**  Started by init, `hda` takes the first controller
with outputs as the card and serves it, with libfs's device
operations, as a directory init mounts at `/dev/snd`:

- `controlC0`: what the card is, and its elements (alsamixer's): the
  outputs' volume, with its dB scale, and a switch; a read-only
  element for each output's jack that can tell whether something is
  plugged in.  Every output plays the same, but a speaker is switched
  off while headphones are plugged in.  A subscriber reads changes as
  events (and polls for them).
- `pcmC0D0p`: the playback stream, one opener at a time.  Its
  hardware parameters are narrowed with the program (`HW_REFINE`), the
  formats the DACs take (S16_LE, and S32_LE for 20 to 32 bits), their
  rates, stereo, and periods and buffers whose sizes, in frames, bytes
  and time, are each tied to the others, as Linux's rules tie them.
  The buffer is a DMA memory object, which a program may map
  (PipeWire does: offset 0) or write to (`WRITEI_FRAMES`: aplay).  A
  write with no room waits, unless the file is `O_NONBLOCK`.  What has
  played is silenced at once, and a stream that runs dry stops (an
  underrun, `XRUN`), as on Linux.  The status and control pages Linux
  lets programs map are not there: alsa-lib then asks with `SYNC_PTR`.

Frames are an element of their own in the ioctl table (Section 17.9):
their size is the file's, which the driver says when the format is
set (`HW_PARAMS`), and as many go in one request as fit in it (a
transfer done in part, as ALSA's may be).  The devices are 116:0 and
116:16, mode 0666.

`tools/test/alsatest` tries the devices without alsa-lib, and the
tests' machines have a sound card playing into a WAV file, which
`run.py` checks for the tone played.  By hand, on a controller no
driver has, `hda -d` describes the codecs and `hda -t secs` plays a
tone.  Not yet: capture (the microphones), more than one card or
stream, HDMI's codec, codecs' quirks (pins the firmware leaves
unconfigured, as on Dell's headset jacks), and the controller's power
saving.

## 17.11. Writing a driver

The shape of a new PCI driver:

1. Make a directory in `drivers/` with a `files.mk` (Chapter 21) and an
   entry in `drivers/Kconfig`.
2. In `main`, find the function with `pci_find_class`, map its BARs,
   enable bus mastering and memory decoding, allocate its DMA memory,
   and route its MSI to an endpoint.
3. Serve its devices: libblk for disks (`blk_add_disk` for each, then `blk_serve`),
   the `NET_*` protocol for network controllers, `SEAT_EVENTS` for
   input.
4. Announce yourself with `server_announce` once the devices are
   registered.
5. Log with syslog(3), after `openlog(NULL, 0, LOG_KERN)` in `main`:
   a line per message, without a newline, with the device's name first
   (`nvme0n1: QEMU NVMe Ctrl, 1024 MiB`).  The level says how much it
   matters: `LOG_ERR` for what loses a device, `LOG_WARNING` for what
   it gets over, `LOG_NOTICE` for changes of state (a link up or
   down), `LOG_INFO` for what was found.  The consoles show `info` and
   above; `LOG_DEBUG` goes only to the log (Section 11.17).
6. Add it to init's start list (`sbin/init/init.c`), with a handle to
   the pci server and, if it does DMA, driver rights.

Test with QEMU's emulation of the device, under both amd64 and arm64
where QEMU has the device on both.  Use the IOMMU (`-device
intel-iommu` or `amd-iommu`, which `make test` uses by default): a DMA
address the driver forgot to allocate shows up as a reported fault,
not as memory corruption.
