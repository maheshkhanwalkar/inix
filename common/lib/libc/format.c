/*
 * printf-style formatting: %[flags][width][.precision][length]conversion
 *
 *   flags:       - 0 + space #
 *   length:      hh h l ll z t j
 *   conversions: d i u x X o c s p %
 */
#include <stdint.h>
#include <stdbool.h>
#include "format.h"

struct spec {
	bool left, zero, plus, space, alt;
	int width;
	int prec;               /* -1 when not given */
};

struct out {
	format_putc_fn fn;
	void *ctx;
	int count;
};

static void emit(struct out *o, char c)
{
	o->fn(o->ctx, c);
	o->count++;
}

static void pad(struct out *o, char c, int n)
{
	while (n-- > 0)
		emit(o, c);
}

static void format_str(struct out *o, const struct spec *s, const char *str)
{
	int len = 0;
	if (!str)
		str = "(null)";
	while (str[len] && (s->prec < 0 || len < s->prec))
		len++;
	if (!s->left)
		pad(o, ' ', s->width - len);
	for (int i = 0; i < len; i++)
		emit(o, str[i]);
	if (s->left)
		pad(o, ' ', s->width - len);
}

static void format_num(struct out *o, const struct spec *s, uint64_t v,
		       bool neg, unsigned base, bool upper)
{
	const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
	char buf[24];
	int len = 0;

	do {
		buf[len++] = digits[v % base];
		v /= base;
	} while (v);

	/* Precision gives a minimum number of digits ("%.0d" of 0 is empty). */
	int zeros = s->prec > len ? s->prec - len : 0;
	if (s->prec == 0 && len == 1 && buf[0] == '0')
		len = 0;

	const char *prefix = "";
	if (neg)
		prefix = "-";
	else if (s->plus)
		prefix = "+";
	else if (s->space)
		prefix = " ";
	if (s->alt && base == 16 && len)
		prefix = upper ? "0X" : "0x";
	else if (s->alt && base == 8 && !zeros)
		prefix = "0";
	int plen = 0;
	while (prefix[plen])
		plen++;

	int total = plen + zeros + len;
	/* The '0' flag pads with zeros after the sign, unless a precision is given. */
	if (s->zero && !s->left && s->prec < 0) {
		zeros += s->width > total ? s->width - total : 0;
		total = plen + zeros + len;
	}
	if (!s->left)
		pad(o, ' ', s->width - total);
	for (int i = 0; i < plen; i++)
		emit(o, prefix[i]);
	pad(o, '0', zeros);
	while (len)
		emit(o, buf[--len]);
	if (s->left)
		pad(o, ' ', s->width - total);
}

int vformat(format_putc_fn out, void *ctx, const char *fmt, va_list ap)
{
	struct out o = { out, ctx, 0 };

	for (; *fmt; fmt++) {
		if (*fmt != '%') {
			emit(&o, *fmt);
			continue;
		}
		struct spec s = { .prec = -1 };

		/* Flags. */
		for (;; fmt++) {
			char c = fmt[1];
			if (c == '-') s.left = true;
			else if (c == '0') s.zero = true;
			else if (c == '+') s.plus = true;
			else if (c == ' ') s.space = true;
			else if (c == '#') s.alt = true;
			else break;
		}
		fmt++;

		/* Width and precision. */
		if (*fmt == '*') {
			s.width = va_arg(ap, int);
			if (s.width < 0) {
				s.left = true;
				s.width = -s.width;
			}
			fmt++;
		}
		while (*fmt >= '0' && *fmt <= '9')
			s.width = s.width * 10 + (*fmt++ - '0');
		if (*fmt == '.') {
			fmt++;
			s.prec = 0;
			if (*fmt == '*') {
				s.prec = va_arg(ap, int);
				fmt++;
			}
			while (*fmt >= '0' && *fmt <= '9')
				s.prec = s.prec * 10 + (*fmt++ - '0');
		}

		/* Length modifier: count how many 'l'-sized steps we take. */
		int size = 0;  /* -2 hh, -1 h, 0 int, 1 long, 2 long long */
		for (;; fmt++) {
			if (*fmt == 'h') size--;
			else if (*fmt == 'l') size++;
			else if (*fmt == 'z' || *fmt == 't' || *fmt == 'j') size = 2;
			else break;
		}

		uint64_t u;
		int64_t i;
		switch (*fmt) {
		case 'd':
		case 'i':
			if (size >= 2) i = va_arg(ap, long long);
			else if (size == 1) i = va_arg(ap, long);
			else i = va_arg(ap, int);
			if (size == -1) i = (short)i;
			if (size <= -2) i = (signed char)i;
			format_num(&o, &s, i < 0 ? -(uint64_t)i : (uint64_t)i, i < 0, 10, false);
			break;
		case 'u':
		case 'x':
		case 'X':
		case 'o':
			if (size >= 2) u = va_arg(ap, unsigned long long);
			else if (size == 1) u = va_arg(ap, unsigned long);
			else u = va_arg(ap, unsigned int);
			if (size == -1) u = (unsigned short)u;
			if (size <= -2) u = (unsigned char)u;
			format_num(&o, &s, u, false,
				   *fmt == 'o' ? 8 : *fmt == 'u' ? 10 : 16, *fmt == 'X');
			break;
		case 'p':
			s.alt = true;
			format_num(&o, &s, (uintptr_t)va_arg(ap, void *), false, 16, false);
			break;
		case 'c': {
			char buf[2] = { (char)va_arg(ap, int), 0 };
			s.prec = 1;
			format_str(&o, &s, buf);
			break;
		}
		case 's':
			format_str(&o, &s, va_arg(ap, const char *));
			break;
		case '%':
			emit(&o, '%');
			break;
		case '\0':
			return o.count;
		default:
			emit(&o, '%');
			emit(&o, *fmt);
			break;
		}
	}
	return o.count;
}

struct bufctx {
	char *buf;
	size_t size, pos;
};

static void buf_putc(void *ctx, char c)
{
	struct bufctx *b = ctx;
	if (b->pos + 1 < b->size)
		b->buf[b->pos] = c;
	b->pos++;
}

int vsnformat(char *buf, size_t size, const char *fmt, va_list ap)
{
	struct bufctx b = { buf, size, 0 };
	int n = vformat(buf_putc, &b, fmt, ap);
	if (size)
		buf[b.pos < size ? b.pos : size - 1] = '\0';
	return n;
}

int snformat(char *buf, size_t size, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int n = vsnformat(buf, size, fmt, ap);
	va_end(ap);
	return n;
}
