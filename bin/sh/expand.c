/*
 * Expansion: a word as typed into the fields a command is given.
 *
 * In order: tilde expansion; parameters ($x, ${x}, ${x:-word}, ...),
 * command substitution ($(cmd), `cmd`) and arithmetic ($((expr)));
 * field splitting of what those gave outside quotes, at the characters
 * of $IFS; wildcards (* ? [...]) against file names; quote removal.
 *
 * A field is built a character at a time, each marked quoted or not:
 * quoted characters are never split at nor taken as wildcards.  Beside
 * the text goes the field as a pattern, its quoted * ? [ \ escaped by a
 * backslash, for fnmatch: the wildcards are matched with that.
 */
#include <ctype.h>
#include <dirent.h>
#include <fnmatch.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "sh.h"

bool expand_failed;

enum {
	X_SPLIT = 1,            /* field splitting */
	X_GLOB = 2,             /* wildcards */
	X_TILDE = 4,            /* ~ at the start */
	X_ASSIGN = 8,           /* ~ after = and : too */
	X_PATTERN = 16,         /* the result is the pattern */
};

struct exp {
	int flags;
	struct strv *out;
	char *s;                /* the field */
	size_t n, cap;
	char *pat;              /* as a pattern */
	size_t pn, pcap;
	bool glob;              /* it has an unquoted wildcard */
	bool exists;            /* it is a field even if empty ("", or text) */
	bool split_ws;          /* it was just ended at IFS white space */
};

void strv_add(struct strv *sv, char *s)
{
	if (sv->n + 2 > sv->cap) {
		sv->cap = sv->cap ? 2 * sv->cap : 16;
		sv->v = realloc(sv->v, sv->cap * sizeof(char *));
	}
	sv->v[sv->n++] = s;
	sv->v[sv->n] = NULL;
}

void strv_free(struct strv *sv)
{
	for (int i = 0; i < sv->n; i++)
		free(sv->v[i]);
	free(sv->v);
	*sv = (struct strv){ 0 };
}

static void grow(char **b, size_t *cap, size_t need)
{
	if (need > *cap) {
		*cap = need < 64 ? 64 : 2 * need;
		*b = realloc(*b, *cap);
	}
}

static void addc(struct exp *e, char c, bool quoted)
{
	grow(&e->s, &e->cap, e->n + 2);
	e->s[e->n++] = c;
	grow(&e->pat, &e->pcap, e->pn + 3);
	if (quoted && strchr("*?[\\", c))
		e->pat[e->pn++] = '\\';
	e->pat[e->pn++] = c;
	if (!quoted && strchr("*?[", c))
		e->glob = true;
	e->exists = true;
	e->split_ws = false;
}

static void adds(struct exp *e, const char *s, bool quoted)
{
	for (; *s; s++)
		addc(e, *s, quoted);
}

/* ---------------------------------------------------------- wildcards */

static bool has_wild(const char *p, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (p[i] == '\\' && i + 1 < len)
			i++;
		else if (strchr("*?[", p[i]))
			return true;
	}
	return false;
}

/*
 * Match the rest of a pattern under 'base' (what is matched so far, ""
 * or ending in '/'), one path component at a time.
 */
static void glob_walk(const char *base, const char *rest, struct strv *m)
{
	size_t clen = strcspn(rest, "/");
	const char *next = rest + clen;
	while (*next == '/')
		next++;
	char comp[NAME_MAX + 1], path[PATH_MAX];

	if (clen > NAME_MAX)
		return;
	memcpy(comp, rest, clen);
	comp[clen] = '\0';

	if (!has_wild(comp, clen)) {
		/* A plain component: take it as it is (without escapes). */
		char plain[NAME_MAX + 1];
		size_t k = 0;
		for (size_t i = 0; i < clen; i++) {
			if (comp[i] == '\\' && i + 1 < clen)
				i++;
			plain[k++] = comp[i];
		}
		plain[k] = '\0';
		snprintf(path, sizeof(path), "%s%s%s", base, plain, *next ? "/" : "");
		struct stat st;
		if (*next)
			glob_walk(path, next, m);
		else if (lstat(path, &st) == 0)
			strv_add(m, strdup(path));
		return;
	}

	DIR *d = opendir(*base ? base : ".");
	if (!d)
		return;
	struct dirent *ent;
	while ((ent = readdir(d))) {
		/* Dot files only match a pattern that starts with a dot. */
		if (ent->d_name[0] == '.' && comp[0] != '.')
			continue;
		if (fnmatch(comp, ent->d_name, 0) != 0)
			continue;
		if (*next) {
			if (ent->d_type == DT_DIR || ent->d_type == DT_LNK) {
				snprintf(path, sizeof(path), "%s%s/", base, ent->d_name);
				glob_walk(path, next, m);
			}
		} else {
			snprintf(path, sizeof(path), "%s%s", base, ent->d_name);
			strv_add(m, strdup(path));
		}
	}
	closedir(d);
}

static int cmp_str(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/* The field is complete: add it (or what its wildcards match). */
static void end_field(struct exp *e)
{
	if (!e->exists)
		return;
	grow(&e->s, &e->cap, e->n + 1);
	grow(&e->pat, &e->pcap, e->pn + 1);
	e->s[e->n] = '\0';
	e->pat[e->pn] = '\0';
	struct strv m = { 0 };
	if ((e->flags & X_GLOB) && e->glob && !opt_noglob) {
		const char *p = e->pat;
		glob_walk(*p == '/' ? "/" : "", p + strspn(p, "/"), &m);
		qsort(m.v, m.n, sizeof(char *), cmp_str);
	}
	if (m.n) {
		for (int i = 0; i < m.n; i++)
			strv_add(e->out, m.v[i]);
		free(m.v);
	} else {
		strv_add(e->out, strdup(e->flags & X_PATTERN ? e->pat : e->s));
	}
	e->n = e->pn = 0;
	e->glob = e->exists = false;
}

/* ----------------------------------------------------------- splitting */

static const char *ifs(void)
{
	const char *s = var_get("IFS");
	return s ? s : " \t\n";
}

/*
 * Add what an expansion gave.  Outside quotes (and where fields are
 * split), it is split at $IFS characters: white space ones run together,
 * each other one ends a field, even an empty one.
 */
static void add_value(struct exp *e, const char *v, bool quoted)
{
	if (quoted || !(e->flags & X_SPLIT)) {
		adds(e, v, quoted);
		return;
	}
	const char *sep = ifs();
	for (; *v; v++) {
		if (!strchr(sep, *v)) {
			addc(e, *v, false);
			continue;
		}
		if (*v == ' ' || *v == '\t' || *v == '\n') {
			if (e->exists) {
				end_field(e);
				e->split_ws = true;
			}
		} else {
			if (e->exists || !e->split_ws) {
				e->exists = true;
				end_field(e);
			}
			e->split_ws = false;
		}
	}
}

/* --------------------------------------------------------- parameters */

static void expand_word(struct exp *e, const char *w, size_t len);

static char *sub_expand(const char *w, size_t len, int flags)
{
	struct strv out = { 0 };
	struct exp e = { .flags = flags, .out = &out };
	expand_word(&e, w, len);
	e.exists = true;
	end_field(&e);
	free(e.s);
	free(e.pat);
	char *r = out.v[0];
	for (int i = 1; i < out.n; i++)
		free(out.v[i]);
	free(out.v);
	return r;
}

/* A parameter's value (specials made in buf), or NULL if it is unset. */
static const char *param(const char *name, char *buf, size_t size)
{
	if (isdigit((unsigned char)name[0])) {
		int n = atoi(name);
		return n == 0 ? arg0 : n <= pos.n ? pos.v[n - 1] : NULL;
	}
	if (name[1] == '\0') {
		switch (name[0]) {
		case '?':
			snprintf(buf, size, "%d", last_status);
			return buf;
		case '$':
			snprintf(buf, size, "%d", sh_pid);
			return buf;
		case '!':
			if (!last_background)
				return NULL;
			snprintf(buf, size, "%d", last_background);
			return buf;
		case '#':
			snprintf(buf, size, "%d", pos.n);
			return buf;
		case '-':
			return option_letters();
		}
	}
	return var_get(name);
}

static void param_error(const char *name, const char *msg)
{
	fprintf(stderr, "sh: %s: %s\n", name, msg);
	expand_failed = true;
}

/* "$*", or "$@" where fields are not split: the parameters joined. */
static char *join_params(char sep)
{
	size_t len = 1;
	for (int i = 0; i < pos.n; i++)
		len += strlen(pos.v[i]) + 1;
	char *s = malloc(len), *o = s;
	for (int i = 0; i < pos.n; i++) {
		if (i && sep)
			*o++ = sep;
		o = stpcpy(o, pos.v[i]);
	}
	*o = '\0';
	return s;
}

/* $@ or $*, quoted or not. */
static void add_params(struct exp *e, bool star, bool quoted)
{
	if (quoted && star) {
		const char *sep = ifs();
		char *s = join_params(var_get("IFS") ? sep[0] : ' ');
		adds(e, s, true);
		e->exists = true;
		free(s);
		return;
	}
	for (int i = 0; i < pos.n; i++) {
		if (i) {
			if (!(e->flags & X_SPLIT))
				addc(e, ' ', quoted);
			else if (quoted || e->exists)
				end_field(e);
		}
		if (quoted)
			e->exists = true;
		add_value(e, pos.v[i], quoted);
	}
}

/* Remove the shortest or longest prefix (#) or suffix (%) matching pat. */
static char *trim(const char *v, const char *pat, char op, bool longest)
{
	size_t len = strlen(v);
	char *tmp = strdup(v);
	if (op == '#') {
		for (size_t k = 0; k <= len; k++) {
			size_t n = longest ? len - k : k;
			char c = tmp[n];
			tmp[n] = '\0';
			bool m = fnmatch(pat, tmp, 0) == 0;
			tmp[n] = c;
			if (m) {
				free(tmp);
				return strdup(v + n);
			}
		}
	} else {
		for (size_t k = 0; k <= len; k++) {
			size_t n = longest ? k : len - k;
			if (fnmatch(pat, v + n, 0) == 0) {
				tmp[n] = '\0';
				return tmp;
			}
		}
	}
	free(tmp);
	return strdup(v);
}

/* ${...}: the text between the braces. */
static void braced(struct exp *e, const char *s, size_t len, bool quoted)
{
	char name[64], buf[32];
	size_t i = 0, nl = 0;
	bool length = false;

	if (len > 1 && s[0] == '#') {          /* ${#x}: its length (${#} is $#) */
		length = true;
		i = 1;
	}
	if (i < len && strchr("@*#?-$!", s[i])) {
		name[nl++] = s[i++];
	} else if (i < len && isdigit((unsigned char)s[i])) {
		while (i < len && isdigit((unsigned char)s[i]) && nl < sizeof(name) - 1)
			name[nl++] = s[i++];
	} else {
		while (i < len && (isalnum((unsigned char)s[i]) || s[i] == '_') && nl < sizeof(name) - 1)
			name[nl++] = s[i++];
	}
	name[nl] = '\0';
	if (nl == 0 || (length && i != len)) {
		param_error("${...}", "bad substitution");
		return;
	}
	bool params = name[0] == '@' || name[0] == '*';

	if (length) {
		const char *v = params ? NULL : param(name, buf, sizeof(buf));
		if (!v && !params && opt_nounset) {
			param_error(name, "parameter not set");
			return;
		}
		snprintf(buf, sizeof(buf), "%zu", params ? (size_t)pos.n : v ? strlen(v) : 0);
		add_value(e, buf, quoted);
		return;
	}
	if (i == len) {
		if (params) {
			add_params(e, name[0] == '*', quoted);
			return;
		}
		const char *v = param(name, buf, sizeof(buf));
		if (!v && opt_nounset)
			param_error(name, "parameter not set");
		else if (v)
			add_value(e, v, quoted);
		return;
	}

	/* An operator, and its word. */
	bool colon = s[i] == ':';
	if (colon)
		i++;
	char op = i < len ? s[i++] : '\0';
	bool twice = false;
	if ((op == '#' || op == '%') && !colon && i < len && s[i] == op) {
		twice = true;
		i++;
	}
	if (!strchr("-=?+#%", op) || op == '\0' || (colon && (op == '#' || op == '%'))) {
		param_error(name, "bad substitution");
		return;
	}
	const char *word = s + i;
	size_t wlen = len - i;
	char *joined = params ? join_params(' ') : NULL;
	const char *v = params ? (pos.n ? joined : NULL) : param(name, buf, sizeof(buf));
	bool use_word = colon ? !v || !*v : !v;

	switch (op) {
	case '-':
	case '+':
		if ((op == '-') == use_word) {
			if (quoted) {
				char *w = sub_expand(word, wlen, 0);
				adds(e, w, true);
				e->exists = true;
				free(w);
			} else {
				expand_word(e, word, wlen);
			}
		} else if (op == '-' && v) {
			add_value(e, v, quoted);
		}
		break;
	case '=':
		if (use_word) {
			char *w = sub_expand(word, wlen, X_TILDE);
			if (params || isdigit((unsigned char)name[0]) || !is_name(name, strlen(name)))
				param_error(name, "cannot assign this way");
			else
				var_set(name, w);
			add_value(e, w, quoted);
			free(w);
		} else {
			add_value(e, v, quoted);
		}
		break;
	case '?':
		if (use_word) {
			char *w = wlen ? sub_expand(word, wlen, X_TILDE) : NULL;
			param_error(name, w ? w : v ? "parameter null" : "parameter not set");
			free(w);
		} else {
			add_value(e, v, quoted);
		}
		break;
	default: {      /* # ## % %% */
		if (!v) {
			if (opt_nounset)
				param_error(name, "parameter not set");
			break;
		}
		char *pat = sub_expand(word, wlen, X_PATTERN | X_TILDE);
		char *r = trim(v, pat, op, twice);
		add_value(e, r, quoted);
		free(r);
		free(pat);
		break;
	}
	}
	free(joined);
}

/* Backquotes' text, without the backslashes that quote $ ` \ (and " in "..."). */
static char *unbackquote(const char *s, size_t len, bool dq)
{
	char *out = malloc(len + 1), *o = out;
	for (size_t i = 0; i < len; i++) {
		if (s[i] == '\\' && i + 1 < len && (strchr("$`\\", s[i + 1]) || (dq && s[i + 1] == '"')))
			i++;
		*o++ = s[i];
	}
	*o = '\0';
	return out;
}

static void add_subst(struct exp *e, const char *text, size_t len, bool quoted)
{
	char *out = command_subst(text, len);
	add_value(e, out, quoted);
	if (quoted)
		e->exists = true;
	free(out);
}

/* A $... at w[*i]; *i is left past it. */
static void dollar(struct exp *e, const char *w, size_t len, size_t *i, bool quoted)
{
	size_t at = *i;
	char c = at + 1 < len ? w[at + 1] : '\0';
	char buf[32];

	if (c == '(' || c == '{') {
		size_t end = skip_subst(w, at);
		if (end == 0 || end > len)
			end = len;
		*i = end;
		if (c == '{') {
			braced(e, w + at + 2, end - at - 3, quoted);
		} else if (w[at + 2] == '(' && end - at >= 5 && w[end - 2] == ')') {
			char *expr = sub_expand(w + at + 3, end - at - 5, 0);
			long r;
			if (arith_eval(expr, &r)) {
				snprintf(buf, sizeof(buf), "%ld", r);
				add_value(e, buf, quoted);
			} else {
				expand_failed = true;
			}
			free(expr);
		} else {
			add_subst(e, w + at + 2, end - at - 3, quoted);
		}
		return;
	}
	if (c == '@' || c == '*') {
		*i = at + 2;
		add_params(e, c == '*', quoted);
		return;
	}
	char name[64];
	size_t n = 0;
	size_t j = at + 1;
	if (c && strchr("?$!#-", c)) {
		name[n++] = c;
		j++;
	} else if (isdigit((unsigned char)c)) {
		name[n++] = c;
		j++;
	} else {
		while (j < len && (isalnum((unsigned char)w[j]) || w[j] == '_') && n < sizeof(name) - 1)
			name[n++] = w[j++];
	}
	name[n] = '\0';
	*i = j;
	if (n == 0) {
		addc(e, '$', quoted);
		return;
	}
	const char *v = param(name, buf, sizeof(buf));
	if (!v && opt_nounset && !(name[0] == '!' || name[0] == '#'))
		param_error(name, "parameter not set");
	else if (v)
		add_value(e, v, quoted);
}

static void backquote(struct exp *e, const char *w, size_t len, size_t *i, bool quoted)
{
	size_t j = *i + 1;
	while (j < len && w[j] != '`') {
		if (w[j] == '\\' && j + 1 < len)
			j++;
		j++;
	}
	char *text = unbackquote(w + *i + 1, j - *i - 1, quoted);
	add_subst(e, text, strlen(text), quoted);
	free(text);
	*i = j < len ? j + 1 : len;
}

/* ~ or ~user at w[*i], up to a / (or a : in an assignment). */
static void tilde(struct exp *e, const char *w, size_t len, size_t *i)
{
	size_t j = *i + 1;
	const char *stops = e->flags & X_ASSIGN ? "/:" : "/";
	while (j < len && !strchr(stops, w[j])) {
		if (strchr("'\"\\$`", w[j])) {
			addc(e, '~', false);       /* (quoted: not a tilde prefix) */
			(*i)++;
			return;
		}
		j++;
	}
	char user[64];
	size_t n = j - *i - 1;
	const char *home = NULL;
	if (n == 0) {
		home = var_get("HOME");
	} else if (n < sizeof(user)) {
		memcpy(user, w + *i + 1, n);
		user[n] = '\0';
		struct passwd *pw = getpwnam(user);
		home = pw ? pw->pw_dir : NULL;
	}
	if (!home) {
		addc(e, '~', false);
		(*i)++;
		return;
	}
	adds(e, home, true);
	*i = j;
}

static void dquote(struct exp *e, const char *w, size_t len, size_t *i)
{
	size_t j = *i + 1;
	/* "$@" with no parameters is no field at all. */
	bool only_params = (len - j >= 3 && strncmp(w + j, "$@\"", 3) == 0) ||
			   (len - j >= 5 && strncmp(w + j, "${@}\"", 5) == 0);
	if (!(only_params && pos.n == 0))
		e->exists = true;
	while (j < len && w[j] != '"') {
		char c = w[j];
		if (c == '\\' && j + 1 < len && strchr("$`\"\\\n", w[j + 1])) {
			if (w[j + 1] != '\n')
				addc(e, w[j + 1], true);
			j += 2;
		} else if (c == '$') {
			dollar(e, w, len, &j, true);
		} else if (c == '`') {
			backquote(e, w, len, &j, true);
		} else {
			addc(e, c, true);
			j++;
		}
	}
	*i = j < len ? j + 1 : len;
}

static void expand_word(struct exp *e, const char *w, size_t len)
{
	size_t i = 0;
	bool after_eq = false;

	if ((e->flags & X_TILDE) && len && w[0] == '~')
		tilde(e, w, len, &i);
	while (i < len) {
		char c = w[i];
		switch (c) {
		case '\'': {
			size_t j = i + 1;
			while (j < len && w[j] != '\'')
				addc(e, w[j++], true);
			e->exists = true;
			i = j < len ? j + 1 : len;
			break;
		}
		case '"':
			dquote(e, w, len, &i);
			break;
		case '\\':
			if (i + 1 < len && w[i + 1] == '\n') {
				i += 2;
			} else if (i + 1 < len) {
				addc(e, w[i + 1], true);
				i += 2;
			} else {
				addc(e, '\\', false);
				i++;
			}
			break;
		case '$':
			dollar(e, w, len, &i, false);
			break;
		case '`':
			backquote(e, w, len, &i, false);
			break;
		default:
			addc(e, c, false);
			i++;
			if ((e->flags & X_ASSIGN) && (c == ':' || (c == '=' && !after_eq)) &&
			    i < len && w[i] == '~')
				tilde(e, w, len, &i);
			if (c == '=')
				after_eq = true;
			break;
		}
	}
}

/* ------------------------------------------------------------ the API */

/* The words of a command as its fields; false if an expansion failed. */
bool expand_fields(char **words, int n, struct strv *out)
{
	struct exp e = { .flags = X_SPLIT | X_GLOB | X_TILDE, .out = out };
	for (int i = 0; i < n; i++) {
		expand_word(&e, words[i], strlen(words[i]));
		end_field(&e);
		e.split_ws = false;
	}
	free(e.s);
	free(e.pat);
	return !expand_failed;
}

/* A word as one string, not split, without wildcards (an assignment's value, ...). */
char *expand_str(const char *word, bool assignment)
{
	return sub_expand(word, strlen(word), X_TILDE | (assignment ? X_ASSIGN : 0));
}

/* A word as a pattern for fnmatch (case, ${x#pattern}). */
char *expand_pattern(const char *word)
{
	return sub_expand(word, strlen(word), X_TILDE | X_PATTERN);
}

/* A here-document's lines: $, ` and \ work, quotes are just characters. */
char *expand_here(const char *body)
{
	struct strv out = { 0 };
	struct exp e = { .out = &out };
	size_t len = strlen(body);

	for (size_t i = 0; i < len;) {
		char c = body[i];
		if (c == '\\' && i + 1 < len && strchr("$`\\\n", body[i + 1])) {
			if (body[i + 1] != '\n')
				addc(&e, body[i + 1], true);
			i += 2;
		} else if (c == '$') {
			dollar(&e, body, len, &i, true);
		} else if (c == '`') {
			backquote(&e, body, len, &i, true);
		} else {
			addc(&e, c, true);
			i++;
		}
	}
	e.exists = true;
	end_field(&e);
	free(e.s);
	free(e.pat);
	char *r = out.v[0];
	free(out.v);
	return r;
}
