/*
 * pam_misc_drop_env, Linux-PAM's, which greetd calls (through pam-sys,
 * which links libpam_misc) on what pam_getenvlist returned: OpenPAM has
 * no libpam_misc.  It frees the list and its strings, cleared first, as
 * Linux-PAM's does (they may hold secrets).
 */
#include <stdlib.h>
#include <string.h>

char **
pam_misc_drop_env(char **env)
{
	char **p;

	if (env == NULL)
		return NULL;
	for (p = env; *p != NULL; p++) {
		explicit_bzero(*p, strlen(*p));
		free(*p);
	}
	free(env);
	return NULL;
}
