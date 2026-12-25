/*
 * The lexer and parser: shell text into a tree of commands (sh.h).
 *
 * The grammar is POSIX's, less aliases:
 *
 *   list      and_or ((';' | '&' | newline) and_or)*
 *   and_or    pipeline (('&&' | '||') pipeline)*
 *   pipeline  ['!'] command ('|' command)*
 *   command   simple | compound redirect* | name '(' ')' compound
 *   compound  { list } | ( list ) | if | while | until | for | case
 *
 * Words are kept as typed, quotes and all: expand.c expands them when
 * the command runs.  parse_next() takes one complete command (up to the
 * end of a line not inside anything) at a time, with the here-documents
 * that follow that line, and says when the text ends inside something
 * (P_INCOMPLETE) so that the caller can read more and try again.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sh.h"

enum tok {
	T_EOF, T_NEWLINE, T_SEMI, T_AMP, T_PIPE, T_AND_IF, T_OR_IF, T_DSEMI,
	T_LPAREN, T_RPAREN,
	T_LESS, T_GREAT, T_DGREAT, T_CLOBBER, T_LESSGREAT, T_LESSAND, T_GREATAND,
	T_DLESS, T_DLESSDASH,
	T_WORD, T_IO_NUMBER,
};

static const char *const tok_names[] = {
	"end of file", "newline", ";", "&", "|", "&&", "||", ";;", "(", ")",
	"<", ">", ">>", ">|", "<>", "<&", ">&", "<<", "<<-",
};

#define MAX_HEREDOCS 16

struct parser {
	const char *src;
	size_t pos;             /* where the next token starts */
	bool have;              /* tok is looked at, not yet taken */
	enum tok tok;
	size_t start, end;      /* its span */
	char *word;             /* T_WORD, T_IO_NUMBER: its text */
	size_t last_end;        /* the end of the last token taken */
	enum parse_result status;
	struct redir *heredocs[MAX_HEREDOCS];   /* waiting for the next newline */
	int nheredocs;
	int depth;
	bool final;             /* the text is all there is */
};

bool is_name(const char *s, size_t len)
{
	if (len == 0 || !(isalpha((unsigned char)s[0]) || s[0] == '_'))
		return false;
	for (size_t i = 1; i < len; i++)
		if (!(isalnum((unsigned char)s[i]) || s[i] == '_'))
			return false;
	return true;
}

/* ------------------------------------------------------------- lexing */

/*
 * Each skip_ function takes s[i] at the opening character and returns
 * the index just past the closing one, or 0 if the text ends first.
 */
static size_t skip_word_part(const char *s, size_t i);

static size_t skip_squote(const char *s, size_t i)
{
	const char *q = strchr(s + i + 1, '\'');
	return q ? (size_t)(q - s) + 1 : 0;
}

static size_t skip_bquote(const char *s, size_t i)
{
	for (i++; s[i]; i++) {
		if (s[i] == '\\' && s[i + 1])
			i++;
		else if (s[i] == '`')
			return i + 1;
	}
	return 0;
}

static size_t skip_dquote(const char *s, size_t i)
{
	for (i++; s[i];) {
		if (s[i] == '"')
			return i + 1;
		if (s[i] == '\\' && s[i + 1]) {
			i += 2;
		} else if (s[i] == '$' || s[i] == '`') {
			size_t j = s[i] == '$' ? skip_subst(s, i) : skip_bquote(s, i);
			if (j == 0)
				return 0;
			i = j;
		} else {
			i++;
		}
	}
	return 0;
}

/*
 * Past a $(...), $((...)), ${...} at s[i] (or just the '$' of anything
 * else); 0 if the text ends inside.  Inside, quotes and nested
 * substitutions are skipped whole, and parentheses or braces counted.
 */
size_t skip_subst(const char *s, size_t i)
{
	char open, close;
	if (s[i + 1] == '(') {
		open = '(', close = ')';
	} else if (s[i + 1] == '{') {
		open = '{', close = '}';
	} else {
		return i + 1;
	}
	int depth = 1;
	for (i += 2; s[i];) {
		char c = s[i];
		if (c == close) {
			if (--depth == 0)
				return i + 1;
			i++;
		} else if (c == open) {
			depth++;
			i++;
		} else if (c == '\\' && s[i + 1]) {
			i += 2;
		} else if (c == '\'' || c == '"' || c == '`' || c == '$') {
			size_t j = skip_word_part(s, i);
			if (j == 0)
				return 0;
			i = j;
		} else {
			i++;
		}
	}
	return 0;
}

static size_t skip_word_part(const char *s, size_t i)
{
	switch (s[i]) {
	case '\'':
		return skip_squote(s, i);
	case '"':
		return skip_dquote(s, i);
	case '`':
		return skip_bquote(s, i);
	case '$':
		return skip_subst(s, i);
	default:
		return i + 1;
	}
}

static bool is_meta(char c)
{
	return strchr(" \t\n;&|<>()", c) != NULL;
}

static void lex(struct parser *p)
{
	const char *s = p->src;
	size_t i = p->pos;

	free(p->word);
	p->word = NULL;
	for (;;) {
		while (s[i] == ' ' || s[i] == '\t')
			i++;
		if (s[i] != '\\' || s[i + 1] != '\n')
			break;
		i += 2;
		/* (A line that ends in \ goes on in the next, if one is to come.) */
		if (!s[i] && !p->final)
			p->status = P_INCOMPLETE;
	}
	if (s[i] == '#')
		while (s[i] && s[i] != '\n')
			i++;
	p->start = i;

	static const struct { const char *op; enum tok tok; } ops[] = {
		{ "&&", T_AND_IF }, { "||", T_OR_IF }, { ";;", T_DSEMI }, { "<<-", T_DLESSDASH },
		{ "<<", T_DLESS }, { ">>", T_DGREAT }, { "<&", T_LESSAND }, { ">&", T_GREATAND },
		{ "<>", T_LESSGREAT }, { ">|", T_CLOBBER }, { "&", T_AMP }, { "|", T_PIPE },
		{ ";", T_SEMI }, { "<", T_LESS }, { ">", T_GREAT }, { "(", T_LPAREN },
		{ ")", T_RPAREN }, { "\n", T_NEWLINE },
	};
	if (s[i] == '\0') {
		p->tok = T_EOF;
		p->end = p->pos = i;
		return;
	}
	for (size_t k = 0; k < sizeof(ops) / sizeof(ops[0]); k++) {
		size_t n = strlen(ops[k].op);
		if (strncmp(s + i, ops[k].op, n) == 0) {
			p->tok = ops[k].tok;
			p->end = p->pos = i + n;
			return;
		}
	}

	/* A word: up to an unquoted blank or operator character. */
	size_t j = i;
	while (s[j] && !is_meta(s[j])) {
		if (s[j] == '\\') {
			if (!s[j + 1] || (s[j + 1] == '\n' && !s[j + 2] && !p->final)) {
				p->status = P_INCOMPLETE;
				break;
			}
			j += 2;
			continue;
		}
		size_t k = skip_word_part(s, j);
		if (k == 0) {
			p->status = P_INCOMPLETE;
			j = strlen(s);
			break;
		}
		j = k;
	}
	p->word = strndup(s + i, j - i);
	p->tok = T_WORD;
	bool digits = j > i;
	for (size_t k = i; k < j; k++)
		digits &= isdigit((unsigned char)s[k]) != 0;
	if (digits && j - i < 3 && (s[j] == '<' || s[j] == '>'))
		p->tok = T_IO_NUMBER;
	p->end = p->pos = j;
}

static enum tok peek(struct parser *p)
{
	if (!p->have) {
		lex(p);
		p->have = true;
	}
	return p->tok;
}

static bool read_heredocs(struct parser *p);

/* Take the token looked at (its word, if any, is the caller's). */
static char *take(struct parser *p)
{
	peek(p);
	p->have = false;
	p->last_end = p->end;
	char *w = p->word;
	p->word = NULL;
	if (p->tok == T_NEWLINE && p->nheredocs)
		read_heredocs(p);
	return w;
}

static bool is_word(struct parser *p, const char *w)
{
	return peek(p) == T_WORD && strcmp(p->word, w) == 0;
}

/* The words that end a list (in a command's place). */
static bool at_end_word(struct parser *p)
{
	static const char *const ends[] = {
		"then", "else", "elif", "fi", "do", "done", "esac", "}", NULL,
	};
	if (peek(p) != T_WORD)
		return false;
	for (int i = 0; ends[i]; i++)
		if (strcmp(p->word, ends[i]) == 0)
			return true;
	return false;
}

static void syntax_error(struct parser *p)
{
	if (p->status != P_OK)
		return;
	if (peek(p) == T_EOF) {
		p->status = P_INCOMPLETE;
		return;
	}
	p->status = P_ERROR;
	fprintf(stderr, "sh: syntax error near '%s'\n",
		p->tok == T_WORD || p->tok == T_IO_NUMBER ? p->word : tok_names[p->tok]);
}

static bool expect_word(struct parser *p, const char *w)
{
	if (is_word(p, w)) {
		free(take(p));
		return true;
	}
	syntax_error(p);
	return false;
}

static void skip_newlines(struct parser *p)
{
	while (p->status == P_OK && peek(p) == T_NEWLINE)
		take(p);
}

/*
 * The here-documents of the line just ended: their lines follow it, up
 * to one that is just the delimiter.
 */
static bool read_heredocs(struct parser *p)
{
	const char *s = p->src;
	size_t i = p->pos;

	for (int h = 0; h < p->nheredocs; h++) {
		struct redir *r = p->heredocs[h];
		size_t cap = 256, n = 0;
		char *body = malloc(cap);
		for (;;) {
			if (!s[i]) {
				free(body);
				p->status = P_INCOMPLETE;
				p->nheredocs = 0;
				return false;
			}
			size_t len = strcspn(s + i, "\n");
			size_t start = i;
			if (r->strip_tabs)
				while (start < i + len && s[start] == '\t')
					start++;
			size_t llen = i + len - start;
			bool nl = s[i + len] == '\n';
			if (!nl && !s[i + len] && !p->final) {
				/* (the last line, with no newline: more may come) */
				free(body);
				p->status = P_INCOMPLETE;
				p->nheredocs = 0;
				return false;
			}
			i += len + nl;
			if (llen == strlen(r->word) && strncmp(s + start, r->word, llen) == 0)
				break;
			if (n + llen + 2 > cap) {
				cap = 2 * (n + llen + 2);
				body = realloc(body, cap);
			}
			memcpy(body + n, s + start, llen);
			n += llen;
			body[n++] = '\n';
		}
		body[n] = '\0';
		r->here = body;
	}
	p->nheredocs = 0;
	p->pos = i;
	return true;
}

/* ------------------------------------------------------------ parsing */

static struct node *new_node(enum node_type type)
{
	struct node *n = calloc(1, sizeof(*n));
	n->type = type;
	return n;
}

static void set_text(struct parser *p, struct node *n, size_t start)
{
	free(n->text);
	n->text = strndup(p->src + start, p->last_end > start ? p->last_end - start : 0);
}

static struct node *parse_list(struct parser *p, bool multiline);
static struct node *parse_command(struct parser *p);

static bool is_redirect(enum tok t)
{
	return t == T_IO_NUMBER || (t >= T_LESS && t <= T_DLESSDASH);
}

/* Remove a here-document delimiter's quotes. */
static char *unquote_delim(const char *w, bool *quoted)
{
	char *out = malloc(strlen(w) + 1), *o = out;
	*quoted = false;
	for (; *w; w++) {
		if (*w == '\'' || *w == '"') {
			*quoted = true;
		} else if (*w == '\\' && w[1]) {
			*quoted = true;
			*o++ = *++w;
		} else {
			*o++ = *w;
		}
	}
	*o = '\0';
	return out;
}

static struct redir *parse_redirect(struct parser *p)
{
	int fd = -1;
	if (peek(p) == T_IO_NUMBER) {
		char *w = take(p);
		fd = atoi(w);
		free(w);
	}
	enum tok t = peek(p);
	take(p);
	if (peek(p) != T_WORD) {
		syntax_error(p);
		return NULL;
	}
	struct redir *r = calloc(1, sizeof(*r));
	char *w = take(p);
	switch (t) {
	case T_LESS:      r->type = R_IN; break;
	case T_GREAT:     r->type = R_OUT; break;
	case T_DGREAT:    r->type = R_APPEND; break;
	case T_CLOBBER:   r->type = R_CLOBBER; break;
	case T_LESSGREAT: r->type = R_INOUT; break;
	case T_LESSAND:   r->type = R_DUPIN; break;
	case T_GREATAND:  r->type = R_DUPOUT; break;
	default:          r->type = R_HEREDOC; break;
	}
	bool input = t == T_LESS || t == T_LESSGREAT || t == T_LESSAND || t == T_DLESS ||
		     t == T_DLESSDASH;
	r->fd = fd >= 0 ? fd : input ? 0 : 1;
	if (r->type == R_HEREDOC) {
		bool quoted;
		r->word = unquote_delim(w, &quoted);
		free(w);
		r->here_expand = !quoted;
		r->strip_tabs = t == T_DLESSDASH;
		if (p->nheredocs == MAX_HEREDOCS) {
			fprintf(stderr, "sh: too many here-documents on a line\n");
			p->status = P_ERROR;
		} else {
			p->heredocs[p->nheredocs++] = r;
		}
	} else {
		r->word = w;
	}
	return r;
}

static void add_redirect(struct redir **list, struct redir *r)
{
	while (*list)
		list = &(*list)->next;
	*list = r;
}

static void push(void ***v, int *n, void *x)
{
	*v = realloc(*v, (*n + 1) * sizeof(**v));
	(*v)[(*n)++] = x;
}

static bool is_assignment(const char *w)
{
	const char *eq = strchr(w, '=');
	return eq && is_name(w, eq - w);
}

static struct node *parse_simple(struct parser *p)
{
	size_t start = p->start;
	struct node *n = new_node(N_SIMPLE);
	char **assigns = NULL, **words = NULL;
	int na = 0, nw = 0;

	while (p->status == P_OK) {
		enum tok t = peek(p);
		if (is_redirect(t)) {
			struct redir *r = parse_redirect(p);
			if (r)
				add_redirect(&n->redirs, r);
		} else if (t == T_WORD) {
			char *w = take(p);
			if (nw == 0 && is_assignment(w))
				push((void ***)&assigns, &na, w);
			else
				push((void ***)&words, &nw, w);
		} else {
			break;
		}
	}
	n->nwords = na + nw;
	n->nassign = na;
	n->words = malloc((n->nwords + 1) * sizeof(char *));
	if (na)
		memcpy(n->words, assigns, na * sizeof(char *));
	if (nw)
		memcpy(n->words + na, words, nw * sizeof(char *));
	n->words[n->nwords] = NULL;
	free(assigns);
	free(words);
	if (n->nwords == 0 && !n->redirs)
		syntax_error(p);
	set_text(p, n, start);
	return n;
}

/* A list that may not be empty, inside a compound command. */
static struct node *body(struct parser *p)
{
	struct node *n = parse_list(p, true);
	if (!n)
		syntax_error(p);
	return n;
}

static struct node *parse_if(struct parser *p)
{
	struct node *n = new_node(N_IF);
	n->a = body(p);
	expect_word(p, "then");
	n->b = body(p);
	if (is_word(p, "elif")) {
		size_t start = p->start;
		free(take(p));
		n->c = parse_if(p);
		set_text(p, n->c, start);
		return n;
	}
	if (is_word(p, "else")) {
		free(take(p));
		n->c = body(p);
	}
	expect_word(p, "fi");
	return n;
}

static struct node *parse_for(struct parser *p)
{
	struct node *n = new_node(N_FOR);
	if (peek(p) != T_WORD || !is_name(p->word, strlen(p->word))) {
		syntax_error(p);
		return n;
	}
	n->name = take(p);
	skip_newlines(p);
	if (is_word(p, "in")) {
		free(take(p));
		n->has_in = true;
		while (peek(p) == T_WORD)
			push((void ***)&n->words, &n->nwords, take(p));
		if (peek(p) != T_SEMI && peek(p) != T_NEWLINE) {
			syntax_error(p);
			return n;
		}
		take(p);
	} else if (peek(p) == T_SEMI) {
		take(p);
	}
	skip_newlines(p);
	expect_word(p, "do");
	n->a = body(p);
	expect_word(p, "done");
	return n;
}

static struct node *parse_case(struct parser *p)
{
	struct node *n = new_node(N_CASE);
	struct case_item **tail = &n->items;

	if (peek(p) != T_WORD) {
		syntax_error(p);
		return n;
	}
	n->subject = take(p);
	skip_newlines(p);
	if (!expect_word(p, "in"))
		return n;
	skip_newlines(p);
	while (p->status == P_OK && !is_word(p, "esac")) {
		struct case_item *it = calloc(1, sizeof(*it));
		*tail = it;
		tail = &it->next;
		if (peek(p) == T_LPAREN)
			take(p);
		for (;;) {
			if (peek(p) != T_WORD) {
				syntax_error(p);
				return n;
			}
			push((void ***)&it->pats, &it->npats, take(p));
			if (peek(p) != T_PIPE)
				break;
			take(p);
		}
		if (peek(p) != T_RPAREN) {
			syntax_error(p);
			return n;
		}
		take(p);
		it->body = parse_list(p, true);
		if (peek(p) == T_DSEMI) {
			take(p);
			skip_newlines(p);
		} else if (!is_word(p, "esac")) {
			syntax_error(p);
			return n;
		}
	}
	expect_word(p, "esac");
	return n;
}

static struct node *parse_compound(struct parser *p)
{
	struct node *n;
	if (peek(p) == T_LPAREN) {
		take(p);
		n = new_node(N_SUBSHELL);
		n->a = body(p);
		if (peek(p) != T_RPAREN)
			syntax_error(p);
		else
			take(p);
		return n;
	}
	char *w = take(p);
	if (strcmp(w, "{") == 0) {
		n = new_node(N_GROUP);
		n->a = body(p);
		expect_word(p, "}");
	} else if (strcmp(w, "if") == 0) {
		n = parse_if(p);
	} else if (strcmp(w, "while") == 0 || strcmp(w, "until") == 0) {
		n = new_node(w[0] == 'w' ? N_WHILE : N_UNTIL);
		n->a = body(p);
		expect_word(p, "do");
		n->b = body(p);
		expect_word(p, "done");
	} else if (strcmp(w, "for") == 0) {
		n = parse_for(p);
	} else {
		n = parse_case(p);
	}
	free(w);
	return n;
}

static bool at_compound(struct parser *p)
{
	static const char *const starts[] = { "{", "if", "while", "until", "for", "case", NULL };
	if (peek(p) == T_LPAREN)
		return true;
	if (p->tok != T_WORD)
		return false;
	for (int i = 0; starts[i]; i++)
		if (strcmp(p->word, starts[i]) == 0)
			return true;
	return false;
}

/* Is the word looked at a function's name, "name ( )" ? */
static bool at_function(struct parser *p)
{
	if (peek(p) != T_WORD || !is_name(p->word, strlen(p->word)))
		return false;
	const char *s = p->src + p->end;
	while (*s == ' ' || *s == '\t')
		s++;
	if (*s++ != '(')
		return false;
	while (*s == ' ' || *s == '\t')
		s++;
	return *s == ')';
}

static struct node *parse_command(struct parser *p)
{
	size_t start = p->start;
	struct node *n;

	if (++p->depth > 200) {
		fprintf(stderr, "sh: commands nested too deep\n");
		p->status = P_ERROR;
		return NULL;
	}
	if (at_function(p)) {
		n = new_node(N_FUNC);
		n->name = take(p);
		take(p);        /* ( */
		take(p);        /* ) */
		skip_newlines(p);
		if (!at_compound(p)) {
			syntax_error(p);
			p->depth--;
			return n;
		}
		n->a = parse_command(p);
	} else if (at_compound(p)) {
		n = parse_compound(p);
		while (p->status == P_OK && is_redirect(peek(p))) {
			struct redir *r = parse_redirect(p);
			if (r)
				add_redirect(&n->redirs, r);
		}
	} else if (at_end_word(p)) {
		syntax_error(p);
		p->depth--;
		return NULL;
	} else {
		n = parse_simple(p);
	}
	p->depth--;
	set_text(p, n, start);
	return n;
}

static struct node *parse_pipeline(struct parser *p)
{
	size_t start = p->start;
	bool negate = false;
	if (is_word(p, "!")) {
		free(take(p));
		negate = true;
	}
	struct node *first = parse_command(p);
	if (!first || p->status != P_OK)
		return first;
	if (peek(p) != T_PIPE && !negate)
		return first;
	struct node *n = new_node(N_PIPELINE);
	n->negate = negate;
	push((void ***)&n->kids, &n->nkids, first);
	while (p->status == P_OK && peek(p) == T_PIPE) {
		take(p);
		skip_newlines(p);
		struct node *k = parse_command(p);
		if (!k)
			break;
		push((void ***)&n->kids, &n->nkids, k);
	}
	set_text(p, n, start);
	return n;
}

static struct node *parse_and_or(struct parser *p)
{
	size_t start = p->start;
	struct node *left = parse_pipeline(p);
	while (left && p->status == P_OK && (peek(p) == T_AND_IF || peek(p) == T_OR_IF)) {
		struct node *n = new_node(p->tok == T_AND_IF ? N_AND : N_OR);
		take(p);
		skip_newlines(p);
		n->a = left;
		n->b = parse_pipeline(p);
		set_text(p, n, start);
		left = n;
		if (!n->b)
			break;
	}
	return left;
}

/*
 * A list of and-or lists.  'multiline' (inside a compound command):
 * newlines separate them too, and the list ends at a word that closes
 * something; otherwise it ends at a newline.  NULL if it is empty.
 */
static struct node *parse_list(struct parser *p, bool multiline)
{
	struct node *n = new_node(N_LIST);
	size_t start = 0;

	for (;;) {
		if (multiline)
			skip_newlines(p);
		if (p->status != P_OK)
			break;
		enum tok t = peek(p);
		if (t == T_EOF || t == T_RPAREN || t == T_DSEMI || t == T_NEWLINE || at_end_word(p))
			break;
		if (n->nkids == 0)
			start = p->start;
		struct node *k = parse_and_or(p);
		if (!k)
			break;
		push((void ***)&n->kids, &n->nkids, k);
		n->bg = realloc(n->bg, n->nkids * sizeof(bool));
		n->bg[n->nkids - 1] = false;
		if (p->status != P_OK)
			break;
		t = peek(p);
		if (t == T_SEMI || t == T_AMP) {
			n->bg[n->nkids - 1] = t == T_AMP;
			take(p);
		} else if (!(t == T_NEWLINE && multiline)) {
			break;
		}
	}
	if (n->nkids == 0) {
		free_node(n);
		return NULL;
	}
	set_text(p, n, start);
	return n;
}

/*
 * Parse the next complete command of src from *pos, leaving *pos after
 * it (and its here-documents).  P_EMPTY: nothing but blank lines and
 * comments; P_INCOMPLETE: the text ends inside it (*pos unchanged);
 * P_ERROR: a syntax error, which it reported.  'final': no more text
 * will come (a last here-document line need not end in a newline).
 */
enum parse_result parse_next(const char *src, size_t *pos, struct node **out, bool final)
{
	struct parser p = { .src = src, .pos = *pos, .status = P_OK, .final = final };
	*out = NULL;

	skip_newlines(&p);
	if (p.status == P_OK && peek(&p) == T_EOF) {
		*pos = p.end;
		free(p.word);
		return P_EMPTY;
	}
	struct node *n = p.status == P_OK ? parse_list(&p, false) : NULL;
	if (p.status == P_OK) {
		enum tok t = peek(&p);
		if (t == T_NEWLINE)
			take(&p);
		else if (t != T_EOF)
			syntax_error(&p);
		else if (p.nheredocs)
			p.status = P_INCOMPLETE;
	}
	free(p.word);
	if (p.status != P_OK || !n) {
		free_node(n);
		return p.status == P_OK ? P_ERROR : p.status;
	}
	*pos = p.pos;
	*out = n;
	return P_OK;
}

static void free_strings(char **v, int n)
{
	for (int i = 0; i < n; i++)
		free(v[i]);
	free(v);
}

/* Free a tree, but for the function definitions in it that were run (kept). */
void free_node(struct node *n)
{
	if (!n || n->kept)
		return;
	free(n->text);
	for (struct redir *r = n->redirs, *next; r; r = next) {
		next = r->next;
		free(r->word);
		free(r->here);
		free(r);
	}
	free_strings(n->words, n->nwords);
	for (int i = 0; i < n->nkids; i++)
		free_node(n->kids[i]);
	free(n->kids);
	free(n->bg);
	free_node(n->a);
	free_node(n->b);
	free_node(n->c);
	free(n->name);
	free(n->subject);
	for (struct case_item *it = n->items, *next; it; it = next) {
		next = it->next;
		free_strings(it->pats, it->npats);
		free_node(it->body);
		free(it);
	}
	free(n);
}
