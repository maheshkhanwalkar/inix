/*
 * <math.h>.  sin, cos and atan reduce their argument and then use the
 * polynomials of fdlibm (Sun Microsystems, freely distributable), good
 * to about the last bit for arguments that are not huge.
 */
#include <math.h>
#include <stdint.h>

#define TWO52   4503599627370496.0      /* past this every double is whole */

double fabs(double x)
{
	union { double d; uint64_t u; } v = { x };
	v.u &= ~(1ull << 63);
	return v.d;
}

double trunc(double x)
{
	if (!(fabs(x) < TWO52))
		return x;               /* whole already (or NaN, infinite) */
	double t = (double)(int64_t)x;
	return t == 0 && x < 0 ? -0.0 : t;
}

double floor(double x)
{
	double t = trunc(x);
	return t > x ? t - 1 : t;
}

double ceil(double x)
{
	double t = trunc(x);
	return t < x ? t + 1 : t;
}

double round(double x)
{
	return x >= 0 ? floor(x + 0.5) : ceil(x - 0.5);
}

double fmod(double x, double y)
{
	return y == 0 ? 0 : x - trunc(x / y) * y;
}

double sqrt(double x)
{
	__asm__("sqrtsd %1, %0" : "=x"(x) : "x"(x));
	return x;
}

double fmin(double x, double y)
{
	return x < y || y != y ? x : y;
}

double fmax(double x, double y)
{
	return x > y || y != y ? x : y;
}

double hypot(double x, double y)
{
	x = fabs(x);
	y = fabs(y);
	double m = fmax(x, y), n = fmin(x, y);
	if (m == 0)
		return 0;
	n /= m;
	return m * sqrt(1 + n * n);
}

/* sin and cos of r, |r| <= pi/4. */
static double ksin(double r)
{
	double z = r * r;
	return r + r * z * (-1.66666666666666324348e-01 + z * (8.33333333332248946124e-03 +
	       z * (-1.98412698298579493134e-04 + z * (2.75573137070700676789e-06 +
	       z * (-2.50507602534068634195e-08 + z * 1.58969099521155010221e-10)))));
}

static double kcos(double r)
{
	double z = r * r;
	return 1 - 0.5 * z + z * z * (4.16666666666666019037e-02 +
	       z * (-1.38888888888741095749e-03 + z * (2.48015872894767294178e-05 +
	       z * (-2.75573143513906633035e-07 + z * (2.08757232129817482790e-09 +
	       z * -1.13596475577881948265e-11)))));
}

/* x = r + n pi/2, |r| <= pi/4; returns n mod 4. */
static int reduce(double x, double *r)
{
	double k = round(x * (2 / M_PI));
	*r = (x - k * 1.57079632673412561417e+00) - k * 6.07710050650619224932e-11;
	return (int)(int64_t)fmod(k, 4) & 3;
}

double sin(double x)
{
	double r;
	switch (reduce(x, &r)) {
	case 0: return ksin(r);
	case 1: return kcos(r);
	case 2: return -ksin(r);
	default: return -kcos(r);
	}
}

double cos(double x)
{
	double r;
	switch (reduce(x, &r)) {
	case 0: return kcos(r);
	case 1: return -ksin(r);
	case 2: return -kcos(r);
	default: return ksin(r);
	}
}

double tan(double x)
{
	return sin(x) / cos(x);
}

double atan(double x)
{
	static const double hi[] = { 4.63647609000806093515e-01, 7.85398163397448278999e-01,
				     9.82793723247329054082e-01, 1.57079632679489655800e+00 };
	static const double lo[] = { 2.26987774529616870924e-17, 3.06161699786838301793e-17,
				     1.39033110312309984516e-17, 6.12323399573676603587e-17 };
	static const double t[] = {
		3.33333333333329318027e-01, -1.99999999998764832476e-01,
		1.42857142725034663711e-01, -1.11111104054623557880e-01,
		9.09088713343650656196e-02, -7.69187620504482999495e-02,
		6.66107313738753120669e-02, -5.83357013379057348645e-02,
		4.97687799461593236017e-02, -3.65315727442169155270e-02,
		1.62858201153657823623e-02,
	};
	int neg = x < 0, id;
	double a = fabs(x);
	if (a != a)
		return x;
	if (a < 0.4375)
		id = -1;
	else if (a < 0.6875)
		id = 0, a = (2 * a - 1) / (2 + a);
	else if (a < 1.1875)
		id = 1, a = (a - 1) / (a + 1);
	else if (a < 2.4375)
		id = 2, a = (a - 1.5) / (1 + 1.5 * a);
	else
		id = 3, a = -1 / a;
	double z = a * a, w = z * z;
	double s1 = z * (t[0] + w * (t[2] + w * (t[4] + w * (t[6] + w * (t[8] + w * t[10])))));
	double s2 = w * (t[1] + w * (t[3] + w * (t[5] + w * (t[7] + w * t[9]))));
	double r = id < 0 ? a - a * (s1 + s2) : hi[id] - ((a * (s1 + s2) - lo[id]) - a);
	return neg ? -r : r;
}

double atan2(double y, double x)
{
	if (x > 0)
		return atan(y / x);
	if (x < 0)
		return y >= 0 ? atan(y / x) + M_PI : atan(y / x) - M_PI;
	return y > 0 ? M_PI_2 : y < 0 ? -M_PI_2 : 0;
}
