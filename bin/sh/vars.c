/*
 * The shell's state: variables, positional parameters, functions and
 * options, and the script that gives a subshell the same.
 *
 * Variables live in a hash table; those exported are also kept in the
 * environment (setenv), which children get and edit.c reads.  A
 * function's local variables are saved on entry and put back when it
 * returns.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "sh.h"

extern char **environ;

struct var {
	char *name;
	char *value;            /* NULL: unset (but maybe exported or read-only) */
	bool exported, readonly;
	struct var *next;
};

#define NBUCKETS 128

static struct var *table[NBUCKETS];

struct posargs pos;
char *arg0 = "sh";
int sh_pid;

bool opt_errexit, opt_nounset, opt_xtrace, opt_noglob, opt_noexec, opt_verbose;

static unsigned hash(const char *s)
{
	unsigned h = 5381;
	while (*s)
		h = h * 33 + (unsigned char)*s++;
	return h % NBUCKETS;
}

static struct var *find(const char *name, bool create)
{
	struct var **head = &table[hash(name)];
	for (struct var *v = *head; v; v = v->next)
		if (strcmp(v->name, name) == 0)
			return v;
	if (!create)
		return NULL;
	struct var *v = calloc(1, sizeof(*v));
	v->name = strdup(name);
	v->next = *head;
	*head = v;
	return v;
}

const char *var_get(const char *name)
{
	struct var *v = find(name, false);
	return v ? v->value : NULL;
}

bool var_set(const char *name, const char *value)
{
	struct var *v = find(name, true);
	if (v->readonly) {
		fprintf(stderr, "sh: %s: read-only variable\n", name);
		return false;
	}
	char *old = v->value;
	v->value = strdup(value);
	free(old);
	if (v->exported)
		setenv(name, value, 1);
	return true;
}

bool var_unset(const char *name)
{
	struct var **pp = &table[hash(name)];
	for (; *pp; pp = &(*pp)->next) {
		struct var *v = *pp;
		if (strcmp(v->name, name) != 0)
			continue;
		if (v->readonly) {
			fprintf(stderr, "sh: %s: read-only variable\n", name);
			return false;
		}
		if (v->exported)
			unsetenv(name);
		*pp = v->next;
		free(v->name);
		free(v->value);
		free(v);
		return true;
	}
	return true;
}

void var_export(const char *name, bool on)
{
	struct var *v = find(name, true);
	v->exported = on;
	if (on && v->value)
		setenv(name, v->value, 1);
	else if (!on)
		unsetenv(name);
}

void var_readonly(const char *name)
{
	find(name, true)->readonly = true;
}

/* Quote a string for the shell to read back: 'it'\''s'. */
char *sh_quote(const char *s)
{
	size_t n = 3;
	for (const char *p = s; *p; p++)
		n += *p == '\'' ? 4 : 1;
	char *out = malloc(n), *o = out;
	*o++ = '\'';
	for (; *s; s++) {
		if (*s == '\'')
			o = stpcpy(o, "'\\''");
		else
			*o++ = *s;
	}
	*o++ = '\'';
	*o = '\0';
	return out;
}

static int cmp_var(const void *a, const void *b)
{
	return strcmp((*(struct var *const *)a)->name, (*(struct var *const *)b)->name);
}

/* The variables, sorted (set, export -p, readonly -p). */
void var_list(bool exported_only, bool readonly_only)
{
	struct var **all = NULL;
	size_t n = 0;
	for (int b = 0; b < NBUCKETS; b++) {
		for (struct var *v = table[b]; v; v = v->next) {
			if ((exported_only && !v->exported) || (readonly_only && !v->readonly) ||
			    (!exported_only && !readonly_only && !v->value))
				continue;
			all = realloc(all, (n + 1) * sizeof(*all));
			all[n++] = v;
		}
	}
	qsort(all, n, sizeof(*all), cmp_var);
	for (size_t i = 0; i < n; i++) {
		const char *prefix = exported_only ? "export " : readonly_only ? "readonly " : "";
		if (all[i]->value) {
			char *q = sh_quote(all[i]->value);
			printf("%s%s=%s\n", prefix, all[i]->name, q);
			free(q);
		} else {
			printf("%s%s\n", prefix, all[i]->name);
		}
	}
	free(all);
}

void vars_init(void)
{
	for (char **e = environ; e && *e; e++) {
		char *eq = strchr(*e, '=');
		if (!eq || !is_name(*e, eq - *e))
			continue;
		char *name = strndup(*e, eq - *e);
		struct var *v = find(name, true);
		free(v->value);
		v->value = strdup(eq + 1);
		v->exported = true;
		free(name);
	}
	char buf[16];
	snprintf(buf, sizeof(buf), "%d", (int)getppid());
	var_set("PPID", buf);
	var_set("OPTIND", "1");
	sh_pid = getpid();
}

/*
 * The environment for a command, with its own assignments ("name=value")
 * in front: our environ if there are none, else a new array (the
 * caller frees the array, not the strings).
 */
char **var_env(char **assigns, int n)
{
	if (n == 0)
		return environ;
	size_t ne = 0;
	while (environ && environ[ne])
		ne++;
	char **env = malloc((ne + n + 1) * sizeof(char *));
	size_t k = 0;
	for (int i = 0; i < n; i++)
		env[k++] = assigns[i];
	for (size_t i = 0; i < ne; i++) {
		size_t len = strcspn(environ[i], "=");
		bool shadowed = false;
		for (int j = 0; j < n && !shadowed; j++)
			shadowed = strncmp(assigns[j], environ[i], len + 1) == 0;
		if (!shadowed)
			env[k++] = environ[i];
	}
	env[k] = NULL;
	return env;
}

/* ------------------------------------------------------------- locals */

struct saved_var {
	char *name, *value;
	bool existed, exported;
	struct saved_var *next;
};

#define MAX_FRAMES 256

static struct saved_var *frames[MAX_FRAMES];
static int nframes;

void var_local(const char *name)
{
	if (nframes == 0)
		return;         /* (outside a function: just a variable) */
	for (struct saved_var *s = frames[nframes - 1]; s; s = s->next)
		if (strcmp(s->name, name) == 0)
			return;
	struct var *v = find(name, false);
	struct saved_var *s = calloc(1, sizeof(*s));
	s->name = strdup(name);
	s->existed = v != NULL;
	s->value = v && v->value ? strdup(v->value) : NULL;
	s->exported = v && v->exported;
	s->next = frames[nframes - 1];
	frames[nframes - 1] = s;
}

static void restore_frame(void)
{
	struct saved_var *s = frames[--nframes];
	frames[nframes] = NULL;
	while (s) {
		struct saved_var *next = s->next;
		struct var *v = find(s->name, true);
		bool ro = v->readonly;
		v->readonly = false;
		if (s->value)
			var_set(s->name, s->value);
		else
			var_unset(s->name);
		if (s->existed) {
			v = find(s->name, true);
			v->readonly = ro;
			var_export(s->name, s->exported);
		}
		free(s->name);
		free(s->value);
		free(s);
		s = next;
	}
}

/* -------------------------------------------------- positional params */

static char **copy_args(int n, char **v)
{
	char **c = malloc((n + 1) * sizeof(char *));
	for (int i = 0; i < n; i++)
		c[i] = strdup(v[i]);
	c[n] = NULL;
	return c;
}

static void free_args(struct posargs a)
{
	for (int i = 0; i < a.n; i++)
		free(a.v[i]);
	free(a.v);
}

void pos_set(int n, char **v)
{
	char **c = copy_args(n, v);
	free_args(pos);
	pos.n = n;
	pos.v = c;
}

struct posargs pos_push(int n, char **v)
{
	struct posargs saved = pos;
	pos.n = n;
	pos.v = copy_args(n, v);
	return saved;
}

void pos_pop(struct posargs saved)
{
	free_args(pos);
	pos = saved;
}

/* ---------------------------------------------------------- functions */

struct func {
	char *name;
	struct node *def;       /* the N_FUNC node */
	struct func *next;
};

static struct func *funcs;

struct node *func_get(const char *name)
{
	for (struct func *f = funcs; f; f = f->next)
		if (strcmp(f->name, name) == 0)
			return f->def;
	return NULL;
}

/*
 * Define a function.  An old definition is not freed: it may be the
 * one running (a function that redefines itself).
 */
void func_set(const char *name, struct node *def)
{
	def->kept = true;
	for (struct func *f = funcs; f; f = f->next) {
		if (strcmp(f->name, name) == 0) {
			f->def = def;
			return;
		}
	}
	struct func *f = calloc(1, sizeof(*f));
	f->name = strdup(name);
	f->def = def;
	f->next = funcs;
	funcs = f;
}

bool func_unset(const char *name)
{
	for (struct func **pp = &funcs; *pp; pp = &(*pp)->next) {
		if (strcmp((*pp)->name, name) == 0) {
			struct func *f = *pp;
			*pp = f->next;
			free(f->name);
			free(f);
			return true;
		}
	}
	return false;
}

int func_call(struct node *def, int argc, char **argv)
{
	if (nframes == MAX_FRAMES) {
		fprintf(stderr, "sh: %s: functions nested too deep\n", argv[0]);
		return 2;
	}
	struct posargs saved = pos_push(argc - 1, argv + 1);
	frames[nframes++] = NULL;
	func_depth++;
	int status = exec_node(def->a);
	if (ctl == C_RETURN) {
		ctl = C_NONE;
		status = last_status;
	}
	func_depth--;
	restore_frame();
	pos_pop(saved);
	return status;
}

/* ------------------------------------------------------------ options */

static struct {
	char letter;
	bool *flag;
} options[] = {
	{ 'e', &opt_errexit }, { 'u', &opt_nounset }, { 'x', &opt_xtrace },
	{ 'f', &opt_noglob }, { 'n', &opt_noexec }, { 'v', &opt_verbose },
};

bool set_option(char c, bool on)
{
	for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
		if (options[i].letter == c) {
			*options[i].flag = on;
			return true;
		}
	}
	return false;
}

const char *option_letters(void)
{
	static char buf[16];
	char *o = buf;
	for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++)
		if (*options[i].flag)
			*o++ = options[i].letter;
	if (interactive)
		*o++ = 'i';
	*o = '\0';
	return buf;
}

/*
 * A script that gives a subshell our state: the variables not in the
 * environment (it has those), which are read-only, the functions and
 * the options.
 */
char *state_script(void)
{
	size_t cap = 1024, n = 0;
	char *s = malloc(cap);
	s[0] = '\0';
#define APPEND(str) do {                                        \
		size_t l_ = strlen(str);                        \
		if (n + l_ + 1 > cap) {                         \
			cap = 2 * (n + l_ + 1);                 \
			s = realloc(s, cap);                    \
		}                                               \
		memcpy(s + n, str, l_ + 1);                     \
		n += l_;                                        \
	} while (0)
	for (int b = 0; b < NBUCKETS; b++) {
		for (struct var *v = table[b]; v; v = v->next) {
			if (v->value && !v->exported) {
				char *q = sh_quote(v->value);
				APPEND(v->name);
				APPEND("=");
				APPEND(q);
				APPEND("\n");
				free(q);
			}
			if (v->readonly) {
				APPEND("readonly ");
				APPEND(v->name);
				APPEND("\n");
			}
		}
	}
	for (struct func *f = funcs; f; f = f->next) {
		APPEND(f->def->text);
		APPEND("\n");
	}
	const char *opts = option_letters();
	for (const char *o = opts; *o; o++) {
		if (*o == 'i')
			continue;
		char line[16];
		snprintf(line, sizeof(line), "set -%c\n", *o);
		APPEND(line);
	}
#undef APPEND
	return s;
}
