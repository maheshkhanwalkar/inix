/* The interactive shell's line editor, history and completion (edit.c). */
#ifndef _SH_EDIT_H_
#define _SH_EDIT_H_

#include <stdbool.h>

/* Load the history from $HOME/.sh_history. */
void edit_init(void);

/*
 * Read a line from the terminal on standard input, after the prompt
 * (which may hold colour escapes).  Returns it without its newline, ""
 * after ^C, and NULL at the end of input (^D on an empty line).  The
 * line is valid until the next call.  Without a terminal that can
 * take raw mode this is fgets on stdin.
 */
char *edit_line(const char *prompt);

/* The last edit_line ended with ^C (and gave ""). */
extern bool edit_interrupted;

/* Remember a line run (not blank ones, nor those starting with a space). */
void edit_remember(const char *line);

/* The history builtin: list the history, or forget it with -c. */
int edit_history(int argc, char **argv);

/* The shell's builtins, completed like commands (NULL-terminated; sh.c). */
extern const char *const sh_builtins[];

#endif
