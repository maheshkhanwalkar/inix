/*
 * printf-style formatting: %[flags][width][.precision][length]conversion
 *
 *   flags:       - 0 + space #
 *   length:      hh h l ll z t j L
 *   conversions: d i u x X o c s p %, and (not in the kernel or the
 *                loader, which have no floating point) f F e E g G
 *
 * Floating point is converted exactly: the double's value, a whole
 * number times a power of two, is made a whole number in decimal (in
 * limbs of nine digits) times a power of ten, so the digits printed are
 * those of the value itself, rounded to the nearest (half to even, as
 * the default rounding mode does).
 */
#include <stdint.h>
#include <stdbool.h>
#include "format.h"

#if !defined(_KERNEL) && !defined(_STANDALONE)
#define FORMAT_FLOAT
#endif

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
	if (o->fn)                      /* (none: only counting) */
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

#ifdef FORMAT_FLOAT
/*
 * A double's decimal digits: d[0..n) (no leading zeros) times 10^exp10,
 * from x = m * 2^e.  Every double has at most 767 significant digits
 * (the smallest subnormal's 2^-1074 = 5^1074 / 10^1074).
 */
#define LIMB            1000000000u     /* nine digits a limb */
#define MAX_LIMBS       90
#define MAX_DIGITS      (MAX_LIMBS * 9)

struct decimal {
	char d[MAX_DIGITS + 1];         /* d[0]: room for a carry; digits from d + 1 */
	int n;                          /* how many */
	int exp10;                      /* d + 1 times 10^exp10 is the value */
};

/* a = a * k + 0, for k below 2^32; returns the new length. */
static int limbs_mul(uint32_t *a, int len, uint32_t k)
{
	uint64_t carry = 0;
	for (int i = 0; i < len; i++) {
		uint64_t v = (uint64_t)a[i] * k + carry;
		a[i] = v % LIMB;
		carry = v / LIMB;
	}
	while (carry && len < MAX_LIMBS) {
		a[len++] = carry % LIMB;
		carry /= LIMB;
	}
	return len;
}

static void to_decimal(uint64_t m, int e, struct decimal *dec)
{
	uint32_t a[MAX_LIMBS];
	int len = 0;
	do {
		a[len++] = m % LIMB;
		m /= LIMB;
	} while (m);
	dec->exp10 = 0;
	if (e > 0) {                            /* m * 2^e */
		for (; e > 0; e -= 29)
			len = limbs_mul(a, len, 1u << (e < 29 ? e : 29));
	} else if (e < 0) {                     /* m * 5^-e / 10^-e */
		dec->exp10 = e;
		for (e = -e; e > 0; e -= 13) {
			uint32_t k = 1;
			for (int i = 0; i < (e < 13 ? e : 13); i++)
				k *= 5;
			len = limbs_mul(a, len, k);
		}
	}
	/* The limbs, most significant first, as digits. */
	char *d = dec->d + 1;
	int n = 0;
	for (int i = len - 1; i >= 0; i--) {
		char nine[9];
		for (int j = 8; j >= 0; j--, a[i] /= 10)
			nine[j] = '0' + a[i] % 10;
		for (int j = 0; j < 9; j++)
			if (n || nine[j] != '0' || (i == 0 && j == 8))
				d[n++] = nine[j];
	}
	dec->n = n;
}

/* The exponent of the first digit: the value is d.ddd times 10^this. */
static int first_exp(const struct decimal *dec)
{
	return dec->n - 1 + dec->exp10;
}

/* Keep the first 'keep' digits, rounded half to even (keep may be 0 or less). */
static void round_to(struct decimal *dec, int keep)
{
	char *d = dec->d + 1;
	if (keep >= dec->n)
		return;
	if (keep < 0) {                         /* below half the last place: zero */
		d[0] = '0';
		dec->n = 1;
		dec->exp10 = 0;
		return;
	}
	bool up = d[keep] > '5';
	if (d[keep] == '5') {
		bool more = false;
		for (int i = keep + 1; i < dec->n; i++)
			more |= d[i] != '0';
		up = more || (keep > 0 && (d[keep - 1] - '0') % 2);
	}
	dec->exp10 += dec->n - keep;
	dec->n = keep;
	if (up) {
		int i = keep - 1;
		for (; i >= 0 && d[i] == '9'; i--)
			d[i] = '0';
		if (i >= 0) {
			d[i]++;
		} else {                        /* 999 -> 1000: a digit more in front */
			for (int j = dec->n; j > 0; j--)
				d[j] = d[j - 1];
			d[0] = '1';
			dec->n++;
		}
	}
	if (dec->n == 0) {                      /* (all rounded away, down) */
		d[0] = '0';
		dec->n = 1;
		dec->exp10 = 0;
	}
}

/* The digit for 10^p: d[first_exp - p], or 0 beyond the digits. */
static char digit_at(const struct decimal *dec, int p)
{
	int i = first_exp(dec) - p;
	return i >= 0 && i < dec->n ? dec->d[1 + i] : '0';
}

/* The number without sign or padding: fixed (prec places) or with an exponent. */
static void float_body(struct out *o, const struct decimal *dec, bool exp_form, int prec,
		       bool point, bool upper)
{
	if (!exp_form) {
		int top = first_exp(dec) > 0 ? first_exp(dec) : 0;
		for (int p = top; p >= 0; p--)
			emit(o, digit_at(dec, p));
		if (prec || point)
			emit(o, '.');
		for (int p = -1; p >= -prec; p--)
			emit(o, digit_at(dec, p));
		return;
	}
	int x = dec->d[1] == '0' ? 0 : first_exp(dec);
	emit(o, dec->d[1]);
	if (prec || point)
		emit(o, '.');
	for (int i = 1; i <= prec; i++)
		emit(o, i < dec->n ? dec->d[1 + i] : '0');
	emit(o, upper ? 'E' : 'e');
	emit(o, x < 0 ? '-' : '+');
	unsigned ax = x < 0 ? -x : x;
	if (ax >= 100)
		emit(o, '0' + ax / 100);
	emit(o, '0' + ax / 10 % 10);
	emit(o, '0' + ax % 10);
}

static void format_float(struct out *o, const struct spec *s, double x, char conv)
{
	union { double d; uint64_t u; } bits = { .d = x };
	bool neg = bits.u >> 63, upper = conv == 'F' || conv == 'E' || conv == 'G';
	int bexp = bits.u >> 52 & 0x7ff;
	uint64_t frac = bits.u & ((1ull << 52) - 1);
	const char *sign = neg ? "-" : s->plus ? "+" : s->space ? " " : "";
	int slen = *sign != '\0';

	if (bexp == 0x7ff) {                    /* infinity, not a number */
		const char *t = frac ? (upper ? "NAN" : "nan") : (upper ? "INF" : "inf");
		if (!s->left)
			pad(o, ' ', s->width - 3 - slen);
		if (slen)
			emit(o, *sign);
		for (int i = 0; i < 3; i++)
			emit(o, t[i]);
		if (s->left)
			pad(o, ' ', s->width - 3 - slen);
		return;
	}

	struct decimal dec;
	if (bexp)
		to_decimal(frac | 1ull << 52, bexp - 1075, &dec);
	else
		to_decimal(frac, -1074, &dec);  /* subnormal, or zero */
	if (dec.n == 1 && dec.d[1] == '0')
		dec.exp10 = 0;

	int prec = s->prec < 0 ? 6 : s->prec;
	bool exp_form = conv == 'e' || conv == 'E', point = s->alt;
	if (conv == 'f' || conv == 'F') {
		round_to(&dec, first_exp(&dec) + 1 + prec);
	} else if (exp_form) {
		round_to(&dec, prec + 1);
	} else {                                /* g: the shorter, P significant digits */
		int p = prec ? prec : 1;
		round_to(&dec, p);
		int x = dec.d[1] == '0' ? 0 : first_exp(&dec);
		exp_form = x < -4 || x >= p;
		int last = dec.n - 1;           /* the last digit kept (zeros go, but for #) */
		if (s->alt)
			last = p - 1;
		else
			while (last > 0 && dec.d[1 + last] == '0')
				last--;
		prec = exp_form ? last : last - x > 0 ? last - x : 0;
	}

	struct out count = { 0 };
	float_body(&count, &dec, exp_form, prec, point, upper);
	int total = slen + count.count;
	if (!s->left && !s->zero)
		pad(o, ' ', s->width - total);
	if (slen)
		emit(o, *sign);
	if (!s->left && s->zero)
		pad(o, '0', s->width - total);
	float_body(o, &dec, exp_form, prec, point, upper);
	if (s->left)
		pad(o, ' ', s->width - total);
}
#endif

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
			else if (*fmt == 'L') size = 3;         /* long double */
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
#ifdef FORMAT_FLOAT
		case 'f':
		case 'F':
		case 'e':
		case 'E':
		case 'g':
		case 'G':
			format_float(&o, &s, size == 3 ? (double)va_arg(ap, long double) :
				     va_arg(ap, double), *fmt);
			break;
#endif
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
