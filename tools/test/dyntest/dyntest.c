/*
 * Dynamic linking: a program the dynamic linker (libc.so) starts, with
 * a library it needs (libdyntest.so) and one it opens (libdynplug.so),
 * and the base system's shared libraries (libudev.so.1, libseat.so.1).
 *
 *   dyntest           all the checks, then itself again by fork and exec
 *   dyntest child X   what the exec'd copy does: its arguments and environment
 *
 * Prints "dyntest: ok" when all pass, and the first failure otherwise.
 */
#include <dlfcn.h>
#include <libudev.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

extern int dyn_counter;
extern __thread int dyn_tls;
int dyn_constructed(void);
int dyn_add(int a, int b);
int *dyn_tls_addr(void);
int dyn_tls_big_ok(void);
char *dyn_greeting(const char *name);

static __thread int own_tls = 3;
static int failed;

#define CHECK(cond) do { \
	if (!(cond)) { \
		printf("dyntest: failed: %s (line %d)\n", #cond, __LINE__); \
		failed = 1; \
	} \
} while (0)

static void *thread_main(void *arg)
{
	/* A new thread's copies: as the images have them, not as main left them. */
	int ok = dyn_tls == 7 && own_tls == 3 && dyn_tls_addr() == &dyn_tls && dyn_tls_big_ok();
	dyn_tls = 70;
	long (*plug)(long) = arg;
	ok = ok && plug(1) == 102;              /* (its own plug_tls: 100) */
	return (void *)(long)ok;
}

static int child(int argc, char **argv)
{
	const char *v = getenv("DYNTEST");
	printf("dyntest child: argv0=%s arg=%s env=%s\n", argv[0], argc > 2 ? argv[2] : "-",
	       v ? v : "-");
	return 0;
}

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "child") == 0)
		return child(argc, argv);

	char cwd[256];
	printf("dyntest: argv0=%s cwd=%s\n", argv[0], getcwd(cwd, sizeof(cwd)) ? cwd : "?");

	/* The library's functions and data, and its constructor. */
	CHECK(dyn_constructed());
	CHECK(dyn_add(2, 3) == 5);
	CHECK(dyn_counter == 41);
	dyn_counter = 50;
	CHECK(dyn_add(0, 0) == 0 && dyn_counter == 51);
	char *g = dyn_greeting("world");
	CHECK(g && strcmp(g, "hello, world") == 0);
	free(g);

	/* Thread-local data, the library's and ours. */
	CHECK(dyn_tls == 7 && own_tls == 3);
	CHECK(dyn_tls_addr() == &dyn_tls);
	CHECK(dyn_tls_big_ok());
	dyn_tls = 8;
	own_tls = 4;

	/* A library opened, and its thread-local data. */
	void *h = dlopen("/tests/libdynplug.so", RTLD_NOW);
	CHECK(h != NULL);
	if (!h) {
		printf("dyntest: dlopen: %s\n", dlerror());
		return 1;
	}
	long (*plug)(long) = (long (*)(long))dlsym(h, "plug_value");
	CHECK(plug != NULL);
	CHECK(dlsym(h, "no_such_symbol") == NULL);
	CHECK(plug(5) == 110 && plug(5) == 111);

	pthread_t t;
	void *ok = NULL;
	CHECK(pthread_create(&t, NULL, thread_main, plug) == 0);
	CHECK(pthread_join(t, &ok) == 0 && ok);
	CHECK(dyn_tls == 8 && own_tls == 4);    /* (ours, untouched) */
	CHECK(plug(0) == 102);

	/*
	 * The base system's libudev, which we need, from /lib: one copy,
	 * ours and dlopen's alike.  libseat's, opened.
	 */
	struct udev *u = udev_new();
	CHECK(u != NULL && udev_unref(u) == NULL);
	void *uh = dlopen("libudev.so.1", RTLD_NOW);
	CHECK(uh != NULL && dlsym(uh, "udev_new") == (void *)udev_new);
	void *sh = dlopen("libseat.so.1", RTLD_NOW);
	CHECK(sh != NULL && dlsym(sh, "libseat_open_seat") != NULL);

	/* Ourselves again, by fork and exec. */
	fflush(stdout);
	pid_t pid = fork();
	if (pid == 0) {
		char *args[] = { argv[0], "child", "exec'd", NULL };
		char *env[] = { "DYNTEST=passed", NULL };
		execve(argv[0], args, env);
		_exit(127);
	}
	int status = 0;
	CHECK(pid > 0 && waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

	if (!failed)
		printf("dyntest: ok\n");
	return failed;
}
