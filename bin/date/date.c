/* date: the current date and time, in the local time zone or in UTC (-u). */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

int main(int argc, char **argv)
{
	bool utc = argc > 1 && strcmp(argv[1], "-u") == 0;
	if (argc > 2 || (argc == 2 && !utc)) {
		fprintf(stderr, "usage: date [-u]\n");
		return 2;
	}
	time_t t = time(NULL);
	struct tm tm;
	if (utc)
		gmtime_r(&t, &tm);
	else
		localtime_r(&t, &tm);
	char buf[64];
	strftime(buf, sizeof(buf), "%a %b %e %H:%M:%S %Z %Y", &tm);
	puts(buf);
	return 0;
}
