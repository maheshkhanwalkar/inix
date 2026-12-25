/* The account databases: see db.h. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "db.h"

/* Values set by db_set, for the line being edited (freed after it). */
static char *owned[DB_MAX_FIELDS];

static void free_owned(void)
{
	for (int i = 0; i < DB_MAX_FIELDS; i++) {
		free(owned[i]);
		owned[i] = NULL;
	}
}

void db_set(struct db_line *l, int i, const char *value)
{
	if (i >= DB_MAX_FIELDS)
		return;
	char *copy = strdup(value ? value : "");
	free(owned[i]);
	owned[i] = copy;
	while (l->nfields <= i)
		l->field[l->nfields++] = "";
	l->field[i] = copy;
}

static void split(struct db_line *l, const char *line)
{
	snprintf(l->buf, sizeof(l->buf), "%s", line);
	l->buf[strcspn(l->buf, "\n")] = '\0';
	l->nfields = 0;
	char *p = l->buf;
	for (;;) {
		l->field[l->nfields++] = p;
		char *colon = strchr(p, ':');
		if (!colon || l->nfields == DB_MAX_FIELDS)
			break;
		*colon = '\0';
		p = colon + 1;
	}
}

int db_rewrite(const char *file, db_edit edit, void *arg, const char *extra)
{
	char tmp[256];
	snprintf(tmp, sizeof(tmp), "%s.new", file);
	struct stat st;
	FILE *in = fopen(file, "r");
	if (!in || fstat(fileno(in), &st) < 0) {
		if (in)
			fclose(in);
		return -1;
	}
	int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, st.st_mode & 07777);
	if (fd < 0) {
		int e = errno;
		fclose(in);
		errno = e == EEXIST ? EBUSY : e;        /* (another change under way) */
		return -1;
	}
	fchown(fd, st.st_uid, st.st_gid);
	FILE *out = fdopen(fd, "w");
	char line[DB_LINE];
	struct db_line l;
	while (fgets(line, sizeof(line), in)) {
		if (line[0] == '#' || line[0] == '\n' || !strchr(line, ':')) {
			fputs(line, out);
			continue;
		}
		split(&l, line);
		bool keep = edit(&l, arg);
		if (keep) {
			for (int i = 0; i < l.nfields; i++)
				fprintf(out, "%s%s", i ? ":" : "", l.field[i]);
			fputc('\n', out);
		}
		free_owned();
	}
	if (extra)
		fputs(extra, out);
	bool bad = ferror(in) || ferror(out);
	fclose(in);
	bad |= fflush(out) == EOF || fsync(fileno(out)) < 0;
	int e = errno;
	bad |= fclose(out) == EOF;
	if (bad || rename(tmp, file) < 0) {
		e = errno ? errno : e;
		unlink(tmp);
		errno = e;
		return -1;
	}
	return 0;
}

bool db_valid_name(const char *s)
{
	size_t n = strlen(s);
	if (n == 0 || n > 31 || !((*s >= 'a' && *s <= 'z') || *s == '_'))
		return false;
	for (; *s; s++)
		if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '_' || *s == '-'))
			return false;
	return true;
}

bool db_in_list(const char *list, const char *name)
{
	size_t n = strlen(name);
	for (const char *p = list; *p;) {
		size_t len = strcspn(p, ",");
		if (len == n && !strncmp(p, name, n))
			return true;
		p += len;
		if (*p == ',')
			p++;
	}
	return false;
}

void db_list_remove(const char *list, const char *name, char *out, size_t size)
{
	size_t n = strlen(name), at = 0;
	out[0] = '\0';
	for (const char *p = list; *p;) {
		size_t len = strcspn(p, ",");
		if (len && !(len == n && !strncmp(p, name, n)))
			at += snprintf(out + at, at < size ? size - at : 0, "%s%.*s", at ? "," : "",
				       (int)len, p);
		p += len;
		if (*p == ',')
			p++;
	}
}
