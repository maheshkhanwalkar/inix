# Files: the VFS, libfs and the file systems

Three layers turn a path into bytes:

1. **libc** makes the path absolute and canonical and sends it to the
   process's namespace, its handle to the VFS.
2. **The VFS** (`servers/vfs`) finds the file system that holds the
   path in that namespace and forwards the request, with the caller's
   credentials in front.
3. **A file system server**, built on libfs (`lib/libfs`), checks
   permissions and does the work.  Opening a file returns a handle to
   the file system itself, so reads and writes skip the VFS.

## Paths in libc

The VFS takes only absolute, canonical paths: no `.`, no `..`, no
repeated or trailing slashes.  libc (`lib/libc/syscall/path.c`) makes
them so:

- a relative path is resolved against the working directory, which
  libc keeps as a string;
- for the `*at` calls, against the path the directory descriptor was
  opened as.

`..` is resolved before the VFS sees the path, so `..` after a symbolic
link to a directory goes back where the path came from, as in a shell,
not to the target's parent.

## The VFS

The VFS keeps mount tables, one per namespace (see
[namespaces.md](namespaces.md)).  An entry is one of:

- **a file system**: a handle to its server, and a description for
  listings (`ext2fs blk/bootp2`);
- **a bind**: a directory of another entry, shown again at another
  path.  `mount -b /data/home /home` shows `/data/home` at `/home`.  A
  bind forwards to the file system under it, with its directory put in
  front of the path.

A path request (`VFS_OPEN`, `VFS_STAT`, `VFS_MKDIR`, `VFS_RENAME`, ...)
goes like this:

1. The VFS asks the kernel who the caller is (`ipc_cred`).
2. It finds the longest mount point that is a prefix of the path,
   looking in the caller's namespace and those it is layered on.
3. It forwards the request to that entry's file system, with a
   `struct cred` in front of the path made relative to the file
   system's root.
4. It passes the reply back as it is: a handle (an open file) moves
   on, and bulk data is copied.

A request on a mount point itself that would change its directory
(`rmdir`, `rename`, ...) fails with `EBUSY`.  `rename` and `link`
across file systems fail with `EXDEV`.

**Symbolic links** are followed in the VFS, since a link may lead to
another file system.  A file system that meets a link on a path
doesn't follow it.  It answers `FS_FOLLOW` with:

- the link's target, as bulk data;
- how many components of the path come after the link;
- which of the request's paths it was on.

The VFS splices the target into the path and asks again, up to 16
links.  Links on the way to a node are always followed.  The last
component is followed by open (unless `O_NOFOLLOW`, or `O_CREAT` with
`O_EXCL`), stat, chmod and chown.

**Threads.**  A request waits for its file system's answer, and a file
system that hangs mustn't hold up the others.  So requests are served
by a pool of up to 32 threads, which grows when the last idle thread
takes a request.  The tables are under one lock, never held across a
call to a file system.  Entries and namespaces are reference-counted,
so one unmounted while requests to it are under way lives until they
finish.  A mount made by a user (not root) may have at most 8 requests
waiting on it, so that a server of theirs that never answers can't
take every thread.

**Mounting** (`VFS_MOUNT`) takes a path, a description and a handle to
a file system server.  `mount -t ext2fs blk/bootp2 /data`:

1. starts `/sbin/ext2fs blk/bootp2` with `spawnv_server`;
2. waits for it to announce itself;
3. sends its handle to the VFS.

The server opens the block device itself, by looking up its name.
It runs until it is unmounted.

**Unmounting** (`VFS_UNMOUNT`) asks the file system first.  It refuses
while files are open, unless forced (shutdown forces it).  Otherwise it
writes everything back and exits.  The VFS refuses to unmount a file
system with another mounted inside it, or shown by a bind, unless
forced.  The root never goes.

**Made-up directories.**  A namespace made with `ns_new` has no root,
so the VFS makes up the directories above its mount points: read-only,
listing only what is below them.  See
[namespaces.md](namespaces.md#made-up-directories).

**Union directories** (`mount -a`, `mount -p`, `vfs_union`) show
several directories at one path, searched in order, and listed
together, each name once: `mount -p $HOME/bin /bin` puts your own
commands in front of the system's.  See
[namespaces.md](namespaces.md#union-directories).

**Mounting a file** (`VFS_MOUNT_FILE`, `vfs_mount_file`) shows one open
file at a path: a login session's terminal at `/dev/tty`.  Opening the
path gives a copy of the file; stat gives its status; nothing else
works through the path.

**Who may change the tables:** in the system namespace, root only.  In
any other namespace, whoever holds it.  Login sessions have namespaces
of their own, so root changes the system's with `sudo mount`.

## libfs

Every file system except the VFS is built on libfs (`<inix/fs.h>`,
`lib/libfs/fs.c`).  A file system implements `struct fs_ops` on a node
type of its own:

- `lookup`, `put`, `stat`, `read`, `readdir`: required;
- `write`, `truncate`, `create`, `mkdir`, `unlink`, `rmdir`, `rename`,
  `symlink`, `link`, `chmod`, `chown`, `utimes`, `statfs`, `unmount`:
  optional.  Leaving one out makes it fail with `EROFS`, `EPERM` or
  `ENOSYS`;
- `sync`: write back what changed (a commit), and `sync_due`: is one
  due now?  Both optional;
- `concurrent`: a flag, set if lookups and reads may run in several
  threads at once (below).

It then calls `fs_serve(&ops)`.  libfs does the rest.

- **The two protocols.**  Requests on `BADGE_SERVICE`, the handle the
  VFS holds, are path requests, with the caller's credentials in front.
  Every other badge is an open file, which takes `FILE_*` requests.
- **Open files.**  An open file is a slot in libfs's table.  Its badge
  is the slot index plus the slot's generation, so a handle to a closed
  file never reaches the next file in its slot.  The open file keeps
  the node and the access mode it was opened with.  Its badge is
  watched: it stays open while anyone holds a handle to it, and goes
  (with its open file locks) when the kernel says the last is gone.
  `FILE_CLOSE` only drops the caller's POSIX locks on the file.
- **Permissions** are checked here, once, for every file system alike:
  the owner, group and other bits, and the sticky bit of directories,
  against the credentials the VFS passed.  After that an open file
  allows what it was opened for, as in Unix.  New nodes belong to the
  caller, and to the group of their directory, as on BSD.
- **Links.**  libfs finds symbolic links on each path and answers
  `FS_FOLLOW` for them, so operations only see paths without links on
  the way.
- **Commits.**  A request that changes something leaves the change in
  memory and marks the file system dirty.  A thread of libfs's calls
  `sync` `COMMIT_SECONDS` (5) after the first change, between requests,
  so a commit holds whole requests.  So does `fsync`, and `sync(2)`,
  which the VFS passes on as `FILE_SYNC` to every file system the
  namespace sees (`VFS_SYNC`); both then flush the disk's cache.  A
  file system may ask for a commit sooner (`sync_due`: ext2fs, when its
  journal would be half full).  Unmounting commits, and init's shutdown
  unmounts everything and syncs the root.  So, as on other systems, a
  crash loses up to the last few seconds of changes, and an
  application that must not lose one calls `fsync`.
- **Threads.**  A file system that sets `concurrent` (ext2fs, msdosfs)
  is served by a pool of up to 8 threads, grown as the VFS's is, so
  that a request waiting for the disk does not hold up the others.
  Lookups, `stat`, `read` and `readdir` run together; anything that
  changes something, or uses a table that those do not lock (file
  locks, `statfs`, sync, unmount, the kernel's notifications), runs
  alone, with nothing else under way.  A readers-writer lock that lets
  a waiting writer in first keeps them apart.  The file system locks
  whatever its looking operations change themselves: its table of nodes
  in use, say.  Other file systems are served one request at a time.
- **`O_CREAT` cleanup.**  An open with `O_CREAT` that fails after
  creating the file removes it again.
- **Locks** (`FILE_LOCK`, `lib/libfs/lock.c`): POSIX record locks,
  owned by a process, and whole-file locks owned by an open file
  (`flock`, and Linux's open file description locks).  The two kinds
  don't see each other, as on Linux.  A lock that has to wait is
  answered later (`SERVER_DEFER`).  A dead process's locks are freed
  when the kernel says it is gone (`ipc_watch`).

**The block cache** (`<inix/bcache.h>`, `lib/libfs/bcache.c`) is a hash
table of buffers by block number, with an LRU list of those nobody
holds.  The calls are `bread`, `bget`, `bdirty`, `brelse`, `bflush` and
`bsync`.  It starts with a fixed set of buffers, and grows when all are
held: by dirty blocks a journalling file system keeps until its commit,
or by threads holding them all at once.  File data mostly bypasses the
cache: `bdirect_io` transfers runs of contiguous blocks straight
between the disk and the request's buffer.

Several threads may use the cache: its table, list and counts are under
a lock.  A block being read in is in the table already, marked busy, so
a second thread wanting it waits for that read, not the disk, and
others carry on.

## devfs

devfs (`servers/devfs`) is `/dev`: `null`, `zero`, `full`, `random`,
`urandom`, and a stand-in `tty` that a session's terminal covers (see
[namespaces.md](namespaces.md)).  It is a fixed table of character
devices, mode 0666; init mounts it after `/srv`.  See `man 4 devfs`.

## procfs

procfs (`servers/procfs`) is `/proc`: a directory for each process,
with `status` (key-value lines: name, ids, threads, memory, state),
`ns` (its namespace's mount table) and `ctl` (write `kill`, `stop`,
`cont`, ... to signal it).  It keeps nothing: each lookup asks the
kernel (`proc_info`), and each read makes the text anew.  The files
belong to the process's user: `status` is anyone's to read, `ns` the
user's, and `ctl` the user's to write.  `ns` comes from the VFS
(`VFS_MOUNTS` with a pid), which asks the kernel which handle is the
process's namespace (`proc_ns`).  `ps` reads `status`.  See
`man 4 procfs`.

## tarfs

tarfs (`servers/tarfs`) serves the initrd as the root, read-only.

- init gives it the initrd's memory as a device resource, which the
  kernel maps read-only.
- At start-up it indexes the archive into a tree of nodes.  File data
  is read straight from the archive.
- Directories that appear only as path prefixes are made up.
- Symbolic links are kept; hard links aren't.

## msdosfs

msdosfs (`servers/msdosfs`) serves FAT12, FAT16 and FAT32, with long
names, read-write.

- **Nodes.**  FAT has no inodes, so a file is known by the position of
  its directory entry, and nodes for files in use are kept in a table
  by that position.  A directory is known by its first cluster.
- **Owners and modes.**  Everything belongs to root.  Directories are
  0755.  Files are 0644, or 0444 with the read-only attribute, which
  a file created without write permission gets.  There is no `chmod`
  or `chown`.
- **I/O.**  Metadata (the FATs, directories) goes through the block
  cache in sectors.  File data goes directly, in runs of contiguous
  clusters.

## ext2fs

ext2fs (`servers/ext2fs`) serves ext2, ext3 and ext4.

What it does with a file system depends on its features:

| Mode | Features |
|---|---|
| read-write | ext2; ext3 and ext4 with what mke2fs gives them: journal, extents, 64bit, flex_bg, metadata_csum, huge_file, dir_nlink, extra_isize, uninit groups, htree directories |
| read-only | other features it can read: quotas, bigalloc, project ids, an external journal, ... |
| refused | features it can't read: inline data, encryption, meta_bg, ... |

Its parts (`servers/ext2fs/ext2fs.h`):

| File | What it does |
|---|---|
| `group.c` | the superblock and block groups: allocation, bitmaps, uninitialized groups made up as Linux makes them |
| `inode.c` | inodes, read and written whole; block maps (direct and indirect) and file data |
| `extent.c` | ext4's extent trees: lookup, growing, splitting, a full root moving down a level |
| `dir.c` | directories; an htree directory is read as a plain one, and its index is dropped when it changes (as Linux and e2fsck accept) |
| `csum.c` | CRC32C on all metadata (metadata_csum), CRC16 on group descriptors (uninit_bg) |
| `journal.c` | the JBD2 journal |

**The journal.**  With a journal, the changes of the requests since
the last commit are one transaction (see Commits, above):

1. File data is written first, straight to the disk, as in ext4's
   ordered mode.
2. The dirty metadata blocks, kept in the cache until then, go to the
   start of the log, then a commit block.
3. The blocks are written in their places.
4. The log is marked empty.

The disk's cache is flushed between the steps.  The log holds at most
one transaction, so no revoke records are needed.  A block freed is not
used again until the commit that frees it: file data goes to the disk
ahead of its commit, and must not land in a block that a crash would
give back to the file it was freed from.  When space runs short, a
request that may allocate commits first, so that waiting frees are had
again.  A journal left by a
crash is replayed at mount, as jbd2 replays it, checksums included.

## Block devices

The disk drivers (ahci, nvme) serve each disk and each partition as a
block device, a badge on their endpoint, registered in `/srv/blk`:
`sd0`, `sd0p1`, ... for SATA, `nvme0n1`, `nvme0n1p1`, ... for NVMe
namespaces.  The protocol is `BLK_INFO` (sector count and size),
`BLK_READ`, `BLK_WRITE` and `BLK_SYNC` (flush the disk's cache).  Only
root may use a block device.  `lsblk` lists them.  libblk does all of
this, and the partition tables; a driver only moves sectors.

Each block device is also a file, for programs (`dd`, `gpt`, `mkfs.*`,
`fsck.*`) to open as `/srv/blk/<name>`: `FILE_READ` and `FILE_WRITE` at
any byte offset (a write that covers part of a sector reads the sector
first; a read returns up to one transfer), `FILE_STAT` (`S_IFBLK`, the
size, and the sector size as `st_blksize`) and `FILE_SYNC`.  Nothing
stops writing to a mounted partition behind its file system server:
as elsewhere, that is root's to avoid.

The disk the system booted from is also `blk/boot`, and its partitions
`blk/bootp1`, ...: the loader finds the GPT partition it was loaded
from in its UEFI device path, and passes its unique GUID on (through
the kernel, to drivers' `SYS_bootinfo`).  `/etc/rc` mounts those,
whichever controller the disk is on.  (A copy of the disk has the same
GUIDs: with both attached, `blk/boot` is whichever was registered last.)
