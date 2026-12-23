/*
 * Manual pages (libman).
 *
 * A page is a text file, /share/man/man<section>/<name>.<section>, in
 * a small line-oriented format (man(5) describes it): plain text, and
 * lines starting with a dot that say what the page is about, in a form
 * a program can read as well as a person:
 *
 *   .brief list directory contents
 *   .usage ls [-la1] [file ...]
 *   .args file...
 *   .opt -l
 *   The long format: ...
 *
 * man(1) shows pages; the shell reads them to complete a command's
 * options and arguments.
 */
#ifndef _INIX_MAN_H_
#define _INIX_MAN_H_

#include <stdbool.h>
#include <stddef.h>

#define MAN_DIR     "/share/man"
#define MAN_ARGS    8           /* operands described */
#define MAN_OPTS    32          /* options described */

/* What a line of a page is. */
enum man_line {
	ML_TEXT,                    /* text: filled into paragraphs */
	ML_BLANK,                   /* an empty line: ends a paragraph */
	ML_LITERAL,                 /* starts with a space or tab: shown as it is */
	ML_BRIEF,                   /* .brief what it is, in a few words */
	ML_USAGE,                   /* .usage a synopsis line (one each) */
	ML_ARGS,                    /* .args kind... of the operands */
	ML_OPT,                     /* .opt -flag [kind]: what follows describes it */
	ML_SECTION,                 /* .sh HEADING */
	ML_SEE,                     /* .see page(section)... */
	ML_SO,                      /* .so man8/other.8: this page is that one */
	ML_UNKNOWN,                 /* a directive this version does not know */
};

/*
 * What a line is; *rest is set to what follows the directive (or the
 * whole line, for text), without the newline.  The line is changed.
 */
enum man_line man_line(char *line, char **rest);

/* What a page says about its command, for completion and indexes. */
struct man_opt {
	char flag[24];              /* "-u" */
	char arg[32];               /* its value's kind ("user"), or "" */
	char desc[80];              /* the first sentence of what it does */
};
struct man_page {
	char name[32];
	int section;
	char brief[80];
	char args[MAN_ARGS][64];    /* the operands' kinds, in order */
	int nargs;
	bool args_repeat;           /* the last one may be given again ("file...") */
	struct man_opt opts[MAN_OPTS];
	int nopts;
};

/*
 * Find a page: in that section, or (section 0) the first of 1, 8, 5,
 * then the rest.  Writes its file's path, after any .so.  -1 if none.
 */
int man_find(const char *name, int section, char *path, size_t len);

/* Read a page's summary (found as man_find does).  -1 if none. */
int man_load(const char *name, int section, struct man_page *pg);

/*
 * Call fn for each page there is, in no order (with the name of the
 * file, and its section); stops when fn returns false.
 */
void man_each(bool (*fn)(const char *name, int section, void *arg), void *arg);

#endif
