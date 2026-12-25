/*
 * sh: what its parts share.
 *
 *   parse.c     the lexer and parser: text into a tree of commands
 *   expand.c    words into fields: parameters, command substitution,
 *               arithmetic, field splitting, wildcards, quote removal
 *   arith.c     $((...))
 *   vars.c      variables, positional parameters, functions, options,
 *               and the state a subshell is started with
 *   exec.c      running the tree: redirections, pipelines, subshells
 *   jobs.c      jobs and waiting for processes
 *   builtins.c  the builtins
 *   sh.c        reading input, traps, main
 *   edit.c      the interactive line editor
 *
 * Inix has no fork: a subshell (a "( list )", a command substitution, a
 * builtin or compound command that runs beside others in a pipeline or
 * in the background) is a new sh, started with our variables, functions
 * and options (vars.c, state_script) and the text to run.
 */
#ifndef _SH_H_
#define _SH_H_

#include <stdbool.h>
#include <stddef.h>

/* ----------------------------------------------------------- the tree */

enum node_type {
	N_SIMPLE,               /* words, assignments first */
	N_PIPELINE,             /* kids, each reading the one before */
	N_AND, N_OR,            /* a && b, a || b */
	N_LIST,                 /* kids in order; bg[i]: kid i ran with & */
	N_SUBSHELL,             /* ( a ) */
	N_GROUP,                /* { a; } */
	N_IF,                   /* if a then b else c (c may be another if) */
	N_WHILE, N_UNTIL,       /* while a do b */
	N_FOR,                  /* for name in words do a */
	N_CASE,                 /* case subject in items */
	N_FUNC,                 /* name() a */
};

enum redir_type {
	R_IN, R_OUT, R_APPEND, R_CLOBBER, R_INOUT,      /* < > >> >| <> */
	R_DUPIN, R_DUPOUT,                              /* <& >& */
	R_HEREDOC,                                      /* << <<- */
};

struct redir {
	enum redir_type type;
	int fd;
	char *word;             /* the file, the descriptor, or the delimiter */
	char *here;             /* a here-document's lines */
	bool here_expand;       /* its delimiter unquoted: $ ` \ work in it */
	bool strip_tabs;        /* <<- */
	struct redir *next;
};

struct case_item {
	char **pats;
	int npats;
	struct node *body;      /* (may be NULL) */
	struct case_item *next;
};

struct node {
	enum node_type type;
	char *text;             /* its source text */
	struct redir *redirs;
	char **words;           /* N_SIMPLE, N_FOR (raw, as typed) */
	int nwords, nassign;    /* N_SIMPLE: the first nassign are name=value */
	struct node **kids;     /* N_PIPELINE, N_LIST */
	bool *bg;
	int nkids;
	bool negate;            /* N_PIPELINE: ! */
	struct node *a, *b, *c;
	char *name;             /* N_FOR's variable, N_FUNC's name */
	bool has_in;            /* N_FOR: "in words" (else "$@") */
	char *subject;          /* N_CASE */
	struct case_item *items;
	bool kept;              /* N_FUNC: defined, so the function table's */
};

/* parse.c */
enum parse_result { P_OK, P_EMPTY, P_INCOMPLETE, P_ERROR };
enum parse_result parse_next(const char *src, size_t *pos, struct node **out, bool final);
void free_node(struct node *n);
size_t skip_subst(const char *s, size_t i);     /* past a $(...), $((...)) or ${...} at s[i] */
bool is_name(const char *s, size_t len);

/* ---------------------------------------------------------- expansion */

struct strv {
	char **v;
	int n, cap;
};
void strv_add(struct strv *sv, char *s);        /* (takes s) */
void strv_free(struct strv *sv);

/* expand.c */
bool expand_fields(char **words, int n, struct strv *out);      /* split, wildcards */
char *expand_str(const char *word, bool assignment);            /* one string */
char *expand_pattern(const char *word);         /* for fnmatch: quoted characters escaped */
char *expand_here(const char *body);            /* a here-document: $ ` \ only */
extern bool expand_failed;      /* ${x?}, set -u, an arithmetic error: the command fails */

/* arith.c */
bool arith_eval(const char *expr, long *result);

/* -------------------------------------------------------------- state */

/* vars.c */
const char *var_get(const char *name);
bool var_set(const char *name, const char *value);      /* false: read-only */
bool var_unset(const char *name);
void var_export(const char *name, bool on);
void var_readonly(const char *name);
void var_list(bool exported_only, bool readonly_only);
void vars_init(void);
char **var_env(char **assigns, int n);  /* the environment, with name=value overrides */
void var_local(const char *name);       /* in a function: restored when it returns */

struct posargs {
	int n;
	char **v;               /* $1.. */
};
extern struct posargs pos;
extern char *arg0;
extern int sh_pid;                      /* $$: the shell's (a subshell's parent's) */
void pos_set(int n, char **v);          /* (copies) */
struct posargs pos_push(int n, char **v);
void pos_pop(struct posargs saved);

struct node *func_get(const char *name);
void func_set(const char *name, struct node *def);      /* (the N_FUNC node; kept) */
bool func_unset(const char *name);
int func_call(struct node *def, int argc, char **argv);

extern bool opt_errexit, opt_nounset, opt_xtrace, opt_noglob, opt_noexec, opt_verbose;
bool set_option(char c, bool on);
const char *option_letters(void);       /* $- */
char *state_script(void);
char *sh_quote(const char *s);         /* 'it'\\''s' */

/* --------------------------------------------------------- execution */

/* exec.c */
extern int last_status;
extern int last_background;             /* $! */
extern bool interactive;                /* reading a terminal, with job control */
enum control { C_NONE, C_BREAK, C_CONTINUE, C_RETURN };
extern enum control ctl;
extern int ctl_count;                   /* levels to break or continue */
extern int loop_depth, func_depth;
extern volatile int interrupted;        /* ^C: back to the prompt */
int exec_node(struct node *n);
void run_command(struct node *n);      /* a complete command, with set -e */
int run_string(const char *src, const char *what);      /* eval, -c, traps */
char *command_subst(const char *text, size_t len);
int spawn_sub(const char *text, int in, int out, int *pgid);
const char *find_command(const char *name, char *buf, size_t size);
int redirect_permanently(struct redir *r);

/* jobs.c */
int job_new(const char *text, int *procs, int nprocs, int pgid, bool bg);
int job_wait_fg(int job);
void jobs_report(bool quiet);
bool jobs_stopped(void);
void jobs_hangup(void);
void jobs_signal_all(int sig);
int jobs_builtin(int argc, char **argv, bool *handled);
int job_status(int status);
int job_pgid(const char *spec);
int sig_number(const char *name);      /* builtins.c: "INT", "SIGINT", "2"; -1 */
const char *sig_name(int sig);

/* builtins.c */
typedef int builtin_fn(int argc, char **argv);
builtin_fn *builtin_get(const char *name, bool *special);
extern const char *const sh_builtins[];
int test_main(int argc, char **argv);   /* bin/test/test.c */
int printf_main(int argc, char **argv); /* bin/printf/printf.c */

/* sh.c */
void sh_exit(int status) __attribute__((noreturn));
void run_traps(void);
unsigned long long ignored_signals(void);
int trap_builtin(int argc, char **argv);
int run_file(const char *path, bool must_exist);
extern volatile int pending_signals;

#endif
