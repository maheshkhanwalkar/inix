/*
 * limtest: CPU time and resource limits, for make test (as root, the
 * machine's).  One line per check, "ok" or "FAIL", then "limtest: N
 * failed".  Checks that need a process of their own run children:
 *
 *   limtest spin MS        use MS ms of CPU time, then exit
 */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <inix/spawn.h>
#include <inix/sys.h>

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	failures += !ok;
}

static long cpu_ms(clockid_t clock)
{
	struct timespec ts;
	clock_gettime(clock, &ts);
	return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Use ms of CPU time (not sleeping: spinning). */
static void spin(long ms)
{
	long until = cpu_ms(CLOCK_PROCESS_CPUTIME_ID) + ms;
	while (cpu_ms(CLOCK_PROCESS_CPUTIME_ID) < until)
		;
}

/* Run limtest with args; its exit status (-1: killed, *sig the signal). */
static int run(char *const argv[], int *sig)
{
	int proc = spawnv("/tests/limtest", argv, NULL);
	if (proc < 0)
		return -1;
	long status = sys_wait(proc, 0);
	sys_handle_close(proc);
	if (sig)
		*sig = status & 0x7f;
	return status < 0 || (status & 0x7f) ? -1 : (int)(status >> 8 & 0xff);
}

/* ------------------------------------------------------------- CPU time */

static void cpu_time(void)
{
	long wall = cpu_ms(CLOCK_MONOTONIC), before = cpu_ms(CLOCK_PROCESS_CPUTIME_ID);
	spin(200);
	long used = cpu_ms(CLOCK_PROCESS_CPUTIME_ID) - before;
	check("spinning counts as CPU time", used >= 200 && used < 400);
	check("and takes about as long on the clock", cpu_ms(CLOCK_MONOTONIC) - wall >= 200);

	before = cpu_ms(CLOCK_PROCESS_CPUTIME_ID);
	sys_sleep(200000000ull);
	check("sleeping does not", cpu_ms(CLOCK_PROCESS_CPUTIME_ID) - before < 20);
	check("a thread's own clock runs too", cpu_ms(CLOCK_THREAD_CPUTIME_ID) >= 200);

	struct rusage ru;
	check("getrusage tells it", getrusage(RUSAGE_SELF, &ru) == 0 && ru.ru_utime.tv_sec * 1000 +
	      ru.ru_utime.tv_usec / 1000 >= 200);

	run((char *[]){ "limtest", "spin", "300", NULL }, NULL);
	check("a child's time is ours once it is gone", getrusage(RUSAGE_CHILDREN, &ru) == 0 &&
	      ru.ru_utime.tv_sec * 1000 + ru.ru_utime.tv_usec / 1000 >= 300);
	struct tms t;
	times(&t);
	check("times tells both", t.tms_utime >= 20 && t.tms_cutime >= 30);
}

int main(int argc, char **argv)
{
	if (argc > 2 && strcmp(argv[1], "spin") == 0) {
		spin(atol(argv[2]));
		return 0;
	}
	setvbuf(stdout, NULL, _IONBF, 0);
	cpu_time();
	printf("limtest: %d failed\n", failures);
	return 0;
}
