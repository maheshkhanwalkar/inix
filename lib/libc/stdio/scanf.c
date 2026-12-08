/*
 * sscanf: reading values out of a string.  Conversions: %d %i %u %x %o
 * (with h, hh, l, ll, z), %s, %c, %[...], %n and %%; '*' skips a value,
 * and a number gives a field width.  Returns how many were assigned, or
 * EOF if the input ended before the first conversion.
 */
#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Store v at p, sized by the length modifier (-2 hh, -1 h, 0, 1 l, 2 ll). */
static void store(void *p, int size, unsigned long long v)
{
	switch (size) {
	case -2: *(char *)p = v; break;
	case -1: *(short *)p = v; break;
	case 0: *(int *)p = v; break;
	case 1: *(long *)p = v; break;
	default: *(long long *)p = v; break;
	}
}

/* Is c in the scanset [...] that starts at set (after '[') and ends at end? */
static bool in_set(const char *set, const char *end, char c)
{
	bool invert = *set == '^', found = false;
	if (invert)
		set++;
	for (const char *p = set; p < end; p++) {
		if (p + 2 < end && p[1] == '-' && p != set) {
			found |= c >= p[0] && c <= p[2];
			p += 2;
		} else {
			found |= c == *p;
		}
	}
	return found != invert;
}

int vsscanf(const char *s, const char *fmt, va_list ap)
{
	const char *start = s;
	int assigned = 0;
	bool converted = false;

	while (*fmt) {
		if (isspace((unsigned char)*fmt)) {
			while (isspace((unsigned char)*s))
				s++;
			fmt++;
			continue;
		}
		if (*fmt != '%' || fmt[1] == '%') {
			if (*fmt == '%')
				fmt++;
			if (*s != *fmt)
				break;
			s++, fmt++;
			continue;
		}
		fmt++;
		bool skip = *fmt == '*';
		if (skip)
			fmt++;
		size_t width = 0;
		while (isdigit((unsigned char)*fmt))
			width = width * 10 + (*fmt++ - '0');
		int size = 0;
		for (;; fmt++) {
			if (*fmt == 'h')
				size--;
			else if (*fmt == 'l')
				size++;
			else if (*fmt == 'z' || *fmt == 'j' || *fmt == 't')
				size = 1;
			else
				break;
		}
		char conv = *fmt++;
		if (conv == 'n') {
			if (!skip)
				store(va_arg(ap, void *), size, s - start);
			continue;
		}
		if (conv != 'c' && conv != '[')
			while (isspace((unsigned char)*s))
				s++;
		if (!*s)
			break;                  /* input ended */
		if (!width)
			width = conv == 'c' ? 1 : (size_t)-1;

		if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X' ||
		    conv == 'o') {
			char num[64], *end;
			size_t n = 0;
			while (s[n] && n < width && n < sizeof(num) - 1 && !isspace((unsigned char)s[n]))
				n++;
			memcpy(num, s, n);
			num[n] = '\0';
			int base = conv == 'd' || conv == 'u' ? 10 : conv == 'i' ? 0 : conv == 'o' ? 8 : 16;
			unsigned long long v = conv == 'd' || conv == 'i'
						       ? (unsigned long long)strtoll(num, &end, base)
						       : strtoull(num, &end, base);
			if (end == num)
				break;          /* no number here */
			s += end - num;
			if (!skip) {
				store(va_arg(ap, void *), size, v);
				assigned++;
			}
		} else if (conv == 's' || conv == 'c' || conv == '[') {
			const char *set = fmt, *set_end = fmt;
			if (conv == '[') {
				/* A ']' first (after an optional '^') belongs to the set. */
				set_end = fmt + (*fmt == '^') + (fmt[*fmt == '^'] == ']');
				while (*set_end && *set_end != ']')
					set_end++;
				if (!*set_end)
					break;
				fmt = set_end + 1;
			}
			char *out = skip ? NULL : va_arg(ap, char *);
			size_t n = 0;
			while (s[n] && n < width) {
				if (conv == 's' && isspace((unsigned char)s[n]))
					break;
				if (conv == '[' && !in_set(set, set_end, s[n]))
					break;
				if (out)
					out[n] = s[n];
				n++;
			}
			if (n == 0 || (conv == 'c' && n < width))
				break;
			if (out && conv != 'c')
				out[n] = '\0';
			s += n;
			if (out)
				assigned++;
		} else {
			break;                  /* unknown conversion */
		}
		converted = true;
	}
	return !converted && !*s && assigned == 0 ? EOF : assigned;
}

int sscanf(const char *s, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int r = vsscanf(s, fmt, ap);
	va_end(ap);
	return r;
}
