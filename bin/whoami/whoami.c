/* whoami: print the name of the user this process runs as. */
#include <pwd.h>
#include <stdio.h>
#include <unistd.h>

int main(void)
{
	struct passwd *pw = getpwuid(getuid());
	if (!pw) {
		fprintf(stderr, "whoami: no name for user %u\n", getuid());
		return 1;
	}
	puts(pw->pw_name);
	return 0;
}
