/*
 * The account databases (/etc/passwd, /etc/group, /etc/shadow), for
 * userdel, usermod, groupadd and groupdel: lines of fields split by ':'.
 */
#ifndef ACCOUNTS_DB_H
#define ACCOUNTS_DB_H

#include <stdbool.h>
#include <stddef.h>

#define DB_MAX_FIELDS 16
#define DB_LINE       1024

struct db_line {
	char buf[DB_LINE];              /* the line, its ':' made NULs */
	char *field[DB_MAX_FIELDS];
	int nfields;
};

/*
 * Called for each line: change l (db_set) and return true to keep it,
 * or false to drop it.  Lines that are not records (comments, blank)
 * are kept without a call.
 */
typedef bool (*db_edit)(struct db_line *l, void *arg);

/*
 * Rewrite file through edit, then add the line extra (if not NULL): a
 * new file, with the old one's mode and owner, synced and renamed over
 * it.  0, or -1 with errno.
 */
int db_rewrite(const char *file, db_edit edit, void *arg, const char *extra);

/* Set field i of l to value (kept in l). */
void db_set(struct db_line *l, int i, const char *value);

/* A name for users and groups: a-z, 0-9, _ and -, from a letter or _. */
bool db_valid_name(const char *s);

/* Is name in the comma-separated list? */
bool db_in_list(const char *list, const char *name);

/* list without name, into out. */
void db_list_remove(const char *list, const char *name, char *out, size_t size);

#endif
