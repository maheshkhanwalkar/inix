/*
 * nproc: the number of CPUs, for how many jobs to run at once
 * (make -j$(nproc)).
 */
#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	(void)argv;
	if (argc > 1) {
		fprintf(stderr, "usage: nproc\n");
		return 2;
	}
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	printf("%ld\n", n > 0 ? n : 1);
	return 0;
}
