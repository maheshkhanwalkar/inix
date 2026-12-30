# Chapter 3. Running Inix on Real Hardware

## 3.1. Synopsis

The disk image that runs in QEMU also boots a real PC.  This chapter
describes what hardware Inix supports, how to put the image on a USB
drive and boot from it, how to add Wi-Fi, and what to do when the
boot stops.

After reading this chapter, you will know:

- which machines and devices Inix can drive;
- how to prepare a configuration for a real machine;
- how to write the image to a USB drive and boot it;
- how to read the boot when something goes wrong.

Before reading this chapter, you should have built and run Inix in
QEMU (Chapter 2).

> **Warning:** Inix's disk drivers can write to every disk in the
> machine, and root can overwrite any of them.  Try Inix first on a
> machine whose disks hold nothing you would miss, or keep backups.

## 3.2. Supported hardware

| Device | Support |
|---|---|
| Machine | x86-64 PCs with UEFI firmware (no legacy BIOS).  arm64 has run only in QEMU. |
| CPUs | Any number up to the configured limit (64), started through ACPI's MADT |
| Display | The framebuffer UEFI's GOP leaves set up, for the console; Intel's HD and UHD Graphics of Gen 9 and 9.5 (i915: the built-in panel, HDMI, DisplayPort, OpenGL and OpenGL ES through Mesa's iris; its display firmware from a port); virtual machines' virtio GPU (virgl).  The console moves to the GPU's driver. |
| Keyboards and mice | PS/2 (most laptops' built-in keyboard and touchpad, if it emulates a PS/2 mouse) and USB (HID boot protocol: no wheel, no keyboard LEDs) |
| Storage | SATA disks on AHCI controllers, NVMe drives, USB mass storage (bulk-only) on xHCI controllers |
| USB | xHCI controllers and hubs.  No EHCI, OHCI or UHCI: a machine whose USB ports are only USB 2 controllers is not supported |
| Wired network | Intel 8254x and 82574L (e1000, e1000e) |
| Wireless network | Intel Wireless 3165 (with firmware from a port) |
| IOMMU | Intel VT-d and AMD-Vi |
| Serial | A 16550 at COM1, if present; Inix runs without one |

Devices Inix has no driver for are left alone, and with an IOMMU their
DMA is blocked.

## 3.3. Preparing a configuration

Start from the default configuration and change what the machine
needs.  With `make menuconfig`:

- **Drivers.**  Keep usb if you boot from a USB drive or use a USB
  keyboard.  For a laptop with Intel's Wireless 3165, turn on iwm, and
  under it the firmware and `wpa_supplicant` (Section 3.6).
- **Disk image.**  Make the root partition as large as you want
  space: it holds the system, home directories, `/var` and the ports.
  Set "build ports on Inix" if you want clang and make on the machine
  (Chapter 9); this needs a root partition of 1 GiB or more.

Then build:

    host$ make olddefconfig
    host$ make

The result is `build/disk.img`, as for QEMU.

> **Tip:** before writing the image to a drive, try the same
> configuration in QEMU booted from USB, which exercises the same
> drivers: `make run BOOT_DISK=usb`.  Booting with `QEMU_EXTRA="-serial
> none"` also tries the path of a machine without a serial port.

## 3.4. Writing the image to a USB drive

On the build host, find the USB drive's device name, for example with
`lsblk`, and write the image to the whole drive (not to a partition on
it):

    host$ lsblk
    host$ sudo dd if=build/disk.img of=/dev/sdX bs=4M conv=fsync status=progress

Replace `/dev/sdX` with the drive.  The image's GPT describes the
image's size, not the drive's, so the rest of a larger drive stays
unused.

> **Warning:** `dd` overwrites the device you name without asking.
> Check the name twice: writing to the wrong disk destroys its
> contents.

## 3.5. Booting

1. In the machine's firmware settings, turn Secure Boot off: Inix's
   loader is not signed.
2. Plug in the drive and choose it from the firmware's boot menu (F12
   on many machines).
3. The loader prints nothing.  The kernel takes the screen at once,
   shows its banner and its messages, then hands the screen to the
   console server, which shows a login prompt on each of four
   terminals (Ctrl-Alt-F1 to F4, or Alt-F1 to F4).

The boot disk is found by the GPT partition the loader came from, so
`/etc/rc` mounts the right partitions as `blk/bootp1` and `blk/bootp2`
whatever controller the disk is on, and whatever other disks the
machine has.

### 3.5.1. When the boot stops

The kernel's messages, and those of every server, go to the screen
until the console takes over.  After that, the console shows the
kernel's later messages too: IOMMU faults, and drivers that fail.

- **init waits for each server and driver to announce itself.**  One
  that takes long is named on the screen, every ten seconds until it
  answers: `ahci: not started after 10 seconds: still waiting`.  That
  names the driver to look at.
- **IOMMU faults** name the device and the address it tried to reach:
  `iommu: ...: device 00:14.0: blocked DMA read at 0x8fa58000`.  A
  device the firmware keeps using (a USB controller emulating a
  keyboard for the firmware) may need a reserved region the firmware
  did not report.  Building with `CONFIG_IOMMU=n` turns the IOMMU off,
  to tell whether it is the cause.
- **A panic** takes the screen back from the console, draws the
  kernel log's last lines light on red, and the panic message and a
  stack trace below them.

Once logged in, `dmesg` shows the kernel's log, and
`/var/log/messages` the system log (Chapter 5).

> **Tip:** photographs of the screen are a perfectly good way to
> report a boot that stops.  Include the last screenful before it
> stopped.

## 3.6. Wi-Fi

The iwm driver supports Intel's Wireless 3165.  It needs two things
that are not part of the base system:

- **The card's firmware**, from the `net/iwm-firmware` port.  The
  firmware is Intel's, redistributable but not free software, and is
  downloaded from the linux-firmware repository when the port is
  built.
- **`wpa_supplicant`**, from the `net/wpa_supplicant` port, which
  joins WPA2 networks.

Turning on "Intel wireless firmware in the image" and "wpa_supplicant
in the image" under the iwm driver adds both ports to the image.  At
boot the driver registers the card at once, as `wl0`, and loads the
firmware as soon as `/local` is mounted.

Then join a network:

    # wifi scan
    # wifi join 'My network'
    Passphrase:
    wl0: in "My network", link up (an address comes by DHCP)

`wifi join` keeps the network in `/etc/wpa_supplicant.conf`, so it is
joined again at every boot.  Chapter 7 covers Wi-Fi in full, and its
limits: WPA2 or open networks only, at legacy rates.
