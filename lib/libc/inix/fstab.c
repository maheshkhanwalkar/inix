/*
 * /etc/fstab, read as BSD's getfsent(3) reads it (<fstab.h>, fstab(5)):
 * a line for each file system, "spec file vfstype mntops freq passno",
 * by spaces or tabs; the last two may be left out (0).  Text after #
 * is a comment.  Lines with fewer than four fields are skipped.
 */
#include <fstab.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static FILE *f;
static char line[1024];
static struct fstab fs;

int setfsent(void)
{
	if (f) {
		rewind(f);
		return 1;
	}
	f = fopen(_PATH_FSTAB, "re");
	return f != NULL;
}

void endfsent(void)
{
	if (f)
		fclose(f);
	f = NULL;
}

/* Is opt among the options (by commas)? */
static int has_opt(const char *opts, const char *opt)
{
	size_t n = strlen(opt);
	for (const char *p = opts; p; p = strchr(p, ',')) {
		if (*p == ',')
			p++;
		if (strncmp(p, opt, n) == 0 && (p[n] == ',' || p[n] == '\0'))
			return 1;
	}
	return 0;
}

struct fstab *getfsent(void)
{
	char *field[6];

	if (!f && !setfsent())
		return NULL;
	while (fgets(line, sizeof(line), f)) {
		char *hash = strchr(line, '#'), *save = NULL;
		int n = 0;
		if (hash)
			*hash = '\0';
		for (char *t = strtok_r(line, " \t\n", &save); t && n < 6;
		     t = strtok_r(NULL, " \t\n", &save))
			field[n++] = t;
		if (n < 4)
			continue;
		fs.fs_spec = field[0];
		fs.fs_file = field[1];
		fs.fs_vfstype = field[2];
		fs.fs_mntops = field[3];
		fs.fs_freq = n > 4 ? atoi(field[4]) : 0;
		fs.fs_passno = n > 5 ? atoi(field[5]) : 0;
		fs.fs_type = has_opt(fs.fs_mntops, "noauto") ? FSTAB_XX :
			     has_opt(fs.fs_mntops, "ro") ? FSTAB_RO : FSTAB_RW;
		return &fs;
	}
	return NULL;
}

struct fstab *getfsspec(const char *spec)
{
	struct fstab *e;
	if (!setfsent())
		return NULL;
	while ((e = getfsent()) && strcmp(e->fs_spec, spec) != 0)
		;
	return e;
}

struct fstab *getfsfile(const char *file)
{
	struct fstab *e;
	if (!setfsent())
		return NULL;
	while ((e = getfsent()) && strcmp(e->fs_file, file) != 0)
		;
	return e;
}
