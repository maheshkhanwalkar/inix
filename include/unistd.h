#ifndef _UNISTD_H_
#define _UNISTD_H_

#include <stddef.h>
#include <sys/types.h>

#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

#ifndef SEEK_SET
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#endif

ssize_t read(int fd, void *buf, size_t n);
ssize_t write(int fd, const void *buf, size_t n);
ssize_t pread(int fd, void *buf, size_t n, off_t off);
ssize_t pwrite(int fd, const void *buf, size_t n, off_t off);
int close(int fd);
off_t lseek(int fd, off_t off, int whence);
int dup(int fd);
int dup2(int fd, int newfd);
int pipe(int fds[2]);
int isatty(int fd);
int unlink(const char *path);
int link(const char *old, const char *new);
int symlink(const char *target, const char *path);
ssize_t readlink(const char *path, char *buf, size_t n);
int rmdir(const char *path);
int chdir(const char *path);
char *getcwd(char *buf, size_t size);
int ftruncate(int fd, off_t len);
int fsync(int fd);

pid_t getpid(void);
pid_t getpgrp(void);             /* our process group */
pid_t getpgid(pid_t pid);
int pause(void);                 /* wait for a signal; always -1 (EINTR) */

/* The terminal's foreground process group, which ^C and ^\ signal. */
int tcsetpgrp(int fd, pid_t pgid);
pid_t tcgetpgrp(int fd);

/* access() modes. */
#define F_OK 0
#define X_OK 1
#define W_OK 2
#define R_OK 4

int access(const char *path, int mode);
int chown(const char *path, uid_t uid, gid_t gid);  /* -1: unchanged */

/* Credentials.  There are no set-user-id programs: effective is real. */
uid_t getuid(void);
uid_t geteuid(void);
gid_t getgid(void);
gid_t getegid(void);
int getgroups(int size, gid_t list[]);
int setuid(uid_t uid);          /* root only, like the rest */
int setgid(gid_t gid);
int setgroups(size_t size, const gid_t *list);

/* Read a password without echo (static storage; NULL on EOF or ^C). */
char *getpass(const char *prompt);

/* Fill buf with up to 256 random bytes. */
int getentropy(void *buf, size_t len);
unsigned sleep(unsigned seconds);
int usleep(useconds_t usec);
__attribute__((noreturn)) void _exit(int status);

int getopt(int argc, char *const argv[], const char *optstring);
extern char *optarg;
extern int optind, opterr, optopt;

#endif
