# musl's <unistd.h>, for Inix (lib/libc/musl.mk): fork returns twice.
/^pid_t fork(void);$/i\
#ifdef __GNUC__\
__attribute__((__returns_twice__)) /* (Inix: lib/libc/syscall/vfork.c) */\
#endif
