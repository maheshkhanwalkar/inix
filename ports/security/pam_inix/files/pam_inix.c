/*
 * pam_inix: Inix's passwords, for PAM: authd checks them and changes
 * them, as for login and passwd (the one program that reads
 * /etc/shadow).  See pam_inix(8).
 *
 *   auth      the password given is the user's (auth_check: root may ask
 *             for anyone, a user for themselves; a wrong one is answered
 *             after a second, and bars guesses for it, as authd does)
 *   account   the user exists
 *   password  a new password (auth_passwd: the old one too, but from root)
 *   session   the command path, PATH, as login sets it (the sessions
 *             themselves are logind's: pam_logind)
 */
#include <errno.h>
#include <pwd.h>
#include <stddef.h>
#include <unistd.h>
#include <inix/auth.h>
#include <security/pam_modules.h>
#include <security/pam_appl.h>
#include <security/openpam.h>

PAM_EXTERN int
pam_sm_authenticate(pam_handle_t *pamh, int flags, int argc, const char *argv[])
{
	const char *user, *password;
	int r;

	(void)flags;
	(void)argc;
	(void)argv;
	if ((r = pam_get_user(pamh, &user, NULL)) != PAM_SUCCESS)
		return r;
	if ((r = pam_get_authtok(pamh, PAM_AUTHTOK, &password, NULL)) != PAM_SUCCESS)
		return r;
	if (auth_check(user, password) == 0)
		return PAM_SUCCESS;
	/* (No such user is a wrong password: the caller learns nothing more.) */
	return errno == EACCES ? PAM_AUTH_ERR : errno == EPERM ? PAM_PERM_DENIED :
		PAM_AUTHINFO_UNAVAIL;
}

PAM_EXTERN int
pam_sm_setcred(pam_handle_t *pamh, int flags, int argc, const char *argv[])
{
	(void)pamh;
	(void)flags;
	(void)argc;
	(void)argv;
	return PAM_SUCCESS;     /* (the credentials are authd's to give: auth_become) */
}

PAM_EXTERN int
pam_sm_acct_mgmt(pam_handle_t *pamh, int flags, int argc, const char *argv[])
{
	const char *user;
	int r;

	(void)flags;
	(void)argc;
	(void)argv;
	if ((r = pam_get_user(pamh, &user, NULL)) != PAM_SUCCESS)
		return r;
	return getpwnam(user) ? PAM_SUCCESS : PAM_USER_UNKNOWN;
}

PAM_EXTERN int
pam_sm_chauthtok(pam_handle_t *pamh, int flags, int argc, const char *argv[])
{
	const char *user, *old = NULL, *new;
	int r;

	(void)argc;
	(void)argv;
	if (flags & PAM_PRELIM_CHECK)
		return PAM_SUCCESS;
	if ((r = pam_get_user(pamh, &user, NULL)) != PAM_SUCCESS)
		return r;
	/* (Root changes anyone's without the old one.) */
	if (getuid() != 0 &&
	    (r = pam_get_authtok(pamh, PAM_OLDAUTHTOK, &old, NULL)) != PAM_SUCCESS)
		return r;
	if ((r = pam_get_authtok(pamh, PAM_AUTHTOK, &new, NULL)) != PAM_SUCCESS)
		return r;
	if (auth_passwd(user, old, new) == 0)
		return PAM_SUCCESS;
	return errno == EPERM ? PAM_PERM_DENIED : PAM_AUTHTOK_ERR;
}

/*
 * A session's programs have /bin (with the ports' /local/bin in its
 * union) and /sbin, as login gives a shell: a program that starts a
 * session with PAM's environment alone (greetd's) gives them no PATH
 * otherwise, and what they start then finds nothing.  (One set before,
 * by another module, is kept.)
 */
PAM_EXTERN int
pam_sm_open_session(pam_handle_t *pamh, int flags, int argc, const char *argv[])
{
	(void)flags;
	(void)argc;
	(void)argv;
	if (pam_getenv(pamh, "PATH"))
		return PAM_SUCCESS;
	return pam_putenv(pamh, "PATH=/bin:/sbin");
}

PAM_EXTERN int
pam_sm_close_session(pam_handle_t *pamh, int flags, int argc, const char *argv[])
{
	(void)pamh;
	(void)flags;
	(void)argc;
	(void)argv;
	return PAM_SUCCESS;
}

PAM_MODULE_ENTRY("pam_inix");
