/*
 * The user and group databases: /etc/passwd, /etc/group, /etc/shadow.
 * Each is a text file of colon-separated fields, one entry per line.
 */
#include <grp.h>
#include <pwd.h>
#include <shadow.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PASSWD_FILE "/etc/passwd"
#define GROUP_FILE  "/etc/group"
#define SHADOW_FILE "/etc/shadow"
#define MAX_MEMBERS 64

/* Split a line into exactly n fields at ':'; false if it has fewer. */
static bool split(char *line, char **f, int n)
{
	line[strcspn(line, "\n")] = '\0';
	for (int i = 0; i < n; i++) {
		f[i] = line;
		char *colon = strchr(line, ':');
		if (!colon) {
			if (i != n - 1)
				return false;
			break;
		}
		if (i == n - 1)
			break;          /* extra fields belong to the last one */
		*colon = '\0';
		line = colon + 1;
	}
	return f[0][0] != '\0' && f[0][0] != '#';
}

/* ------------------------------------------------------------- passwd */

static FILE *pwf;
static char pwline[512];
static struct passwd pw;

static struct passwd *parse_pw(void)
{
	char *f[7];
	while (fgets(pwline, sizeof(pwline), pwf)) {
		if (!split(pwline, f, 7))
			continue;
		pw = (struct passwd){ f[0], f[1], strtoul(f[2], NULL, 10), strtoul(f[3], NULL, 10),
				      f[4], f[5], f[6] };
		return &pw;
	}
	return NULL;
}

void setpwent(void)
{
	if (pwf)
		rewind(pwf);
	else
		pwf = fopen(PASSWD_FILE, "r");
}

void endpwent(void)
{
	if (pwf)
		fclose(pwf);
	pwf = NULL;
}

struct passwd *getpwent(void)
{
	if (!pwf)
		setpwent();
	return pwf ? parse_pw() : NULL;
}

struct passwd *getpwnam(const char *name)
{
	struct passwd *p;
	setpwent();
	while ((p = getpwent()) && strcmp(p->pw_name, name) != 0)
		;
	endpwent();
	return p;
}

struct passwd *getpwuid(uid_t uid)
{
	struct passwd *p;
	setpwent();
	while ((p = getpwent()) && p->pw_uid != uid)
		;
	endpwent();
	return p;
}

/* -------------------------------------------------------------- group */

static FILE *grf;
static char grline[1024];
static char *members[MAX_MEMBERS + 1];
static struct group gr;

void setgrent(void)
{
	if (grf)
		rewind(grf);
	else
		grf = fopen(GROUP_FILE, "r");
}

void endgrent(void)
{
	if (grf)
		fclose(grf);
	grf = NULL;
}

struct group *getgrent(void)
{
	char *f[4], *save;
	if (!grf)
		setgrent();
	while (grf && fgets(grline, sizeof(grline), grf)) {
		if (!split(grline, f, 4))
			continue;
		int n = 0;
		for (char *m = strtok_r(f[3], ",", &save); m && n < MAX_MEMBERS;
		     m = strtok_r(NULL, ",", &save))
			members[n++] = m;
		members[n] = NULL;
		gr = (struct group){ f[0], f[1], strtoul(f[2], NULL, 10), members };
		return &gr;
	}
	return NULL;
}

struct group *getgrnam(const char *name)
{
	struct group *g;
	setgrent();
	while ((g = getgrent()) && strcmp(g->gr_name, name) != 0)
		;
	endgrent();
	return g;
}

struct group *getgrgid(gid_t gid)
{
	struct group *g;
	setgrent();
	while ((g = getgrent()) && g->gr_gid != gid)
		;
	endgrent();
	return g;
}

int getgrouplist(const char *user, gid_t group, gid_t *groups, int *ngroups)
{
	int n = 0, max = *ngroups, r = 0;
	struct group *g;

	if (n < max)
		groups[n] = group;
	n++;
	setgrent();
	while ((g = getgrent())) {
		if (g->gr_gid == group)
			continue;
		for (char **m = g->gr_mem; *m; m++) {
			if (strcmp(*m, user) == 0) {
				if (n < max)
					groups[n] = g->gr_gid;
				n++;
				break;
			}
		}
	}
	endgrent();
	if (n > max)
		r = -1;
	*ngroups = n;
	return r;
}

/* ------------------------------------------------------------- shadow */

struct spwd *getspnam(const char *name)
{
	static char line[512];
	static struct spwd sp;
	char *f[2];
	FILE *fp = fopen(SHADOW_FILE, "r");
	struct spwd *found = NULL;

	while (fp && fgets(line, sizeof(line), fp)) {
		/* name:hash[:ageing...]: split off the name, then cut the hash. */
		if (split(line, f, 2) && strcmp(f[0], name) == 0) {
			f[1][strcspn(f[1], ":")] = '\0';
			sp = (struct spwd){ f[0], f[1] };
			found = &sp;
			break;
		}
	}
	if (fp)
		fclose(fp);
	return found;
}
