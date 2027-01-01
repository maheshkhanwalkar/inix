# Chapter 15. File Systems

## 15.1. Synopsis

Three layers turn a path into bytes: the C library, which makes the
path canonical; the VFS, which finds the file system that holds it in
the caller's namespace; and a file system server, built on libfs,
which checks permissions and does the work.  This chapter describes
each layer, the caches, and the file systems themselves.

After reading this chapter, you will know:

- how paths are resolved, symbolic links included, and why `..` is
  resolved by name;
- what the VFS does, and what it deliberately does not do;
- what libfs gives a file system: open files, permissions, commits,
  threads and locks;
- how the block cache and the file data cache work, and how they stay
  consistent with the disk;
- how tarfs, msdosfs, ext2fs and 9p are built, and how ext2fs's
  journal works.

## 15.2. Paths in the C library

The VFS takes only absolute, canonical paths: no `.`, no `..`, no
repeated or trailing slashes.  The C library
(`lib/libc/syscall/path.c`) makes them so: a relative path is resolved
against the working directory, which the C library keeps as a string,
or for the `*at` calls against the path the directory descriptor was
opened as.

`..` is therefore resolved before the VFS sees the path, by name: `..`
after a symbolic link to a directory goes back where the path came
from, as in a shell, not to the target's parent.  This differs from
POSIX, and is the price of a VFS that never needs to walk a path
backwards through file systems.

## 15.3. The VFS

The VFS (`servers/vfs`) keeps mount tables, one per namespace
(Chapter 14).  An entry is one of:

- **a file system**: a handle to its server, and a description for
  listings (`ext2fs blk/bootp2`);
- **a bind**: a directory of another entry, shown again at another
  path, which forwards to the file system under it with its directory
  put in front of the path;
- **a union** of up to 8 binds;
- **a file** or **a service**, shown at a path (Chapter 14).

### 15.3.1. Path requests

A path request (`VFS_OPEN`, `VFS_STAT`, `VFS_MKDIR`, `VFS_RENAME`, ...)
goes like this:

1. The VFS asks the kernel who the caller is (`ipc_cred`).
2. It finds the longest mount point that is a prefix of the path, in
   the caller's namespace and those it is layered on.
3. It forwards the request to that entry's file system, with a
   `struct cred` in front of the path made relative to the file
   system's root.
4. It passes the reply back as it is: a handle (an open file) moves on,
   and bulk data is copied.

A request on a mount point itself that would change its directory
(`rmdir`, `rename`) fails with `EBUSY`.  `rename` and `link` across
file systems fail with `EXDEV`.

The VFS never sees reads or writes: opening a file returns a handle to
the file system itself.  Its work is proportional to the number of
path operations, not to the amount of data.

### 15.3.2. Symbolic links

Symbolic links are followed in the VFS, since a link may lead to
another file system.  A file system that meets a link on a path does
not follow it; it answers `FS_FOLLOW` with the link's target, how many
components of the path come after the link, and which of the request's
paths it was on.  The VFS splices the target into the path and asks
again, up to 16 links.  Links on the way to a node are always
followed; the last component is followed by open (unless
`O_NOFOLLOW`, or `O_CREAT` with `O_EXCL`), stat, chmod and chown.

### 15.3.3. Threads

A request waits for its file system's answer, and a file system that
hangs must not hold up the others.  So requests are served by a pool of
up to 32 threads, which grows when the last idle thread takes a
request.  The tables are under one lock, never held across a call to a
file system.  Entries and namespaces are reference-counted, so one
unmounted while requests to it are under way lives until they finish.
A mount made by a user other than root may have at most 8 requests
waiting on it, so that a server of theirs that never answers cannot
take every thread.

### 15.3.4. Mounting and unmounting

`VFS_MOUNT` takes a path, a description and a handle to a file system
server.  `mount -t ext2fs blk/usb0p1 /mnt` starts `/sbin/ext2fs
blk/usb0p1` with `spawnv_server`, waits for it to announce itself, and
sends its handle to the VFS.  The server opens the block device itself,
by looking its name up in `/srv`, and runs until it is unmounted.

`VFS_UNMOUNT` asks the file system first.  It refuses while files are
open, unless forced, as shutdown forces it.  Otherwise it writes
everything back and exits.  The VFS refuses to unmount a file system
with another mounted inside it, or shown by a bind, unless forced.
The root goes only when forced, as init forces it last at shutdown.

`VFS_MOUNT` with `VFS_MOUNT_REPLACE` mounts over a mount point that
is in use, in place of what was there, whose server is told to go:
init puts the root on the disk so, over the initrd.  `VFS_REMOUNT`
asks a file system mounted read-only to become writable, which a
server does through libfs's `remount` op (`mount -u`).

In the system namespace only root may change the tables; in any other,
whoever holds it.

## 15.4. libfs

Every file system except the VFS is built on libfs (`<inix/fs.h>`,
`lib/libfs/fs.c`).  A file system implements `struct fs_ops` on a node
type of its own:

- `lookup`, `put`, `stat`, `read`, `readdir`: required;
- `write`, `truncate`, `create`, `mkdir`, `unlink`, `rmdir`, `rename`,
  `symlink`, `link`, `chmod`, `chown`, `utimes`, `statfs`, `unmount`:
  optional, failing with `EROFS`, `EPERM` or `ENOSYS` if left out;
- `sync`, to write back what changed (a commit), and `sync_due`, to say
  whether one is due now: optional;
- `concurrent`: a flag, set if lookups and reads may run in several
  threads at once;
- `open`, `request`, `release` and `notify`, for devices (below):
  optional.

It then calls `fs_serve(&ops)`, and libfs does the rest:

- **Two protocols.**  Requests on `BADGE_SERVICE`, the handle the VFS
  holds, are path requests, with the caller's credentials in front.
  Every other badge is an open file, which takes `FILE_*` requests.
- **Open files.**  An open file is a slot in libfs's table, badged with
  its index and generation.  It keeps the node and the access mode it
  was opened with.  Its badge is watched: it stays open while anyone
  holds a handle to it, and goes, with its open file locks, when the
  kernel says the last is gone.  `FILE_CLOSE` only drops the caller's
  POSIX locks on it.
- **Permissions** are checked here, once, for every file system alike:
  the owner, group and other bits, and the sticky bit of directories,
  against the credentials the VFS passed.  After that, an open file
  allows what it was opened for, as in Unix.  New nodes belong to the
  caller, and to the group of their directory, as on BSD.
- **Links.**  libfs finds symbolic links on each path and answers
  `FS_FOLLOW` for them, so a file system's operations only see paths
  without links on the way.
- **Commits.**  A request that changes something leaves the change in
  memory and marks the file system dirty.  A thread of libfs's calls
  `sync` five seconds after the first change, between requests, so a
  commit holds whole requests.  `fsync`, and `sync(2)`, which the VFS
  passes on to every file system the namespace sees (`VFS_SYNC`),
  commit at once and flush the disk's cache.  A file system may ask for
  a commit sooner (`sync_due`: ext2fs does when its journal would be
  half full).
- **Threads.**  A file system that sets `concurrent` (ext2fs, msdosfs)
  is served by a pool of up to 8 threads, so that a request waiting for
  the disk does not hold up the others.  Lookups, `stat`, `read` and
  `readdir` run together; anything that changes something, or uses a
  table those do not lock (file locks, `statfs`, sync, unmount, the
  kernel's notifications), runs alone.  A readers-writer lock that lets
  a waiting writer in first keeps them apart.  Other file systems are
  served one request at a time.
- **`O_CREAT` cleanup.**  An open with `O_CREAT` that fails after
  creating the file removes it again.
- **Watches** (`FILE_WATCH`, `lib/libfs/watch.c`), for inotify (libc,
  Section 19.7.2).  A watch of a file is an open file of its own, which
  keeps the events not yet read: the file's (written, truncated, its
  attributes changed, closed after writing, renamed, deleted) and, for
  a directory, its entries' (made, removed, renamed, written).  The
  requests that change things make them, running alone; reads and
  polls of a watch take its lock.  A watch names its inode by number
  and holds no node: an inode deleted ends its watches, so one made
  later with the number again is not reported to them.  Events cost
  nothing while nothing is watched; then, finding the directory an
  event is for costs a lookup.
- **Locks** (`FILE_LOCK`, `lib/libfs/lock.c`): POSIX record locks,
  owned by a process, and whole-file locks owned by an open file
  (`flock`, and Linux's open file description locks), which do not see
  each other, as on Linux.  A lock that must wait is answered later
  (`SERVER_DEFER`).  A dead process's locks are freed when the kernel
  says it is gone (`ipc_watch`).
- **Devices.**  A driver may serve its devices as a small file system
  of its own, as graphics drivers serve `/dev/dri` (Chapter 17,
  Section 17.9).  With the device operations, each open of a node that
  is not a directory gets state of its own from `open`, after the
  permission checks (a device may be opened for writing without a
  `write` operation).  Every request on the open file goes to
  `request` first, handle and all, which answers those it knows
  (`FILE_IOCTL`, `FILE_MAP`, `FILE_POLL`, its own `FILE_READ`, perhaps
  later, with `SERVER_DEFER`) and returns `FS_UNHANDLED` for the rest,
  which libfs answers as for any file.  `release` is called when the
  open file goes.  A thread of the driver's own (one taking the
  device's interrupts) calls `fs_notify` to have `notify` called with
  the requests, as one of them: so the device's state changes alone.

## 15.5. The caches

libfs gives disk file systems two caches (`<inix/bcache.h>`,
`lib/libfs/bcache.c`), one for metadata and one for file data, and
every file system its files as memory objects to map (Section 15.5.3).

### 15.5.1. The block cache

Metadata, bitmaps, inodes, directories, extent and indirect blocks,
the FAT, goes through the *block cache*, in the file system's block
size: a hash table of buffers by block number, with an LRU list of
those nobody holds.  The calls are `bread`, `bget`, `bdirty`, `brelse`,
`bflush` and `bsync`.  It starts with a fixed set of buffers and grows
when all are held: by dirty blocks a journalling file system keeps
until its commit, or by threads holding them all at once.

Several threads may use the cache.  A block being read in is in the
table already, marked busy, so a second thread wanting it waits for
that read, not the disk, and others carry on.  Each buffer has a
*checked* flag, which the file system sets once it has verified the
block (its checksum, say) and which is cleared whenever the block comes
from the disk again, so a block is verified once per read from the
disk, not once per use.

### 15.5.2. The file data cache

File data goes through `bdirect_io`, which bypasses the block cache
and transfers runs of contiguous blocks between the disk and the
request's buffer, keeping what it reads, and the whole blocks it
writes, in a second cache: the *file data cache*, keyed by block number
on the disk, the least recently used reused first.  A file read again,
such as the compiler at each run of `cc`, comes from memory.

Every write to the device, whoever makes it (the block cache, the
journal, `bdirect_io`), passes its data on to any cached copy of the
blocks it covers, at the lowest level (`transfer`).  So a cached copy
never disagrees with the disk, whatever its block has become since it
was cached: a freed file block reused for metadata, or a journal
replay, keeps it right without the file system having to say anything.

The blocks' contents are kept in a discardable memory object (Section
11.4.5), each block in a slot of whole pages; the server keeps only
the table and the list.  So the cache may grow to half of the
machine's memory (at most 2 GiB), taking what nothing else uses: when
memory runs out, the kernel takes back the pages read least lately,
and the allocation that ran short goes on.  A block whose pages were
taken is found missing (`ENOENT`) the next time it is read or
updated; it is forgotten and read again from the disk.  Hits cost a
system call each, to copy the block out, which measured no slower
than the `memcpy` it replaced.

### 15.5.3. Files as memory objects

Programs and libraries are mapped as private copies of a memory
object holding the file (`FILE_MAP` with `FILE_MAP_COPY`,
`lib/libfs/filemap.c`), so every process running a program shares the
pages none of them writes (Section 11.4.4).  libfs makes a file's
object at its first such map, reading the file in whole, and hands out
read-only handles to it.  The object never changes: a write to the
file, or a truncation, retires it, and the next map makes another,
while those who mapped the old keep it, as copies they were.  An
object is also checked, before it is handed out again, against the
file's inode, size and modification time, which catch the rest (a
file truncated by its open, an inode reused).  The objects of the
files mapped last are kept (sixteen, and at most 128 MiB), so the next
spawn of a program finds its object made; an object outlives that
while anyone maps it.  Its memory is the server's, charged to its
domain, and is not taken back when memory runs short, as the file
data cache's is.  Every libfs file
system has them, tarfs's `/lib` and ext2fs's `/local/lib` among them;
a file larger than a memory object can be (256 MiB) is read in by the
mapper instead.

## 15.6. Block devices

The disk drivers serve each disk and each partition as a block device,
registered in `/srv/blk`.  The protocol is `BLK_INFO` (the sector count
and size), `BLK_READ`, `BLK_WRITE` and `BLK_SYNC` (flush the disk's
cache), at most 64 KiB per request, and only root may use it.  Each
block device is also a file, for `dd`, `gpt`, `mkfs.*` and `fsck.*`.

`BLK_CLAIM` makes a device ours alone to write: it returns a new
handle, with a watched badge, and while any copy of it is open the
device and every device that overlaps it (a disk and its partitions,
and the boot disk under its `blk/boot` names) can be neither claimed
again nor written through any other handle (`EBUSY`).  A file system
server claims its device unless it mounts read-only (`bdev_open`), and
`mkfs.*` and repairing `fsck.*` claim theirs (`blk_claim_fd`).  The
claim goes when its holder closes it or dies, as the driver hears
from the kernel (`IPC_NOTIFY_RELEASED`).
Chapter 17 describes the drivers and libblk, which serves both.

## 15.7. devfs and procfs

devfs (`servers/devfs`) is `/dev`: `null`, `zero`, `full`, `random`,
`urandom`, and a stand-in `tty` that a session's terminal covers
(Chapter 14).  It is a fixed table of character devices, mode 0666,
and an empty directory, `dri`, where init mounts the graphics driver
(Chapter 17, Section 17.9).

procfs (`servers/procfs`) is `/proc`: a directory for each process,
with `status` (key-value lines: name, ids, threads, memory, state),
`ns` (its namespace's mount table) and `ctl` (write `kill`, `stop`,
`cont`, ... to signal it).  It keeps nothing: each lookup asks the
kernel (`proc_info`), and each read makes the text anew.  The files
belong to the process's user: `status` is anyone's to read, `ns` the
user's, and `ctl` the user's to write.  `ns` comes from the VFS, which
asks the kernel which handle is the process's namespace (`proc_ns`).

## 15.8. tarfs

tarfs (`servers/tarfs`) serves the initrd as the root, read-only,
until init mounts the root file system from the disk in its place
(`VFS_MOUNT_REPLACE`), and the server exits.  init gives it the initrd's memory as a device resource, which the kernel
maps read-only.  At start-up it indexes the archive into a tree of
nodes; file data is read straight from the archive.  Directories that
appear only as path prefixes are made up.  Symbolic links are kept;
hard links are not.

## 15.9. msdosfs

msdosfs (`servers/msdosfs`) serves FAT12, FAT16 and FAT32, with long
names, read-write.

- **Nodes.**  FAT has no inodes, so a file is known by the position of
  its directory entry, and nodes for files in use are kept in a table
  by that position.  A directory is known by its first cluster.
- **Owners and modes.**  Everything belongs to root.  Directories are
  0755; files 0644, or 0444 with the read-only attribute, which a file
  created without write permission gets.  There is no `chmod` or
  `chown`.
- **I/O.**  The FATs and directories go through the block cache in
  sectors; file data through the file data cache, in runs of contiguous
  clusters.
- **Clean unmounts.**  FAT16 and FAT32 keep a "cleanly unmounted" bit in
  the second FAT entry, as Windows does.  msdosfs clears it when it
  mounts a file system writable, on the disk before anything else, and
  sets it again on unmount; `fsck.fat -p` checks one with it clear.
  Its "no errors" bit, beside it, `fsck.fat` clears when it leaves
  errors, and sets once none are left; while it is clear, msdosfs
  mounts the file system read-only and refuses `mount -u`.

## 15.10. ext2fs

ext2fs (`servers/ext2fs`) serves ext2, ext3 and ext4.  What it does
with a file system depends on its features:

| Mode | Features |
|---|---|
| read-write | ext2; ext3 and ext4 with what `mke2fs` gives them: journal, extents, 64bit, flex_bg, metadata_csum, huge_file, dir_nlink, extra_isize, uninit groups, htree directories |
| read-only | other features it can read: quotas, bigalloc, project ids, an external journal |
| refused | features it cannot read: inline data, encryption, meta_bg |

Its parts (`servers/ext2fs/ext2fs.h`):

| File | What it does |
|---|---|
| `group.c` | the superblock and block groups: allocation, bitmaps, uninitialized groups made up as Linux makes them |
| `inode.c` | inodes, read and written whole; block maps (direct and indirect) and file data |
| `extent.c` | ext4's extent trees: lookup, growing, splitting, a full root moving down a level |
| `dir.c` | directories; an htree directory is read as a plain one, and its index is dropped when it changes (as Linux and e2fsck accept) |
| `csum.c` | CRC32C on all metadata (metadata_csum), CRC16 on group descriptors (uninit_bg) |
| `journal.c` | the JBD2 journal |

Without a journal, the superblock's state says the file system is not
clean while it is mounted writable; with one, the journal's "needs
recovery" flag says so, as Linux has it.  Damage found while serving
(a bad checksum, a bad directory entry or extent tree, an inode or
block number that cannot be, a block or inode freed twice) fails the
request with `EIO`, is logged (the first ten times) and is noted in
the superblock (`STATE_ERROR`, at the next commit), so that
`fsck.ext2 -p` checks the file system at the next boot.  The rest is
served on.  `ext2fs -R` mounts a file system writable, which replays
its journal and finishes its orphans, then unmounts it and exits:
`fsck.ext2 -p` uses it.

### 15.10.1. The journal

With a journal, the changes of the requests since the last commit are
one transaction:

1. File data is written first, straight to its place, as in ext4's
   ordered mode.
2. The dirty metadata blocks, kept in the block cache until then, go to
   the start of the log, then a commit block.
3. The blocks are written in their places.
4. The log is marked empty.

The disk's cache is flushed between the steps.  The log holds at most
one transaction, so no revoke records are needed.  A block freed is
not used again until the commit that frees it: file data goes to the
disk ahead of its commit, and must not land in a block that a crash
would give back to the file it was freed from.  When space runs short,
a request that may allocate commits first, so that waiting frees are
had again.  A journal left by a crash is replayed at mount, as jbd2
replays it, checksums included.  Mounting read-only, the server writes
nothing, not even the journal: it replays the journal in memory, into
an overlay over the device (`bdev_overlay`, in libfs), so that reading
a block the journal holds gives the journal's copy.  The disk keeps its
journal for the next writable mount to replay.  So a read-only mount
works on a write-protected disk, and on one mounted writable elsewhere
(whose journal always says it needs recovery), without touching it.

## 15.11. 9p: the host's directories

9p (`drivers/9p`) serves a directory of the host's, which a virtual
machine shares with QEMU's `-virtfs` (the virtio 9P device), as a file
system: `mount -t 9p tag dir`, the tag being the share's
`mount_tag`.  It speaks 9P2000.L, Plan 9's file protocol in the dialect
Linux's v9fs speaks (Linux's open flags, errors and attributes), over
the device's one virtio queue, through libvirtio: one request at a
time, a reply waited for before the next, as libfs serves it.

- **Fids.**  9P names files by numbers the client chooses: the share's
  root has one (`Tattach`), and each node libfs looks up another,
  walked to from the root by its path (`Twalk`) and given back when the
  node is put (`Tclunk`).  An opened fid can no longer be walked from,
  so reading and writing go through fids of their own, made from the
  node's when first wanted and kept while it is.
- **Owners.**  libfs checks permissions against what the host says of
  each file (`Tgetattr`).  On the host, everything is done as QEMU's
  user; with `security_model=none` files keep their host owners, and a
  `chown` the host does not allow fails.
- **No cache.**  Data goes to the host as it is written, and is read
  from it each time, so what the host changes is seen at once; there
  is nothing to commit.  (Programs mapped from it are kept, as from any
  file system, while their size and times are unchanged: Section
  15.5.3.)

The tests share a directory of the build's with the machine (`share`);
the ports' runner (Chapter 9) shares the build directory itself.  The
server is started by `mount`, as root, so it is given only a device
whose DMA an IOMMU confines (Section 17.3): on amd64's QEMU machines,
but not on arm64's, where Inix drives no IOMMU, so there is no 9p
there yet.
