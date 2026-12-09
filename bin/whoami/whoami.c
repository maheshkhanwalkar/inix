/* whoami: print the name of the user this process runs as. */
#include <err.h>
#include <pwd.h>
#include <stdio.h>
#include <unistd.h>

int main(void)
{
	struct passwd *pw = getpwuid(getuid());
	if (!pw)
		errx(1, "no name for user %u", getuid());
	puts(pw->pw_name);
	return 0;
}
