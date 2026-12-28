# Chapter 6. Storage

## 6.1. Synopsis

This chapter covers disks and file systems: how Inix names disks and
partitions, how to partition a disk, make, mount, check and repair
file systems, and how data reaches the disk.

After reading this chapter, you will know:

- how disks and partitions are named, and where to find them;
- which file systems Inix supports, and with which features;
- how to partition a disk with `gpt`, and make file systems on it;
- how mounting works with per-process namespaces;
- when changes reach the disk, and how to check a file system;
- what to expect of USB drives.

Before reading this chapter, you should know the file system layout
(Chapter 4, Section 4.6).

> **Warning:** the commands in this chapter work on whole disks and
> partitions.  A mistyped device name can destroy a file system.  Check
> `lsblk` before writing to a device.

## 6.2. Disks and partitions

The disk drivers register each disk, and each partition on it, as a
block device in `/srv/blk`:

| Name | What it is |
|---|---|
| `sd0`, `sd0p1`, ... | SATA disks (ahci) and their partitions |
| `nvme0n1`, `nvme0n1p1`, ... | NVMe namespaces (nvme) |
| `usb0`, `usb0p1`, ... | USB drives (usb) |
| `boot`, `bootp1`, ... | the disk the system booted from, again, whatever its driver |

Partitions come from a GPT, or from an MBR's primary partitions.  `boot`
is found by the GPT partition the loader was loaded from, so `/etc/rc`
can mount `blk/bootp1` and `blk/bootp2` without knowing what kind of
disk it is.

`lsblk` lists them with their sizes:

    $ lsblk
    NAME        SIZE(MiB) SECTOR  DESCRIPTION
    boot             1090    512  QEMU HARDDISK
    bootp1             64    512  efi
    bootp2           1024    512  linux
    sd0              1090    512  QEMU HARDDISK
    sd0p1              64    512  efi
    sd0p2            1024    512  linux

A disk's description is its model; a partition's is its type.

Each block device is also a file, `/srv/blk/<name>`, which root may
read and write at any offset with ordinary tools:

    # dd if=/srv/blk/sd0 of=/tmp/mbr bs=512 count=1
    # hexdump -C /tmp/mbr | head

Only root may use block devices.  Nothing stops root writing to a
partition that is mounted, behind its file system's back: as on other
systems, that is root's to avoid.

## 6.3. Supported file systems

| File system | Server | Support |
|---|---|---|
| ext2, ext3, ext4 | `ext2fs` | read-write, with the journal, extents, 64-bit, flex_bg, metadata checksums, huge files, htree directories (read as plain ones), and the other features `mke2fs` gives a new file system |
| | | read-only, for features it can read but not keep: quotas, bigalloc, project ids, an external journal |
| | | refused: inline data, encryption, meta_bg |
| FAT12, FAT16, FAT32 | `msdosfs` | read-write, with long names; every file belongs to root, mode 0644 (0444 if read-only) |
| the initrd | `tarfs` | read-only, the root until init mounts the disk's |

The root partition of the disk image is ext4, and the EFI system
partition FAT32.

## 6.4. Partitioning a disk

`gpt` shows and edits GUID partition tables, on a disk or a disk image
file.  Each change writes both copies of the table and a protective
MBR.

    # gpt show /srv/blk/sd1
    # gpt create /srv/blk/sd1
    # gpt add -t efi -s 64M -l boot /srv/blk/sd1
    # gpt add -l data /srv/blk/sd1

`gpt add` puts a partition in the first free space that holds it, on
a 1 MiB boundary, all of it unless `-s` gives a size.  Its type (`-t`)
is `efi`, `linux` (the default), `msdata` (FAT), `swap`, or a GUID.
`gpt remove -i index` removes one.  `gpt create -f` replaces a table
or file system already there.

> **Note:** drivers read a disk's partitions when they find it.  After
> changing the table of a disk in use, restart the system to see the
> new partitions in `/srv/blk`.

## 6.5. Making file systems

`mkfs.ext2` makes an ext2 file system, or with `-j` an ext3 one, and
`mkfs.fat` a FAT one, on a block device or a file:

    # mkfs.ext2 -j -L data /srv/blk/sd1p2
    # mkfs.fat -n BOOT /srv/blk/sd1p1

Both refuse a device that already holds a file system or partition
table, unless told to replace it (`mkfs.ext2 -F`, `mkfs.fat -I`).
`mkfs.fat` picks FAT12, FAT16 or FAT32 by size unless `-F` says which.
ext4 file systems are made on the host with `mke2fs`; ext2fs mounts
and keeps them.

## 6.6. Mounting

`mount` with no arguments lists what is mounted.  To mount a file
system, name its block device and a directory:

    # mount blk/sd1p2 /mnt
    # mount -r blk/usb0p1 /mnt                 # read-only
    # mount LABEL=music /mnt                   # by its label
    # umount /mnt

`mount` starts the file system's server, `/sbin/type`, for that
device, the type being what its superblock says (`-t ext2fs` or
`-t msdosfs` names it).  The server runs until the file system is
unmounted; it then writes everything back and exits.  The device may
be named as the name service has it (`blk/sd1p2`), by its path
(`/srv/blk/sd1p2`), or by its file system's label or UUID
(`LABEL=music`, `UUID=...`), which `lsblk -f` lists:

    $ lsblk -f
    NAME       TYPE     LABEL            UUID
    bootp1     msdosfs  INIX-ESP         7B6E-CD02  (sd0p1)
    bootp2     ext2fs   inix-root        8cc835ad-2222-4c48-a1cb-58b1f14251e3  (sd0p2)
    sd0p1      msdosfs  INIX-ESP         7B6E-CD02
    sd0p2      ext2fs   inix-root        8cc835ad-2222-4c48-a1cb-58b1f14251e3

A file system with errors noted on it (a check left some, or its
server found damage) is mounted read-only, and `mount` says how to
repair it (Section 6.8).

`/etc/fstab` (fstab(5)) lists the file systems to mount at boot, in
order, which `mount -a` mounts: a line for each, with the device, the
mount point, the type, options (`ro`, `noauto`, `nofail`, ...) and
`fsck`'s pass.  `mount /mnt` mounts what its line says.  The default:

    blk/bootp2      /       ext2fs   rw            0     1
    blk/bootp1      /boot   msdosfs  rw            0     2
    /local/bin      /bin    union    after,nofail  0     0

To mount a USB drive at boot whenever it is plugged in:

    LABEL=music     /music  ext2fs   ro,nofail     0     2

A file system mounted writable has its device to itself.  Its server
claims the device, and while it holds the claim the device can be
neither mounted writable again, under any of its names (the boot disk
is also `blk/boot`), nor written by anyone else: `mount`, `mkfs` and
`fsck` say the device is in use, and `dd` and `gpt` get `EBUSY`.  The
same goes for every device that overlaps it: a mounted partition's
disk cannot be repartitioned or reformatted.  `mkfs` and `fsck -y`
claim the device they work on in the same way.  Reading is always
allowed, and so is a read-only mount.

Mounting is per namespace (Chapter 8).  Each login session has a
namespace of its own, so a mount made in a session is seen only in
that session, even when root makes it.  To mount for everyone, mount
in the system's namespace with `sudo`, whose commands run there:

    $ sudo mount -t ext2fs blk/sd1p2 /mnt     # every session sees it

`mount -b dir path` shows a directory again at another path (a bind
mount), and `mount -a` and `mount -p` make union directories.  Chapter 8
covers them.

`umount` refuses while files are open on a file system.  `df` shows
how full each mounted file system is.

## 6.7. When data reaches the disk

File systems keep changes in memory and commit them every five
seconds, so a commit holds whole requests and many small writes cost
one trip to the disk.  `fsync(2)` on a file, and `sync`, commit at
once and flush the disk's own cache.  Unmounting and shutting down
commit everything.

So, as on other systems, a crash or power cut loses at most the last
few seconds of changes, and a program that must not lose a change
calls `fsync`.

- **ext4 and ext3** commit each batch as one transaction in the
  journal, writing file data before the metadata that points to it
  (as ext4's ordered mode does).  After a crash, the journal is
  replayed at the next mount, and the file system is consistent.  A
  read-only mount replays it in memory and writes nothing, leaving
  the journal for the next writable mount.
- **ext2 and FAT** have no journal.  After a crash, check them with
  `fsck` before mounting them again: the boot disk's are checked at
  boot (Section 6.8).

Both the metadata and the file data that a file system reads are
cached in memory (Chapter 15).  A file read again, such as the
compiler at each run, comes from memory.  The data cache grows to at
most half of the machine's memory, and the kernel takes it back as
other programs need memory: `free` shows it as cache.

## 6.8. Checking file systems

`fsck` checks a file system that is not mounted, and with `-y`
repairs what it can, through the checker for its type, `fsck.ext2` or
`fsck.fat`:

    # umount /mnt
    # fsck blk/sd1p2
    # fsck -y blk/sd1p2
    # fsck -y /mnt                  # as its line in /etc/fstab says

Without operands it checks the file systems `/etc/fstab` gives a pass
number, in pass order.

`fsck.ext2` checks every inode's blocks, every directory, link counts,
the bitmaps and free counts, and checksums.  It repairs bitmaps,
counts, link counts and checksums, and reports, but does not repair,
blocks claimed twice and inodes no directory names.  It exits 0 if
the file system is clean, 1 if it repaired it, 4 if errors are left,
and 8 if it could not check it.  A journal that needs recovery is
replayed by mounting: mount and unmount the file system first.  A
check that leaves errors notes them on the file system (ext2's
superblock state; FAT16's and FAT32's "no errors" bit in the FAT),
which is then mounted read-only until a check leaves none.

With `-p` (preen), they check only a file system that says it needs
it, and repair what `-y` does.  That is one not unmounted cleanly
(without a journal: ext2, FAT16 and FAT32 keep a flag; FAT12 has none,
so is always checked), or one with errors noted, by a check or by
ext2fs, which notes damage it finds while serving it.  ext2fs logs damage it finds (a bad checksum, an entry or block
number that cannot be) and notes it in the superblock.  `fsck.ext2 -p`
replays a journal itself, by having ext2fs mount the file system and
unmount it at once (`ext2fs -R`); a replayed journal needs no further
check.  `-f` checks in any case.

File systems are checked so at boot, before they are mounted (Section
5.3): the root by init, the rest of `/etc/fstab` by `/etc/rc` (`fsck
-p`).  A file system with errors left is mounted read-only (the root
is left so: its server refuses `mount -u` while errors are noted),
and the console says so, and how to repair it:

    mount: /boot has errors noted on it: it is mounted read-only; to
    repair it, as root: fsck -y blk/bootp1

A read-only mount does not claim the disk, so `fsck -y` can repair it
while it is mounted so; rebooting then mounts it afresh.  What the
checks said also goes to the system's log (when `/var` is writable).

## 6.9. USB drives

USB drives are served as `usb0`, `usb1`, ..., with their partitions,
like any disk:

    # mount -t msdosfs blk/usb0p1 /mnt

> **Note:** only drives that are plugged in when the system starts are
> served.  A drive plugged in later is noticed, but not served until
> the next boot.  Keyboards and mice may come and go at any time.

## 6.10. Disk images

`gpt`, `mkfs.ext2`, `mkfs.fat` and the `fsck` tools work on files as
well as devices, so a disk image can be made and checked on Inix:

    $ truncate -s 64M /tmp/disk.img
    $ gpt create /tmp/disk.img
    $ gpt add -l data /tmp/disk.img
    $ gpt show /tmp/disk.img

A file cannot be mounted directly; there is no loop device.
