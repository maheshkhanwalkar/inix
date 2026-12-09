/* mkdir: make directories. */
#include <err.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

int main(int argc, char **argv)
{
	int status = 0;
	for (int i = 1; i < argc; i++) {
		if (mkdir(argv[i], 0755) < 0) {
			warn("%s", argv[i]);
			status = 1;
		}
	}
	return status;
}
