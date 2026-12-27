# Appendix A. Glossary

Terms used in this handbook with a meaning particular to Inix, or
easily confused with their meaning elsewhere.  The chapter given is
where the term is described.

**announce**
: What a newly started server does when it is ready: it sends its
  endpoint to its parent on its `boot` handle (`server_announce`).
  The parent's `spawn_server` waits for it.  (Chapter 13)

**badge**
: A 64-bit value carried by a handle, set when the handle is made and
  never changed, and delivered with every message sent through it.
  Servers use badges to name their objects and to tell clients apart.
  (Chapter 12)

**BADGE_SERVICE**
: Badge 1, which marks a handle to a service itself rather than to one
  of its objects: what the name service hands out.  (Chapter 12)

**big kernel lock**
: The single lock the kernel takes on entry and holds until it returns
  to user mode or switches thread.  (Chapter 11)

**bulk data**
: The part of a message, up to 64 KiB, that the kernel copies from the
  sender's memory to the receiver's, as opposed to the four words
  carried in registers.  (Chapter 12)

**charged**
: The user a process's use of shared tables counts against
  (`cred.charged`): its own user in domain 0, or whoever made the
  outermost jail around it.  (Chapter 11)

**device resource**
: A kernel object naming a range of physical memory, I/O ports,
  interrupts or PCI functions that its holder may use.  The only way a
  driver reaches hardware.  (Chapter 11)

**domain**
: See *process domain*.

**driver rights**
: The `SPAWN_DRIVER` flag: the right to DMA memory where no IOMMU
  confines the device, and to the boot information.  (Chapter 11)

**endpoint**
: A kernel object that a server receives messages on.  Only threads of
  its owner receive; others send through handles.  (Chapter 12)

**file data cache**
: libfs's cache of file contents, by disk block, which every write to
  the disk keeps up to date.  (Chapter 15)

**file mount**
: A single open file shown at a path in a namespace, such as a
  session's `/dev/tty`.  (Chapter 14)

**ghost**
: The exited child that the C library's `vfork` emulation leaves when
  a vfork child exits instead of exec'ing: a pid `waitpid` reports,
  with no process behind it.  (Chapter 19)

**handle**
: A small integer indexing a process's handle table, naming a kernel
  object: a process, an endpoint, a device resource or a memory object.
  (Chapter 11)

**image port**
: A port whose package is installed in the disk image at build time,
  chosen in the configuration.  (Chapter 9)

**initrd**
: The tar archive of every program, manual page and default
  configuration file, loaded by the loader and served read-only by
  tarfs as the root file system.  (Chapter 10)

**jail**
: A process domain together with a namespace that holds only part of
  the system, and optionally a network and resource limits of its own.
  (Chapter 8)

**machine's root**
: Root in domain 0 (`cred_is_root`): the only user with powers beyond
  its own files, such as restarting the machine.  (Chapter 11)

**made-up directory**
: A directory the VFS invents above a namespace's mount points when
  nothing is mounted there, so that `/` and `/srv` can be listed in a
  sandbox.  (Chapter 14)

**memory object**
: A kernel object holding pages that several processes may map, by
  passing its handle.  A discardable one holds a cache, whose pages
  the kernel takes back when memory runs out.  (Chapter 11)

**name service**
: init's table of names to handles (`console`, `blk/sd0p1`, ...),
  mounted as the file system `/srv`.  (Chapter 13)

**namespace**
: A process's own mount table, inherited by its children, through
  which it reaches both files and services.  A namespace is a badged
  handle to the VFS.  (Chapter 14)

**notification**
: An asynchronous message: bits ORed into an endpoint's notification
  word, received as one message with label `IPC_LABEL_NOTIFY`.
  Interrupts, process deaths and readiness arrive this way.
  (Chapter 12)

**port**
: (1) A recipe in `ports/` for building third-party software into a
  package.  (Chapter 9)  (2) A virtual Ethernet interface made by the
  switch.  (Chapter 16)

**process domain**
: The set of processes a process can see and signal, and within which
  its root is confined; nested, like FreeBSD's jails.  (Chapter 11)

**reply token**
: The value a server uses to answer a call: the caller's thread id and
  call count, so that any server thread may reply and a stale token
  reaches nothing.  (Chapter 12)

**seat**
: The server that owns the input devices and gives their events to the
  session on the screen.  (Chapter 18)

**session**
: (1) A program that draws the whole screen while it has it, such as
  the console.  (Chapter 18)  (2) A login session: the processes of one
  login, in a namespace of their own.  (Chapter 14)

**SERVER_DEFER**
: The value a request handler returns to answer later, by token.
  (Chapter 12)

**startup block**
: What a parent gives a child at spawn, copied to the top of its
  stack: arguments, environment, descriptors, named handles, working
  directory and signal state.  (Chapter 13)

**switch**
: The server that puts a virtual Ethernet switch on each network
  controller, so that jails can have interfaces of their own.
  (Chapter 16)

**system namespace**
: Namespace 0, the VFS's `BADGE_SERVICE` handle: init's and the
  servers', and the parent of every login session's.  (Chapter 14)

**union**
: A mount point that shows several directories as one, in order.
  (Chapter 14)

**watched badge**
: A badge whose handles the kernel counts, notifying the endpoint's
  owner when none is left.  How servers learn that an object is no
  longer held.  (Chapter 12)

**weak handle**
: A copy of a handle that the kernel does not count for a watched
  badge.  (Chapter 12)
