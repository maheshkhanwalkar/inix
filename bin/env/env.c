/* env: print the environment. */
#include <stdio.h>

int main(int argc, char **argv, char **envp)
{
	for (char **e = envp; *e; e++)
		puts(*e);
	return 0;
}
