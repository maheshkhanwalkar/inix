/*
 * sed: the stream editor.
 *
 *   sed [-nE] [-i[suffix]] script [file ...]
 *   sed [-nE] [-i[suffix]] -e script ... -f file ... [file ...]
 *
 * The script is compiled into an array of commands; each input line is
 * read into the pattern space, the commands whose addresses select it
 * run in order, and the pattern space is printed (unless -n).  The
 * commands are POSIX's ({ } = a b c d D g G h H i l n N p P q r s t w
 * x y : #) and GNU's Q, with "a text" on one line, \n in replacements
 * and the I flag (case ignored) to s and addresses.  -i edits each file
 * in place (keeping the old one with the suffix, if given); otherwise
 * the files are one stream, as if they were one file.
 */
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <regex.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

/* ------------------------------------------------------------ strings */

struct str {
	char *s;
	size_t len, cap;
};

static void die(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "sed: ");
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	exit(1);
}

/* Room for n bytes and a NUL; the string is kept terminated, even empty
 * (an empty s replacement, //, is read as a C string). */
static void str_reserve(struct str *s, size_t n)
{
	if (n + 1 > s->cap) {
		s->cap = 2 * (n + 1) < 64 ? 64 : 2 * (n + 1);
		s->s = realloc(s->s, s->cap);
		if (!s->s)
			die("out of memory");
	}
	s->s[s->len] = '\0';
}

static void str_add(struct str *s, const char *p, size_t n)
{
	str_reserve(s, s->len + n);
	memcpy(s->s + s->len, p, n);
	s->len += n;
	s->s[s->len] = '\0';
}

static void str_set(struct str *s, const char *p, size_t n)
{
	s->len = 0;
	str_add(s, p, n);
}

/* ------------------------------------------------------------ the script */

enum { A_NONE, A_LINE, A_LAST, A_RE, A_STEP, A_PLUS };

struct addr {
	int type;
	long line;              /* A_LINE; A_STEP: first; A_PLUS: how many more */
	long step;              /* A_STEP: first~step */
	regex_t *re;            /* NULL with A_RE: the last one used */
};

struct cmd {
	struct addr a1, a2;
	bool negate;
	bool active;            /* inside the range a1,a2 */
	long end;               /* with A_PLUS: the range's last line */
	char name;
	char *text;             /* a i c: the text; b t: the label; r w: the file */
	int jump;               /* b t: where to (or the end); {: the matching } */
	FILE *wfile;            /* w, and s with w */
	/* s */
	regex_t *re;
	char *rep;
	bool global, print;
	long nth;
	/* y */
	unsigned char map[256];
};

static struct cmd *cmds;
static int ncmds, cmds_cap;
static bool extended, quiet, in_place;
static const char *suffix;
static regex_t *last_re;

/* The whole script, its pieces joined with newlines. */
static struct str script;

static struct {
	char *name;
	FILE *f;
} wfiles[32];
static int nwfiles;

static FILE *open_wfile(const char *name)
{
	for (int i = 0; i < nwfiles; i++)
		if (!strcmp(wfiles[i].name, name))
			return wfiles[i].f;
	if (nwfiles == 32)
		die("too many w files");
	FILE *f = strcmp(name, "/dev/stdout") == 0 ? stdout : fopen(name, "w");
	if (!f)
		die("%s: %s", name, strerror(errno));
	wfiles[nwfiles].name = strdup(name);
	wfiles[nwfiles++].f = f;
	return f;
}

static const char *p;           /* where the parser is in the script */

static void skip_blanks(void)
{
	while (*p == ' ' || *p == '\t')
		p++;
}

/*
 * Text up to an unescaped delimiter (consumed): \delim is the delimiter
 * itself, \n a newline (in regular expressions too), other escapes kept.
 */
static char *delimited(char delim, bool is_re)
{
	struct str s = { 0 };
	str_reserve(&s, 0);
	for (;;) {
		if (!*p)
			die("unterminated: %c expected", delim);
		if (*p == '\\' && p[1]) {
			if (p[1] == delim && delim != '&') {
				str_add(&s, &delim, 1);
			} else if (p[1] == 'n' && is_re) {
				str_add(&s, "\n", 1);
			} else if (p[1] == '\n') {
				str_add(&s, "\n", 1);
			} else {
				str_add(&s, p, 2);
			}
			p += 2;
			continue;
		}
		if (*p == delim) {
			p++;
			break;
		}
		if (*p == '\n' && is_re)
			die("newline in a regular expression");
		str_add(&s, p++, 1);
	}
	return s.s;
}

static regex_t *compile(const char *pattern, bool icase)
{
	if (!*pattern)
		return NULL;                    /* (the last one used) */
	regex_t *re = malloc(sizeof(*re));
	int err = regcomp(re, pattern, (extended ? REG_EXTENDED : 0) | (icase ? REG_ICASE : 0));
	if (err) {
		char msg[128];
		regerror(err, re, msg, sizeof(msg));
		die("%s: %s", pattern, msg);
	}
	return re;
}

static bool address(struct addr *a)
{
	if (isdigit((unsigned char)*p)) {
		a->type = A_LINE;
		a->line = strtol(p, (char **)&p, 10);
		if (*p == '~') {
			p++;
			a->type = A_STEP;
			a->step = strtol(p, (char **)&p, 10);
		}
		return true;
	}
	if (*p == '+' && isdigit((unsigned char)p[1])) {
		p++;
		a->type = A_PLUS;
		a->line = strtol(p, (char **)&p, 10);
		return true;
	}
	if (*p == '$') {
		a->type = A_LAST;
		p++;
		return true;
	}
	if (*p == '/' || *p == '\\') {
		char delim = *p == '\\' ? *++p : '/';
		p++;
		char *pat = delimited(delim, true);
		bool icase = false;
		if (*p == 'I') {
			icase = true;
			p++;
		}
		a->type = A_RE;
		a->re = compile(pat, icase);
		free(pat);
		return true;
	}
	return false;
}

/* The text of a, i or c: "\<newline>text" (POSIX) or "text" (GNU). */
static char *text_arg(void)
{
	skip_blanks();
	if (*p == '\\') {
		p++;
		if (*p == '\n')
			p++;
		else
			skip_blanks();
	}
	struct str s = { 0 };
	str_reserve(&s, 0);
	while (*p && *p != '\n') {
		if (*p == '\\' && p[1]) {
			p++;                    /* (\<newline> goes on; \x is x) */
		}
		str_add(&s, p++, 1);
	}
	return s.s;
}

/* A file name or label: the rest of the line (labels end at ; too). */
static char *word_arg(bool label)
{
	skip_blanks();
	const char *start = p;
	while (*p && *p != '\n' && !(label && (*p == ';' || *p == '}')))
		p++;
	const char *end = p;
	while (end > start && (end[-1] == ' ' || end[-1] == '\t'))
		end--;
	return strndup(start, end - start);
}

static struct cmd *new_cmd(void)
{
	if (ncmds == cmds_cap) {
		cmds_cap = cmds_cap ? 2 * cmds_cap : 32;
		cmds = realloc(cmds, cmds_cap * sizeof(*cmds));
	}
	struct cmd *c = &cmds[ncmds++];
	memset(c, 0, sizeof(*c));
	c->jump = -1;
	return c;
}

static void parse_s(struct cmd *c)
{
	char delim = *p++;
	if (!delim || delim == '\n' || delim == '\\')
		die("bad s delimiter");
	char *pat = delimited(delim, true);
	c->rep = delimited(delim, false);
	bool icase = false;
	for (;;) {
		if (*p == 'g') {
			c->global = true;
			p++;
		} else if (*p == 'p') {
			c->print = true;
			p++;
		} else if (*p == 'I' || *p == 'i') {
			icase = true;
			p++;
		} else if (isdigit((unsigned char)*p)) {
			c->nth = strtol(p, (char **)&p, 10);
			if (c->nth < 1)
				die("s: the occurrence is from 1");
		} else if (*p == 'w') {
			p++;
			char *name = word_arg(false);
			c->wfile = open_wfile(name);
			free(name);
			break;
		} else {
			break;
		}
	}
	c->re = compile(pat, icase);
	free(pat);
}

static void parse_y(struct cmd *c)
{
	char delim = *p++;
	char *from = delimited(delim, false), *to = delimited(delim, false);
	/* (Only \\ and \n are escapes here; delimited kept the rest.) */
	unsigned char a[256], b[256];
	size_t na = 0, nb = 0;
	for (char *s = from; *s && na < 256; s++)
		a[na++] = *s == '\\' && s[1] == 'n' ? (s++, '\n') : *s == '\\' && s[1] == '\\' ? (s++, '\\') : *s;
	for (char *s = to; *s && nb < 256; s++)
		b[nb++] = *s == '\\' && s[1] == 'n' ? (s++, '\n') : *s == '\\' && s[1] == '\\' ? (s++, '\\') : *s;
	if (na != nb)
		die("y: the strings differ in length");
	for (int i = 0; i < 256; i++)
		c->map[i] = i;
	for (size_t i = 0; i < na; i++)
		c->map[a[i]] = b[i];
	free(from);
	free(to);
}

static void parse_script(void)
{
	int open[64], nopen = 0;

	p = script.s;
	for (;;) {
		while (*p == ' ' || *p == '\t' || *p == '\n' || *p == ';')
			p++;
		if (!*p)
			break;
		if (*p == '#') {
			while (*p && *p != '\n')
				p++;
			continue;
		}
		struct cmd *c = new_cmd();
		if (address(&c->a1)) {
			skip_blanks();
			if (*p == ',') {
				p++;
				skip_blanks();
				if (!address(&c->a2))
					die("a second address is expected");
			}
		}
		if (c->a1.type == A_PLUS || (c->a1.type == A_STEP && c->a2.type))
			die("bad address");
		/* 0,/re/: the range is open from the start (re may end it on line 1). */
		if (c->a1.type == A_LINE && c->a1.line == 0 && c->a2.type != A_RE)
			die("line 0 is only for 0,/re/");
		skip_blanks();
		while (*p == '!') {
			c->negate = true;
			p++;
			skip_blanks();
		}
		c->name = *p ? *p++ : '\0';
		switch (c->name) {
		case '{':
			if (nopen == 64)
				die("{ nested too deeply");
			open[nopen++] = ncmds - 1;
			continue;
		case '}':
			if (!nopen)
				die("unexpected }");
			if (c->a1.type)
				die("} takes no address");
			cmds[open[--nopen]].jump = ncmds - 1;
			break;
		case 'a': case 'i': case 'c':
			c->text = text_arg();
			break;
		case 'b': case 't':
			c->text = word_arg(true);
			break;
		case ':':
			if (c->a1.type)
				die(": takes no address");
			c->text = word_arg(true);
			if (!*c->text)
				die(": needs a label");
			break;
		case 'r':
			c->text = word_arg(false);
			break;
		case 'w':
			c->text = word_arg(false);
			c->wfile = open_wfile(c->text);
			break;
		case 's':
			parse_s(c);
			break;
		case 'y':
			parse_y(c);
			break;
		case 'q': case 'Q':
			skip_blanks();
			c->jump = isdigit((unsigned char)*p) ? strtol(p, (char **)&p, 10) : 0;
			break;
		case '=': case 'd': case 'D': case 'g': case 'G': case 'h': case 'H':
		case 'l': case 'n': case 'N': case 'p': case 'P': case 'x':
			break;
		default:
			die("unknown command: '%c'", c->name ? c->name : ' ');
		}
		/* After a command: blanks, then ; } # or the line's end. */
		skip_blanks();
		if (*p && *p != ';' && *p != '\n' && *p != '}' && *p != '#')
			die("extra characters after command '%c'", c->name);
	}
	if (nopen)
		die("{ without }");
	/* Labels to indexes. */
	for (int i = 0; i < ncmds; i++) {
		struct cmd *c = &cmds[i];
		if (c->name != 'b' && c->name != 't')
			continue;
		c->jump = ncmds;
		if (!*c->text)
			continue;
		int j;
		for (j = 0; j < ncmds; j++)
			if (cmds[j].name == ':' && !strcmp(cmds[j].text, c->text))
				break;
		if (j == ncmds)
			die("no label: %s", c->text);
		c->jump = j;
	}
}

/* ------------------------------------------------------------ input */

static char **files;
static int nfiles, file_at;
static FILE *in;
static struct str ahead;        /* the next line, read to know if this is the last */
static bool have_ahead;
static long line_no;
static FILE *out;

static bool open_next(void)
{
	while (file_at < nfiles) {
		const char *name = files[file_at++];
		if (!strcmp(name, "-")) {
			in = stdin;
			return true;
		}
		in = fopen(name, "r");
		if (in)
			return true;
		fprintf(stderr, "sed: %s: %s\n", name, strerror(errno));
	}
	return false;
}

/* The next line into *s (no newline); false at the end of the input. */
static bool raw_line(struct str *s)
{
	static char *buf;
	static size_t cap;
	for (;;) {
		if (!in && !open_next())
			return false;
		ssize_t n = getline(&buf, &cap, in);
		if (n > 0) {
			if (buf[n - 1] == '\n')
				n--;
			str_set(s, buf, n);
			return true;
		}
		if (in != stdin)
			fclose(in);
		in = NULL;
		if (in_place)
			return false;           /* (each file on its own) */
	}
}

static bool next_line(struct str *s)
{
	if (!have_ahead && !raw_line(&ahead))
		return false;
	str_set(s, ahead.s, ahead.len);
	have_ahead = raw_line(&ahead);
	line_no++;
	return true;
}

static bool is_last(void)
{
	return !have_ahead;
}

/* ------------------------------------------------------------ running */

static struct str pattern, hold;
static struct str appended;     /* a and r output, at the end of the cycle */
static bool replaced;           /* for t: an s since the last line or t */

static bool matches(regex_t *re, const struct str *s, size_t nm, regmatch_t *m, int flags)
{
	if (!re) {
		if (!last_re)
			die("no previous regular expression");
		re = last_re;
	}
	last_re = re;
	return regexec(re, s->s ? s->s : "", nm, m, flags) == 0;
}

static bool addr_match(struct addr *a)
{
	switch (a->type) {
	case A_LINE: return line_no == a->line;
	case A_STEP: return a->step <= 0 ? line_no == a->line :
			    line_no >= a->line && (line_no - a->line) % a->step == 0;
	case A_LAST: return is_last();
	case A_RE: return matches(a->re, &pattern, 0, NULL, 0);
	}
	return false;
}

static bool selected(struct cmd *c)
{
	bool r;
	if (!c->a1.type) {
		r = true;
	} else if (!c->a2.type) {
		r = addr_match(&c->a1);
	} else if (c->active) {
		/* In the range: this line is its last if a2 says so. */
		if (c->a2.type == A_LINE ? line_no >= c->a2.line :
		    c->a2.type == A_PLUS ? line_no >= c->end : addr_match(&c->a2))
			c->active = false;
		r = true;
	} else if (addr_match(&c->a1)) {
		/* (A second address that is a line already past: just this line.) */
		c->end = line_no + c->a2.line;
		c->active = !(c->a2.type == A_LINE && c->a2.line <= line_no) &&
			    !(c->a2.type == A_PLUS && c->end <= line_no) &&
			    !(c->a2.type == A_LAST && is_last());
		r = true;
	} else {
		r = false;
	}
	return r != c->negate;
}

static void print_str(FILE *f, const char *s, size_t n)
{
	fwrite(s, 1, n, f);
	fputc('\n', f);
}

static void list(const struct str *s)
{
	int col = 0;
	for (size_t i = 0; i < s->len; i++) {
		unsigned char c = s->s[i];
		char buf[8];
		static const char esc[] = "\\\\\aa\bb\ff\nn\rr\tt\vv";
		const char *e = c ? strchr(esc, c) : NULL;
		if (e && (e - esc) % 2 == 0)
			snprintf(buf, sizeof(buf), "\\%c", e[1]);
		else if (isprint(c))
			snprintf(buf, sizeof(buf), "%c", c);
		else
			snprintf(buf, sizeof(buf), "\\%03o", c);
		if (col + strlen(buf) > 69) {
			fputs("\\\n", out);
			col = 0;
		}
		fputs(buf, out);
		col += strlen(buf);
	}
	fputs("$\n", out);
}

static void substitute(struct cmd *c)
{
	regmatch_t m[10];
	struct str r = { 0 };
	size_t off = 0;
	long count = 0;
	bool any = false;

	str_reserve(&r, 0);
	while (off <= pattern.len && matches(c->re, &(struct str){ pattern.s + off, pattern.len - off, 0 },
					     10, m, off ? REG_NOTBOL : 0)) {
		count++;
		size_t so = off + m[0].rm_so, eo = off + m[0].rm_eo;
		str_add(&r, pattern.s + off, so - off);
		if (c->nth && count < c->nth) {
			/* (Not this one: keep it.) */
			str_add(&r, pattern.s + so, eo - so);
		} else {
			for (const char *q = c->rep; *q; q++) {
				if (*q == '&') {
					str_add(&r, pattern.s + so, eo - so);
				} else if (*q == '\\' && q[1] >= '0' && q[1] <= '9') {
					int k = *++q - '0';
					if (m[k].rm_so >= 0)
						str_add(&r, pattern.s + off + m[k].rm_so, m[k].rm_eo - m[k].rm_so);
				} else if (*q == '\\' && q[1] == 'n') {
					str_add(&r, "\n", 1);
					q++;
				} else if (*q == '\\' && q[1]) {
					str_add(&r, ++q, 1);
				} else {
					str_add(&r, q, 1);
				}
			}
			any = true;
		}
		if (eo == so) {
			/* An empty match: the next byte is kept, and the search goes past it. */
			if (so < pattern.len)
				str_add(&r, pattern.s + so, 1);
			off = so + 1;
		} else {
			off = eo;
		}
		if (any && !c->global)
			break;
	}
	if (!any) {
		free(r.s);
		return;
	}
	if (off < pattern.len)
		str_add(&r, pattern.s + off, pattern.len - off);
	free(pattern.s);
	pattern = r;
	replaced = true;
	if (c->print)
		print_str(out, pattern.s, pattern.len);
	if (c->wfile)
		print_str(c->wfile, pattern.s, pattern.len);
}

static void append_file(const char *name)
{
	FILE *f = fopen(name, "r");
	if (!f)
		return;                         /* (a file not there adds nothing) */
	char buf[4096];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
		str_add(&appended, buf, n);
	if (appended.len && appended.s[appended.len - 1] != '\n')
		str_add(&appended, "\n", 1);
	fclose(f);
}

static void end_cycle(bool autoprint)
{
	if (autoprint && !quiet)
		print_str(out, pattern.s, pattern.len);
	if (appended.len) {
		fwrite(appended.s, 1, appended.len, out);
		appended.len = 0;
	}
}

/* Run the script over the input; returns the exit status (q n). */
static int run(void)
{
	bool restart = false;           /* D: no new line */

	for (;;) {
		if (!restart && !next_line(&pattern))
			return 0;
		restart = false;
		replaced = false;
		int pc = 0;
		bool autoprint = true;
		while (pc < ncmds) {
			struct cmd *c = &cmds[pc];
			if (c->name == '}' || c->name == ':') {
				pc++;
				continue;
			}
			if (!selected(c)) {
				pc = c->name == '{' ? c->jump + 1 : pc + 1;
				continue;
			}
			switch (c->name) {
			case '{':
				break;
			case '=':
				fprintf(out, "%ld\n", line_no);
				break;
			case 'a':
				str_add(&appended, c->text, strlen(c->text));
				str_add(&appended, "\n", 1);
				break;
			case 'i':
				print_str(out, c->text, strlen(c->text));
				break;
			case 'c':
				/* (With a range, the text once, at its end.) */
				if (!c->a2.type || !c->active || c->negate)
					print_str(out, c->text, strlen(c->text));
				autoprint = false;
				pc = ncmds;
				continue;
			case 'b':
				pc = c->jump;
				continue;
			case 't':
				if (replaced) {
					replaced = false;
					pc = c->jump;
					continue;
				}
				break;
			case 'd':
				autoprint = false;
				pc = ncmds;
				continue;
			case 'D': {
				char *nl = memchr(pattern.s, '\n', pattern.len);
				if (!nl) {
					autoprint = false;
					pc = ncmds;
					continue;
				}
				size_t cut = nl - pattern.s + 1;
				memmove(pattern.s, pattern.s + cut, pattern.len - cut + 1);
				pattern.len -= cut;
				end_cycle(false);
				restart = true;
				goto next_cycle;
			}
			case 'g':
				str_set(&pattern, hold.s ? hold.s : "", hold.len);
				break;
			case 'G':
				str_add(&pattern, "\n", 1);
				str_add(&pattern, hold.s ? hold.s : "", hold.len);
				break;
			case 'h':
				str_set(&hold, pattern.s, pattern.len);
				break;
			case 'H':
				str_add(&hold, "\n", 1);
				str_add(&hold, pattern.s, pattern.len);
				break;
			case 'l':
				list(&pattern);
				break;
			case 'n':
				if (is_last()) {
					/* (No next line: as at the script's end, then done.) */
					end_cycle(true);
					return 0;
				}
				end_cycle(true);
				next_line(&pattern);
				break;
			case 'N': {
				if (is_last()) {
					end_cycle(true);
					return 0;
				}
				if (appended.len) {
					fwrite(appended.s, 1, appended.len, out);
					appended.len = 0;
				}
				struct str next = { 0 };
				next_line(&next);
				str_add(&pattern, "\n", 1);
				str_add(&pattern, next.s, next.len);
				free(next.s);
				break;
			}
			case 'p':
				print_str(out, pattern.s, pattern.len);
				break;
			case 'P': {
				char *nl = memchr(pattern.s, '\n', pattern.len);
				print_str(out, pattern.s, nl ? (size_t)(nl - pattern.s) : pattern.len);
				break;
			}
			case 'q':
				end_cycle(true);
				return c->jump;
			case 'Q':
				return c->jump;
			case 'r':
				append_file(c->text);
				break;
			case 's':
				substitute(c);
				break;
			case 'w':
				print_str(c->wfile, pattern.s, pattern.len);
				break;
			case 'x': {
				struct str t = pattern;
				pattern = hold;
				hold = t;
				if (!pattern.s)
					str_set(&pattern, "", 0);
				break;
			}
			case 'y':
				for (size_t i = 0; i < pattern.len; i++)
					pattern.s[i] = c->map[(unsigned char)pattern.s[i]];
				break;
			}
			pc++;
		}
		end_cycle(autoprint);
next_cycle:;
	}
}

/* ------------------------------------------------------------ main */

/* Before the input: no range is open, but 0,/re/ ones. */
static void reset_ranges(void)
{
	for (int i = 0; i < ncmds; i++)
		cmds[i].active = cmds[i].a1.type == A_LINE && cmds[i].a1.line == 0;
}

static void add_script(const char *s, size_t n)
{
	if (script.len)
		str_add(&script, "\n", 1);
	str_add(&script, s, n);
}

static void usage(void)
{
	fprintf(stderr, "usage: sed [-nE] [-i[suffix]] script [file ...]\n"
			"       sed [-nE] [-i[suffix]] -e script ... -f file ... [file ...]\n");
	exit(1);
}

/* -i: the file edited into a new one beside it, which then replaces it. */
static int edit_in_place(char *name)
{
	struct stat st;
	if (stat(name, &st) < 0 || !S_ISREG(st.st_mode)) {
		fprintf(stderr, "sed: %s: %s\n", name, errno ? strerror(errno) : "not a regular file");
		return 1;
	}
	char tmp[PATH_MAX];
	snprintf(tmp, sizeof(tmp), "%s.sedXXXXXX", name);
	int fd = mkstemp(tmp);
	if (fd < 0) {
		fprintf(stderr, "sed: %s: %s\n", tmp, strerror(errno));
		return 1;
	}
	fchmod(fd, st.st_mode & 07777);
	out = fdopen(fd, "w");
	files = &name;
	nfiles = 1;
	file_at = 0;
	have_ahead = false;
	line_no = 0;
	reset_ranges();
	int status = run();
	if (fclose(out) != 0) {
		unlink(tmp);
		return 1;
	}
	if (suffix) {
		char old[PATH_MAX];
		snprintf(old, sizeof(old), "%s%s", name, suffix);
		if (link(name, old) < 0 && (unlink(old), link(name, old) < 0))
			fprintf(stderr, "sed: %s: %s\n", old, strerror(errno));
	}
	if (rename(tmp, name) < 0) {
		fprintf(stderr, "sed: %s: %s\n", name, strerror(errno));
		unlink(tmp);
		return 1;
	}
	return status;
}

int main(int argc, char **argv)
{
	int i;
	bool have_script = false;

	for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
		char *a = argv[i];
		if (!strcmp(a, "--")) {
			i++;
			break;
		}
		for (a++; *a; a++) {
			if (*a == 'n') {
				quiet = true;
			} else if (*a == 'E' || *a == 'r') {
				extended = true;
			} else if (*a == 'i') {
				in_place = true;
				if (a[1])
					suffix = a + 1;
				break;
			} else if (*a == 'e' || *a == 'f') {
				const char *arg = a[1] ? a + 1 : i + 1 < argc ? argv[++i] : NULL;
				if (!arg)
					usage();
				if (*a == 'e') {
					add_script(arg, strlen(arg));
				} else {
					FILE *f = strcmp(arg, "-") ? fopen(arg, "r") : stdin;
					if (!f)
						die("%s: %s", arg, strerror(errno));
					char buf[4096];
					size_t n;
					struct str s = { 0 };
					while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
						str_add(&s, buf, n);
					if (s.len && s.s[s.len - 1] == '\n')
						s.len--;
					add_script(s.s ? s.s : "", s.len);
					free(s.s);
					if (f != stdin)
						fclose(f);
				}
				have_script = true;
				break;
			} else {
				usage();
			}
		}
	}
	if (!have_script) {
		if (i == argc)
			usage();
		add_script(argv[i], strlen(argv[i]));
		i++;
	}
	parse_script();

	static char *dash[] = { "-" };
	int status = 0;
	if (in_place) {
		if (i == argc)
			die("-i needs files");
		for (; i < argc; i++)
			status |= edit_in_place(argv[i]);
	} else {
		out = stdout;
		files = i < argc ? argv + i : dash;
		nfiles = i < argc ? argc - i : 1;
		reset_ranges();
		status = run();
	}
	for (int k = 0; k < nwfiles; k++)
		fflush(wfiles[k].f);
	fflush(stdout);
	return status;
}
