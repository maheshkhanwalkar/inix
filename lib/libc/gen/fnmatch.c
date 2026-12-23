/*
 * fnmatch: shell wildcards.  * matches any string, ? any character,
 * [set], [!set] (or [^set]) and ranges such as [a-z] one character of
 * the set or not in it, and \c the character c.  With FNM_PATHNAME, no
 * wildcard matches a '/'; otherwise '/' and a leading '.' are ordinary.
 */
#include <fnmatch.h>
#include <stdbool.h>

static bool match(const char *p, const char *s, bool path)
{
	for (; *p; p++, s++) {
		switch (*p) {
		case '*':
			while (p[1] == '*')
				p++;
			for (const char *t = s;; t++) {
				if (match(p + 1, t, path))
					return true;
				if (!*t || (path && *t == '/'))
					return false;
			}
		case '?':
			if (!*s || (path && *s == '/'))
				return false;
			break;
		case '[': {
			const char *q = p + 1;
			bool neg = *q == '!' || *q == '^', in = false;
			if (neg)
				q++;
			for (bool first = true; *q && (first || *q != ']'); q++, first = false) {
				if (q[1] == '-' && q[2] && q[2] != ']') {
					in |= *s >= q[0] && *s <= q[2];
					q += 2;
				} else {
					in |= *s == *q;
				}
			}
			if (*q != ']') {        /* no closing bracket: a plain '[' */
				if (*s != '[')
					return false;
				break;
			}
			if (!*s || in == neg || (path && *s == '/'))
				return false;
			p = q;
			break;
		}
		case '\\':
			if (p[1])
				p++;
			/* fall through */
		default:
			if (*p != *s)
				return false;
		}
	}
	return *s == '\0';
}

int fnmatch(const char *pattern, const char *string, int flags)
{
	return match(pattern, string, flags & FNM_PATHNAME) ? 0 : FNM_NOMATCH;
}
